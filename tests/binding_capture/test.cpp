// Copyright 2024-present Niobium Microsystems, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//

/**
 * @file test.cpp
 * @brief The recorder writes the binding record and output metadata
 *        (docs/BINDING_RECORD.md) next to the trace.
 *
 * Records a toy CKKS program (n = 2^11): y = rotate(x * x, 1), with the
 * relinearization key and one rotation key tagged. Checks that
 *  - fhetch_replay.json names <prog>.nbbr and <prog>.nbom, and no interface;
 *  - the record's ring, moduli (Q then P) and roots are the context's;
 *  - input:x, key:relin, key:galois:<g> and output:y hold exactly the limbs
 *    the recorder addressed, in the Object layout's order (a key's big
 *    polynomial 2j is b_j, 2j + 1 is a_j);
 *  - every input limb is read by the trace and every output limb written;
 *  - the output metadata carries y's scaling factor, scale degree and slots;
 *  - a name tagged twice gives two objects, input:x for the first tag and
 *    input:x_1 for the second, each with its own ciphertext's limbs;
 *  - a name with ':' in it is an input's or an output's like any other
 *    (input:x:y, input:x:y_1, output:r:0);
 *  - a constant named with tag_label under a label the recorder also gives
 *    (const:op:0) stays, and the recorder's constants are left out;
 *  - the toy program has no constants; with bootstrapping set up, each
 *    plaintext of the precomputation is const:boot:<n>, in .bp.bin's order;
 *    each polynomial captured inside an operation is const:op:<n>, numbered
 *    again from 0 after reset();
 *  - a constant that cannot be recorded (here at an input's addresses) leaves
 *    the constants out, with a warning, and keeps the input and output;
 *  - an operation's constants are their cycle's: a second start() or a
 *    stop_epoch() numbers from 0 again and leaves the earlier ones out, while
 *    bootstrapping's stay for every cycle, and are captured once for each
 *    capture_crypto_context();
 *  - a constant gives the record primes only when it has no others: one
 *    captured before any input, under another context, leaves the input's;
 *  - a polynomial OpenFHE captures while it has recording paused is recorded,
 *    and the trace reads it; one saved before start() is not;
 *  - a polynomial captured twice is recorded once, under its first number,
 *    and one of bootstrapping's plaintexts captured inside an operation
 *    stays const:boot:<n>;
 *  - a plaintext tagged with tag_input is the constant const:<name>, never an
 *    input, holding every limb of its element (fewer at a lower level),
 *    whether or not the trace reads them; one the program adds without
 *    tagging is not in the record, and reset() clears the tagged ones;
 *  - tags of one name are counted together: two plaintexts are const:w and
 *    const:w_1, a ciphertext and a plaintext input:x and const:x_1, or
 *    const:s and input:s_1; one plaintext tagged twice is const:w alone;
 *  - the numbered constants come first: a tagged plaintext captured inside an
 *    operation as well is that const:op:<n> alone; one tagged boot:0 is
 *    const:boot:0, and one tagged op:0 beside a captured const:op:0, or with
 *    a name that makes no valid label, is left out alone, with a warning,
 *    and the operation's and bootstrapping's constants stay;
 *  - a plaintext tagged after clear_captured_inputs() under a label the
 *    record has replaces the earlier one.
 */
#include "compiler_internal.h"
#include "niobium/binding_record.h"
#include "niobium/compiler.h"
#include "niobium/fhetch_api.h"
#include "niobium/fhetch_ir.h"
#include "niobium/fhetch_reader.h"
#include "niobium/output_metadata.h"

#include "openfhe.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace binding = niobium::binding;
using lbcrypto::DCRTPoly;

namespace {

int g_failed = 0;
int g_passed = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "  ok   " : "  FAIL ") << what << '\n';
    ++(ok ? g_passed : g_failed);
}

constexpr std::uint64_t kNoAddress = ~std::uint64_t{0};

lbcrypto::CryptoContext<DCRTPoly> make_context(std::uint32_t first_mod_size = 60) {
    lbcrypto::CCParams<lbcrypto::CryptoContextCKKSRNS> p;
    p.SetSecurityLevel(lbcrypto::HEStd_NotSet);
    p.SetRingDim(1U << 11U);
    p.SetMultiplicativeDepth(2);
    p.SetScalingModSize(50);
    p.SetFirstModSize(first_mod_size);
    p.SetBatchSize(8);
    auto cc = lbcrypto::GenCryptoContext(p);
    cc->Enable(lbcrypto::PKE);
    cc->Enable(lbcrypto::KEYSWITCH);
    cc->Enable(lbcrypto::LEVELEDSHE);
    return cc;
}

// The limbs the recorder addressed for `polys`, under the record's moduli,
// split into runs: what the record must hold for that object.
std::vector<binding::Run> expected_runs(const binding::BindingRecord& rec, const std::vector<const DCRTPoly*>& polys) {
    std::unordered_map<std::uint64_t, std::uint16_t> index;
    for (std::size_t k = 0; k < rec.moduli.size(); ++k) index[rec.moduli[k]] = static_cast<std::uint16_t>(k);
    std::vector<binding::Limb> limbs;
    for (std::size_t i = 0; i < polys.size(); ++i)
        for (const auto& tower : polys[i]->GetAllElements()) {
            const auto address = niobium::detail::lookup_fhetch_address(tower.GetId());
            if (address == kNoAddress) continue;
            limbs.push_back(binding::Limb{static_cast<std::uint16_t>(i), index.at(tower.GetModulus().ConvertToInt()),
                                          address});
        }
    std::sort(limbs.begin(), limbs.end(), [](const binding::Limb& a, const binding::Limb& b) {
        return std::make_pair(a.big_poly, a.modulus_index) < std::make_pair(b.big_poly, b.modulus_index);
    });
    return binding::make_runs(limbs);
}

std::vector<const DCRTPoly*> elements(const lbcrypto::Ciphertext<DCRTPoly>& ct) {
    std::vector<const DCRTPoly*> out;
    for (const auto& e : ct->GetElements()) out.push_back(&e);
    return out;
}

// Row by row, as the Object layout says: b_0, a_0, b_1, a_1, ...
std::vector<const DCRTPoly*> rows(const lbcrypto::EvalKey<DCRTPoly>& key) {
    std::vector<const DCRTPoly*> out;
    for (std::size_t j = 0; j < key->GetBVector().size(); ++j) {
        out.push_back(&key->GetBVector()[j]);
        out.push_back(&key->GetAVector()[j]);
    }
    return out;
}

void check_object(const binding::BindingRecord& rec, const std::string& label, binding::Kind kind,
                  const std::vector<const DCRTPoly*>& polys) {
    const auto* obj = rec.find(label);
    const auto want = expected_runs(rec, polys);
    check(obj != nullptr && obj->kind == kind && obj->poly_count == polys.size() && obj->runs == want && !want.empty(),
          label + ": " + std::to_string(polys.size()) + " big polynomials, " + std::to_string(want.size()) +
              " runs, in the Object layout's order");
}

lbcrypto::CryptoContext<DCRTPoly> make_bootstrap_context() {
    const std::vector<std::uint32_t> budget{4, 4};
    lbcrypto::CCParams<lbcrypto::CryptoContextCKKSRNS> p;
    p.SetSecretKeyDist(lbcrypto::UNIFORM_TERNARY);
    p.SetSecurityLevel(lbcrypto::HEStd_NotSet);
    p.SetRingDim(1U << 11U);
    p.SetScalingModSize(59);
    p.SetFirstModSize(60);
    p.SetMultiplicativeDepth(lbcrypto::FHECKKSRNS::GetBootstrapDepth(budget, lbcrypto::UNIFORM_TERNARY) + 1);
    auto cc = lbcrypto::GenCryptoContext(p);
    for (const auto feature : {lbcrypto::PKE, lbcrypto::KEYSWITCH, lbcrypto::LEVELEDSHE, lbcrypto::ADVANCEDSHE,
                               lbcrypto::FHE})
        cc->Enable(feature);
    cc->EvalBootstrapSetup(budget);
    return cc;
}

// The precomputation's plaintexts in the order .bp.bin lists them.
std::vector<const DCRTPoly*> boot_plaintexts(const lbcrypto::CryptoContext<DCRTPoly>& cc) {
    std::vector<const DCRTPoly*> out;
    const auto add = [&](const auto& pts) {
        for (const auto& pt : pts) out.push_back(&pt->template GetElement<DCRTPoly>());
    };
    const auto add_rows = [&](const auto& rows_of_pts) {
        for (const auto& row : rows_of_pts) add(row);
    };
    const auto fhe = std::dynamic_pointer_cast<lbcrypto::FHECKKSRNS>(cc->GetScheme()->GetFHE());
    for (const auto& [slots, precom] : fhe->GetBootPrecomMap()) {
        if (!precom) continue;
        add_rows(precom->m_U0hatTPreFFT);
        add_rows(precom->m_U0PreFFT);
        add(precom->m_U0Pre);
        add(precom->m_U0hatTPre);
    }
    return out;
}

// Each constant `label(n)` holds exactly the limbs the recorder addressed for polys[n].
template <typename Label>
bool holds_constants(const binding::BindingRecord& rec, const std::vector<const DCRTPoly*>& polys, Label label) {
    for (std::size_t n = 0; n < polys.size(); ++n) {
        const auto* obj = rec.find(label(n));
        if (obj == nullptr || obj->kind != binding::Kind::Constant || obj->poly_count != 1 ||
            obj->runs != expected_runs(rec, {polys[n]}))
            return false;
    }
    return true;
}

std::size_t count_kind(const binding::BindingRecord& rec, binding::Kind kind) {
    return static_cast<std::size_t>(std::count_if(rec.objects.begin(), rec.objects.end(),
                                                  [kind](const binding::Object& o) { return o.kind == kind; }));
}

std::set<std::uint64_t> addresses(const binding::Object& obj) {
    std::set<std::uint64_t> out;
    for (const auto& r : obj.runs)
        for (std::uint16_t i = 0; i < r.limb_count; ++i) out.insert(r.first_address + i);
    return out;
}

}  // namespace

int main() {
    const auto dir = std::filesystem::current_path() / "binding_capture_test.tmp";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);

    auto& compiler = niobium::compiler();
    // reset() turns the ring dimension check back on: a recording after one
    // that captures a crypto context runs init() again.
    const auto init = [&compiler] {
        std::string arg0 = "binding_capture_test";
        std::string arg1 = "--no-ring-dim-check";
        char* argv[] = {arg0.data(), arg1.data(), nullptr};
        int argc = 2;
        compiler.init(argc, argv);
    };
    init();
    // The record the last recording wrote, or an empty one when it wrote none.
    const auto record_written = [&compiler] {
        const auto path = compiler.get_program_directory() / (compiler.program_name() + ".nbbr");
        return std::filesystem::exists(path) ? binding::BindingRecord::read(path) : binding::BindingRecord{};
    };
    compiler.set_program_info("binding_capture", "1.0", "binding record capture");
    compiler.set_program_directory(dir);

    auto cc = make_context();
    auto kp = cc->KeyGen();
    cc->EvalMultKeyGen(kp.secretKey);
    cc->EvalRotateKeyGen(kp.secretKey, {1});
    const std::vector<double> xs{0.25, 0.5, 0.75, 1.0, 2.0, 3.0, 4.0, 5.0};
    auto x = cc->Encrypt(kp.publicKey, cc->MakeCKKSPackedPlaintext(xs));

    compiler.capture_crypto_context(cc);
    compiler.tag_input("x", x);
    compiler.tag_keys(cc);
    compiler.start();
    auto y = cc->EvalRotate(cc->EvalMult(x, x), 1);
    compiler.probe("y", y);
    compiler.stop();

    const auto prog_dir = compiler.get_program_directory();
    const auto prog = compiler.program_name();

    // fhetch_replay.json names both files, and the old interface is gone.
    nlohmann::json replay;
    std::ifstream(prog_dir / "fhetch_replay.json") >> replay;
    const auto& files = replay.at("files");
    check(files.value("binding_record", "") == prog + ".nbbr" && files.value("output_metadata", "") == prog + ".nbom" &&
              !files.contains("interface"),
          "fhetch_replay.json names " + prog + ".nbbr and " + prog + ".nbom, and no interface");

    const auto rec = binding::BindingRecord::read(prog_dir / (prog + ".nbbr"));
    check(rec.objects.size() == 4, "4 objects: input, relin key, one rotation key, output");

    // Ring, moduli (Q then P) and roots: the context's.
    {
        const auto rns = std::dynamic_pointer_cast<lbcrypto::CryptoParametersRNS>(cc->GetCryptoParameters());
        std::vector<std::uint64_t> moduli;
        std::vector<std::uint64_t> roots;
        for (const auto& params : {cc->GetElementParams(), rns->GetParamsP()})
            for (const auto& t : params->GetParams()) {
                moduli.push_back(t->GetModulus().ConvertToInt());
                roots.push_back(t->GetRootOfUnity().ConvertToInt());
            }
        check(rec.ring_dim == cc->GetRingDimension() && rec.moduli == moduli && rec.roots == roots &&
                  moduli.size() > cc->GetElementParams()->GetParams().size(),
              "ring_dim, moduli (Q then P) and roots are the context's");
    }

    // Each object holds exactly the limbs the recorder addressed, in layout order.
    check_object(rec, "input:x", binding::Kind::Input, elements(x));
    check_object(rec, "output:y", binding::Kind::Output, elements(y));
    const auto tag = x->GetKeyTag();
    const auto& relin = lbcrypto::CryptoContextImpl<DCRTPoly>::GetAllEvalMultKeys().at(tag);
    check(relin.size() == 1, "one EvalMult key");
    check_object(rec, "key:relin", binding::Kind::Key, rows(relin.front()));
    const auto& autos = *lbcrypto::CryptoContextImpl<DCRTPoly>::GetAllEvalAutomorphismKeys().at(tag);
    check(autos.size() == 1, "one automorphism key");
    for (const auto& [g, key] : autos)
        check_object(rec, "key:galois:" + std::to_string(g), binding::Kind::Key, rows(key));

    // Against the trace: the program reads every input limb and writes every output limb.
    {
        const auto trace =
            niobium::fhetch::read_fhetch_file(prog_dir / replay.at("program_name").get<std::string>());
        check(trace.ok, "the trace reads back");
        std::set<std::uint64_t> read;
        std::set<std::uint64_t> written;
        for (const auto& inst : trace.program.instructions) {
            read.insert(inst.src1);
            read.insert(inst.src2);
            written.insert(inst.dest);
        }
        const auto in = addresses(*rec.find("input:x"));
        const auto out = addresses(*rec.find("output:y"));
        check(std::includes(read.begin(), read.end(), in.begin(), in.end()),
              "the trace reads all " + std::to_string(in.size()) + " input limbs");
        check(std::includes(written.begin(), written.end(), out.begin(), out.end()),
              "the trace writes all " + std::to_string(out.size()) + " output limbs");
    }

    // Output metadata.
    {
        const auto meta = binding::OutputMetadata::read(prog_dir / (prog + ".nbom"));
        const auto* e = meta.find("output:y");
        check(meta.entries.size() == 1 && e != nullptr && e->scaling_factor == y->GetScalingFactor() &&
                  e->scale_degree == y->GetNoiseScaleDeg() && e->slots == y->GetSlots(),
              "output metadata: y's scaling factor, scale degree and slots");
    }

    // reset() clears the capture: a recording with nothing tagged writes neither file.
    compiler.reset();
    compiler.set_program_info("binding_capture_empty", "1.0", "nothing tagged");
    compiler.set_program_directory(dir / "empty");
    compiler.start();
    compiler.stop();
    const auto empty_dir = compiler.get_program_directory();
    const auto empty = compiler.program_name();
    check(!std::filesystem::exists(empty_dir / (empty + ".nbbr")) && !std::filesystem::exists(empty_dir / (empty + ".nbom")),
          "after reset, a recording with nothing tagged writes neither file");

    // A capture that fails (here an input under moduli the program does not
    // have) writes neither file, and removes an earlier recording's.
    compiler.reset();
    compiler.set_program_info("binding_capture_failed", "1.0", "an input under other moduli");
    compiler.set_program_directory(dir / "failed");
    const auto failed_dir = compiler.get_program_directory();
    const auto failed = compiler.program_name();
    std::filesystem::create_directories(failed_dir);
    std::ofstream(failed_dir / (failed + ".nbbr")) << "an earlier recording's";
    auto other_cc = make_context(59);
    auto other_kp = other_cc->KeyGen();
    auto z = other_cc->Encrypt(other_kp.publicKey, other_cc->MakeCKKSPackedPlaintext(xs));
    compiler.tag_input("x", x);
    compiler.tag_input("z", z);
    compiler.start();
    compiler.probe("y", y);
    compiler.stop();
    check(!std::filesystem::exists(failed_dir / (failed + ".nbbr")) &&
              !std::filesystem::exists(failed_dir / (failed + ".nbom")),
          "a failed capture writes neither file and removes stale ones");

    // A name that makes no valid label (here a space) fails the capture, not
    // the recording, and the warning says the program will not accept uploads.
    compiler.reset();
    compiler.set_program_info("binding_capture_bad_name", "1.0", "an input name with a space");
    compiler.set_program_directory(dir / "bad_name");
    std::ostringstream said;
    auto* const out = std::cout.rdbuf(said.rdbuf());
    compiler.tag_input("query 1", x);
    compiler.start();
    compiler.probe("y", y);
    compiler.stop();
    std::cout.rdbuf(out);
    const auto bad_dir = compiler.get_program_directory();
    const auto bad = compiler.program_name();
    check(std::filesystem::exists(bad_dir) && !std::filesystem::exists(bad_dir / (bad + ".nbbr")) &&
              !std::filesystem::exists(bad_dir / (bad + ".nbom")),
          "an input name that is no valid label records, with neither file");
    const auto warning = said.str();
    check(warning.find("'input:query 1'") != std::string::npos &&
              warning.find("will not accept uploads") != std::string::npos,
          "and the warning names the label and says the program will not accept uploads");

    // A name tagged twice: each tag is its own input (input:x, then input:x_1),
    // so the second does not replace the first in the record.
    compiler.reset();
    compiler.set_program_info("binding_capture_repeat", "1.0", "one name tagged twice");
    compiler.set_program_directory(dir / "repeat");
    auto x2 = cc->Encrypt(kp.publicKey, cc->MakeCKKSPackedPlaintext(xs));
    compiler.tag_input("x", x);
    compiler.tag_input("x", x2);
    compiler.start();
    auto sum = cc->EvalAdd(x, x2);
    compiler.probe("sum", sum);
    compiler.stop();
    {
        const auto repeat_dir = compiler.get_program_directory();
        const auto repeat = compiler.program_name();
        const auto repeat_rec = binding::BindingRecord::read(repeat_dir / (repeat + ".nbbr"));
        check(repeat_rec.objects.size() == 3, "a name tagged twice: 3 objects, input:x, input:x_1 and output:sum");
        check_object(repeat_rec, "input:x", binding::Kind::Input, elements(x));
        check_object(repeat_rec, "input:x_1", binding::Kind::Input, elements(x2));
        const auto* first = repeat_rec.find("input:x");
        const auto* second = repeat_rec.find("input:x_1");
        bool disjoint = false;
        if (first != nullptr && second != nullptr) {
            const auto a = addresses(*first);
            const auto b = addresses(*second);
            std::vector<std::uint64_t> shared;
            std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(shared));
            disjoint = !a.empty() && !b.empty() && shared.empty();
        }
        check(disjoint, "input:x and input:x_1 share no limb");
    }

    // A name with ':' in it is a name like any other, tagged once or twice.
    compiler.reset();
    compiler.set_program_info("binding_capture_colon", "1.0", "names with ':'");
    compiler.set_program_directory(dir / "colon");
    said.str("");
    std::cout.rdbuf(said.rdbuf());
    compiler.tag_input("x:y", x);
    compiler.tag_input("x:y", x2);
    compiler.start();
    auto colon_sum = cc->EvalAdd(x, x2);
    compiler.probe("r:0", colon_sum);
    compiler.stop();
    std::cout.rdbuf(out);
    {
        const auto colon_rec = record_written();
        check(colon_rec.objects.size() == 3 && said.str().find("will not accept uploads") == std::string::npos,
              "names with ':': 3 objects and no warning");
        check_object(colon_rec, "input:x:y", binding::Kind::Input, elements(x));
        check_object(colon_rec, "input:x:y_1", binding::Kind::Input, elements(x2));
        check_object(colon_rec, "output:r:0", binding::Kind::Output, elements(colon_sum));
        const auto meta_path = compiler.get_program_directory() / (compiler.program_name() + ".nbom");
        check(std::filesystem::exists(meta_path) && binding::OutputMetadata::read(meta_path).find("output:r:0") != nullptr,
              "and the output metadata has output:r:0");
    }
    check(count_kind(rec, binding::Kind::Constant) == 0, "the toy program records no constant");

    // Bootstrapping's precomputation: one const:boot:<n> per plaintext. Nothing
    // else is tagged, so the constants alone give the record its primes.
    compiler.reset();
    init();
    compiler.set_program_info("binding_capture_boot", "1.0", "bootstrapping set up");
    compiler.set_program_directory(dir / "boot");
    const auto boot_cc = make_bootstrap_context();
    compiler.capture_crypto_context(boot_cc);
    compiler.start();
    compiler.stop();
    {
        const auto boot_rec = record_written();
        const auto plaintexts = boot_plaintexts(boot_cc);
        check(!plaintexts.empty() && boot_rec.objects.size() == plaintexts.size() &&
                  holds_constants(boot_rec, plaintexts, binding::boot_constant_label),
              "each of the " + std::to_string(plaintexts.size()) +
                  " precomputed plaintexts is const:boot:<n>, in .bp.bin's order");
        const auto rns = std::dynamic_pointer_cast<lbcrypto::CryptoParametersRNS>(boot_cc->GetCryptoParameters());
        std::vector<std::uint64_t> moduli;
        for (const auto& params : {boot_cc->GetElementParams(), rns->GetParamsP()})
            for (const auto& t : params->GetParams()) moduli.push_back(t->GetModulus().ConvertToInt());
        check(boot_rec.ring_dim == boot_cc->GetRingDimension() && boot_rec.moduli == moduli,
              "and the record's ring and moduli (Q then P) are the context's");
    }

    // Polynomials captured inside an operation: const:op:<n>, from 0 in each recording.
    const auto op_recording = [&](const std::string& name, const std::vector<const DCRTPoly*>& polys) {
        compiler.reset();
        compiler.set_program_info(name, "1.0", "constants captured inside an operation");
        compiler.set_program_directory(dir / name);
        compiler.tag_input("x", x);
        compiler.start();
        for (const auto* poly : polys) niobium::detail::save_dcrt_poly_as_input(poly);
        compiler.probe("y", y);
        compiler.stop();
        return record_written();
    };
    const auto p0 = cc->MakeCKKSPackedPlaintext(xs);
    const auto p1 = cc->MakeCKKSPackedPlaintext(std::vector<double>{1.0, 2.0});
    const std::vector<const DCRTPoly*> ops{&p0->GetElement<DCRTPoly>(), &p1->GetElement<DCRTPoly>()};
    const auto op_rec = op_recording("binding_capture_op", ops);
    check(count_kind(op_rec, binding::Kind::Constant) == 2 && holds_constants(op_rec, ops, binding::op_constant_label),
          "two polynomials captured inside an operation are const:op:0 and const:op:1");
    const auto again = op_recording("binding_capture_op_again", {ops[1]});
    check(count_kind(again, binding::Kind::Constant) == 1 && again.find("const:op:0") != nullptr,
          "after reset(), the next recording numbers its constants from 0 again");

    // A constant at an input's addresses: the record is not valid with it, so
    // it keeps input:x and output:y, without constants, and says so.
    said.str("");
    std::cout.rdbuf(said.rdbuf());
    const auto clash = op_recording("binding_capture_clash", {&x->GetElements()[0]});
    std::cout.rdbuf(out);
    check(clash.objects.size() == 2 && clash.find("input:x") != nullptr && clash.find("output:y") != nullptr,
          "a constant at an input's addresses leaves the record its input and output, without constants");
    check(said.str().find("leaves out the recording's constants") != std::string::npos,
          "and the warning says the constants are left out");

    // A constant named with tag_label under the label the recorder gives its
    // own capture: the record keeps the named one, leaves the recorder's
    // constants out, and says so. (An input, key or output named both ways
    // has no record at all.)
    compiler.reset();
    compiler.set_program_info("binding_capture_named_clash", "1.0", "tag_label under a captured constant's label");
    compiler.set_program_directory(dir / "named_clash");
    compiler.tag_input("x", x);
    said.str("");
    std::cout.rdbuf(said.rdbuf());
    compiler.start();
    niobium::detail::save_dcrt_poly_as_input(ops[0]);
    {
        const auto& q0 = cc->GetElementParams()->GetParams().front();
        const niobium::fhetch::MRP named(niobium::fhetch::ModuliBase{q0->GetModulus().ConvertToInt()},
                                         cc->GetRingDimension());
        niobium::fhetch::tag_input("named", named);
        niobium::fhetch::tag_label(binding::op_constant_label(0), 0, named, {q0->GetRootOfUnity().ConvertToInt()});
    }
    compiler.probe("y", y);
    compiler.stop();
    std::cout.rdbuf(out);
    {
        const auto named_clash = record_written();
        const auto* constant = named_clash.find("const:op:0");
        check(named_clash.objects.size() == 3 && named_clash.find("input:x") != nullptr &&
                  named_clash.find("output:y") != nullptr && constant != nullptr &&
                  constant->kind == binding::Kind::Constant && !constant->runs.empty() &&
                  constant->runs != expected_runs(named_clash, {ops[0]}),
              "a constant tag_label names const:op:0 stays, with the input and output, and the captured one is "
              "left out");
        check(said.str().find("leaves out the recording's constants") != std::string::npos &&
                  said.str().find("will not accept uploads") == std::string::npos,
              "and the warning says the constants are left out, not that the record is refused");
    }

    // An operation's constants are their cycle's: a second cycle without
    // reset(), or the epoch after stop_epoch(), records only its own.
    compiler.reset();
    compiler.set_program_info("binding_capture_cycles", "1.0", "two cycles without reset()");
    compiler.set_program_directory(dir / "cycles");
    compiler.tag_input("x", x);
    for (const auto* poly : {ops[0], ops[1]}) {
        compiler.start();
        niobium::detail::save_dcrt_poly_as_input(poly);
        compiler.probe("y", y);
        compiler.stop();
    }
    const auto cycles = record_written();
    check(count_kind(cycles, binding::Kind::Constant) == 1 && holds_constants(cycles, {ops[1]}, binding::op_constant_label),
          "a second cycle without reset() records only its own constant, as const:op:0");
    compiler.reset();
    compiler.set_program_info("binding_capture_epochs", "1.0", "stop_epoch() then stop()");
    compiler.set_program_directory(dir / "epochs");
    compiler.tag_input("x", x);
    compiler.start();
    niobium::detail::save_dcrt_poly_as_input(ops[0]);
    compiler.stop_epoch();
    niobium::detail::save_dcrt_poly_as_input(ops[1]);
    compiler.probe("y", y);
    compiler.stop();
    const auto epochs = record_written();
    check(count_kind(epochs, binding::Kind::Constant) == 1 && holds_constants(epochs, {ops[1]}, binding::op_constant_label),
          "the epoch after stop_epoch() records only its own constant, as const:op:0");

    // Bootstrapping's constants stay with the crypto context: a second cycle
    // keeps them, and capturing the context again captures them once more,
    // not twice.
    const auto boot_count = boot_plaintexts(boot_cc).size();
    compiler.reset();
    init();
    compiler.set_program_info("binding_capture_boot_cycles", "1.0", "bootstrapping, two cycles");
    compiler.set_program_directory(dir / "boot_cycles");
    compiler.capture_crypto_context(boot_cc);
    for (int cycle = 0; cycle < 2; ++cycle) {
        compiler.start();
        compiler.stop();
    }
    const auto boot_cycles = record_written();
    check(boot_cycles.objects.size() == boot_count &&
              holds_constants(boot_cycles, boot_plaintexts(boot_cc), binding::boot_constant_label),
          "a second cycle keeps bootstrapping's constants");
    compiler.capture_crypto_context(boot_cc);
    compiler.start();
    compiler.stop();
    check(record_written().objects.size() == boot_count,
          "capturing the context again records its precomputation once");

    // A constant captured before any input, under the context an earlier
    // recording left (reset() keeps it): the record keeps the input, the
    // output and their primes, and the constant.
    compiler.reset();
    init();
    compiler.set_program_info("binding_capture_stale", "1.0", "a constant before any input");
    compiler.set_program_directory(dir / "stale");
    compiler.start();
    niobium::detail::save_dcrt_poly_as_input(ops[0]);
    compiler.tag_input("x", x);
    compiler.probe("y", y);
    compiler.stop();
    const auto stale = record_written();
    check(stale.find("input:x") != nullptr && stale.find("output:y") != nullptr && stale.moduli == rec.moduli &&
              holds_constants(stale, {ops[0]}, binding::op_constant_label),
          "a constant captured before any input, under an earlier recording's context, leaves the record its "
          "input, output and primes, and is recorded");

    // A constant OpenFHE captures itself: MultByMonomial saves its monomial
    // while it has recording paused, then multiplies by it once recording
    // resumes. A polynomial saved before start() is not the cycle's.
    compiler.reset();
    init();
    compiler.set_program_info("binding_capture_monomial", "1.0", "a monomial OpenFHE captures");
    compiler.set_program_directory(dir / "monomial");
    compiler.capture_crypto_context(cc);
    compiler.tag_input("x", x);
    niobium::detail::save_dcrt_poly_as_input(ops[0]);
    compiler.start();
    const auto shifted = cc->GetScheme()->MultByMonomial(x, 1);
    compiler.probe("y", shifted);
    compiler.stop();
    {
        const auto monomial = record_written();
        const auto* constant = monomial.find("const:op:0");
        check(count_kind(monomial, binding::Kind::Constant) == 1 && constant != nullptr &&
                  constant->runs != expected_runs(monomial, {ops[0]}),
              "a monomial MultByMonomial captures while paused is const:op:0, and a polynomial saved before "
              "start() is not recorded");
        nlohmann::json monomial_replay;
        std::ifstream(compiler.get_program_directory() / "fhetch_replay.json") >> monomial_replay;
        const auto trace = niobium::fhetch::read_fhetch_file(compiler.get_program_directory() /
                                                             monomial_replay.at("program_name").get<std::string>());
        std::set<std::uint64_t> read;
        for (const auto& inst : trace.program.instructions) read.insert({inst.src1, inst.src2});
        const auto limbs = constant != nullptr ? addresses(*constant) : std::set<std::uint64_t>{};
        check(trace.ok && !limbs.empty() && std::includes(read.begin(), read.end(), limbs.begin(), limbs.end()),
              "and the trace reads all " + std::to_string(limbs.size()) + " of its limbs");
    }

    // One polynomial captured twice: the first capture is recorded, the second
    // keeps its number and has no object, and bootstrapping's constants stay.
    // A bootstrapping plaintext captured inside the operation stays
    // const:boot:0, and its const:op:2 has no object.
    compiler.reset();
    init();
    compiler.set_program_info("binding_capture_twice", "1.0", "one polynomial captured twice");
    compiler.set_program_directory(dir / "twice");
    compiler.capture_crypto_context(boot_cc);
    const auto q0 = boot_cc->MakeCKKSPackedPlaintext(xs);
    const auto* const twice_poly = &q0->GetElement<DCRTPoly>();
    compiler.start();
    niobium::detail::save_dcrt_poly_as_input(twice_poly);
    niobium::detail::save_dcrt_poly_as_input(twice_poly);
    niobium::detail::save_dcrt_poly_as_input(boot_plaintexts(boot_cc).front());
    compiler.stop();
    const auto twice = record_written();
    check(twice.objects.size() == boot_count + 1 && holds_constants(twice, {twice_poly}, binding::op_constant_label) &&
              twice.find("const:op:1") == nullptr,
          "a polynomial captured twice is const:op:0 alone, beside bootstrapping's constants");
    check(holds_constants(twice, boot_plaintexts(boot_cc), binding::boot_constant_label) &&
              twice.find("const:op:2") == nullptr,
          "a bootstrapping plaintext captured inside an operation stays const:boot:0, with no const:op:2");

    // Plaintexts the author tags: constants, const:<name>. `tags` are tagged in
    // order after x, `added` are added to x, and `saved` are captured inside
    // an operation as well. What it warns is in `said`.
    using Tags = std::vector<std::pair<std::string, lbcrypto::Plaintext>>;
    lbcrypto::Ciphertext<DCRTPoly> plaintext_sum;
    const auto plaintext_recording = [&](const std::string& name, const Tags& tags,
                                         const std::vector<lbcrypto::Plaintext>& added,
                                         const std::vector<lbcrypto::Plaintext>& saved = {}) {
        compiler.reset();
        init();
        compiler.set_program_info(name, "1.0", "plaintexts tagged as constants");
        compiler.set_program_directory(dir / name);
        compiler.capture_crypto_context(cc);
        said.str("");
        std::cout.rdbuf(said.rdbuf());
        compiler.tag_input("x", x);
        for (const auto& [tag_name, pt] : tags) compiler.tag_input(tag_name, pt);
        compiler.start();
        plaintext_sum = x;
        for (auto pt : added) plaintext_sum = cc->EvalAdd(plaintext_sum, pt);  // EvalAdd takes a Plaintext&
        for (const auto& pt : saved) niobium::detail::save_dcrt_poly_as_input(&pt->GetElement<DCRTPoly>());
        compiler.probe("y", plaintext_sum);
        compiler.stop();
        std::cout.rdbuf(out);
        return record_written();
    };
    const auto element = [](const lbcrypto::Plaintext& pt) { return &pt->GetElement<DCRTPoly>(); };
    // `rec` holds `label` as a constant with exactly `pt`'s limbs.
    const auto is_constant = [&](const binding::BindingRecord& r, const std::string& label,
                                 const lbcrypto::Plaintext& pt) {
        return holds_constants(r, {element(pt)}, [&](std::size_t) { return label; });
    };
    const auto left_out_alone = [&](const std::string& what) {
        return said.str().find(what) != std::string::npos &&
               said.str().find("leaves out that constant, and keeps the rest") != std::string::npos &&
               said.str().find("leaves out the recording's constants") == std::string::npos;
    };
    const auto no_warning = [&] { return said.str().find("WARNING") == std::string::npos; };
    // The lines of `said` that warn, for a failed check to show.
    const auto warnings = [&] {
        std::istringstream lines(said.str());
        std::string text;
        for (std::string line; std::getline(lines, line);)
            if (line.find("WARNING") != std::string::npos) text += "\n         " + line;
        return text;
    };
    const auto w0 = cc->MakeCKKSPackedPlaintext(xs);
    const auto w1 = cc->MakeCKKSPackedPlaintext(std::vector<double>{1.0, 2.0});
    {
        const auto tagged = plaintext_recording("binding_capture_plaintext", {{"w", w0}}, {w0});
        check(tagged.objects.size() == 3 && count_kind(tagged, binding::Kind::Input) == 1 &&
                  tagged.find("input:x") != nullptr && tagged.find("output:y") != nullptr &&
                  tagged.find("input:w") == nullptr,
              "a tagged plaintext: 3 objects, input:x, output:y and a constant, and no input:w");
        check_object(tagged, "const:w", binding::Kind::Constant, {element(w0)});
        nlohmann::json tagged_replay;
        std::ifstream(compiler.get_program_directory() / "fhetch_replay.json") >> tagged_replay;
        const auto trace = niobium::fhetch::read_fhetch_file(compiler.get_program_directory() /
                                                             tagged_replay.at("program_name").get<std::string>());
        std::set<std::uint64_t> read;
        for (const auto& inst : trace.program.instructions) read.insert({inst.src1, inst.src2});
        const auto* constant = tagged.find("const:w");
        const auto limbs = constant != nullptr ? addresses(*constant) : std::set<std::uint64_t>{};
        std::vector<std::uint64_t> limbs_read;
        std::set_intersection(read.begin(), read.end(), limbs.begin(), limbs.end(), std::back_inserter(limbs_read));
        check(trace.ok && limbs.size() == element(w0)->GetNumOfElements() && !limbs_read.empty(),
              "const:w holds all " + std::to_string(limbs.size()) + " limbs of the plaintext, and the trace reads " +
                  std::to_string(limbs_read.size()) + " of them");

        // reset() cleared const:w: the same program without the tag has none.
        const auto untagged = plaintext_recording("binding_capture_plaintext_untagged", {}, {w0});
        check(untagged.objects.size() == 2 && count_kind(untagged, binding::Kind::Constant) == 0,
              "after reset(), a plaintext the program adds without tagging is not in the record");
        check_object(untagged, "input:x", binding::Kind::Input, elements(x));
        check_object(untagged, "output:y", binding::Kind::Output, elements(plaintext_sum));

        const auto unused = plaintext_recording("binding_capture_plaintext_unused", {{"w", w0}}, {w1});
        check(count_kind(unused, binding::Kind::Constant) == 1 && is_constant(unused, "const:w", w0),
              "a tagged plaintext the program never reads is const:w, with every limb");

        const auto low = cc->MakeCKKSPackedPlaintext(xs, 1, 1);
        const auto lower = plaintext_recording("binding_capture_plaintext_level", {{"w", w0}, {"low", low}}, {low});
        const auto* low_constant = lower.find("const:low");
        check(element(low)->GetNumOfElements() < element(w0)->GetNumOfElements() && low_constant != nullptr &&
                  addresses(*low_constant).size() == element(low)->GetNumOfElements() &&
                  is_constant(lower, "const:low", low) && is_constant(lower, "const:w", w0),
              "a plaintext at a lower level is a constant of its " +
                  std::to_string(element(low)->GetNumOfElements()) + " limbs");
    }
    {
        const auto two = plaintext_recording("binding_capture_plaintext_repeat", {{"w", w0}, {"w", w1}}, {w0, w1});
        check(count_kind(two, binding::Kind::Constant) == 2 && is_constant(two, "const:w", w0) &&
                  is_constant(two, "const:w_1", w1),
              "a name tagged for two plaintexts: const:w and const:w_1");

        const auto same = plaintext_recording("binding_capture_plaintext_twice", {{"w", w0}, {"w", w0}}, {w0});
        check(count_kind(same, binding::Kind::Constant) == 1 && is_constant(same, "const:w", w0),
              "one plaintext tagged twice is const:w alone");
        check(no_warning(), "without a warning" + warnings());

        // A name a ciphertext and a plaintext share, in both orders.
        const auto after = plaintext_recording("binding_capture_plaintext_shared", {{"x", w0}}, {w0});
        check(after.objects.size() == 3 && after.find("input:x") != nullptr && is_constant(after, "const:x_1", w0),
              "a plaintext tagged x after a ciphertext x: input:x and const:x_1");
        compiler.reset();
        init();
        compiler.set_program_info("binding_capture_plaintext_shared_first", "1.0", "a plaintext, then a ciphertext");
        compiler.set_program_directory(dir / "plaintext_shared_first");
        compiler.capture_crypto_context(cc);
        compiler.tag_input("s", w0);
        compiler.tag_input("s", x);
        compiler.start();
        auto w0_ref = w0;
        const auto shared_sum = cc->EvalAdd(x, w0_ref);
        compiler.probe("y", shared_sum);
        compiler.stop();
        const auto before = record_written();
        check(before.objects.size() == 3 && is_constant(before, "const:s", w0) && before.find("input:s") == nullptr,
              "a plaintext tagged s before a ciphertext s: const:s, and no input:s");
        check_object(before, "input:s_1", binding::Kind::Input, elements(x));

        // Tagged again after clear_captured_inputs(): the later plaintext is const:s.
        compiler.clear_captured_inputs();
        compiler.tag_input("s", w1);
        compiler.start();
        auto w1_ref = w1;
        compiler.probe("y", cc->EvalAdd(x, w1_ref));
        compiler.stop();
        const auto retagged = record_written();
        check(count_kind(retagged, binding::Kind::Constant) == 1 && is_constant(retagged, "const:s", w1) &&
                  retagged.find("input:s_1") != nullptr,
              "a plaintext tagged s again after clear_captured_inputs() replaces const:s, and the input stays");
    }
    {
        // The numbered constants come first, and a tagged plaintext never costs one.
        const auto saved = plaintext_recording("binding_capture_plaintext_saved", {{"w", w0}}, {w0}, {w0, w1});
        check(count_kind(saved, binding::Kind::Constant) == 2 && saved.find("const:w") == nullptr,
              "a tagged plaintext captured inside an operation: two constants, and no const:w");
        check(is_constant(saved, "const:op:0", w0), "the tagged plaintext is const:op:0");
        check(is_constant(saved, "const:op:1", w1), "and the other captured polynomial const:op:1");
        check(no_warning(), "without a warning" + warnings());

        const auto named = plaintext_recording("binding_capture_plaintext_boot_name", {{"boot:0", w0}}, {w0});
        check(count_kind(named, binding::Kind::Constant) == 1 && is_constant(named, "const:boot:0", w0),
              "a plaintext tagged boot:0, without bootstrapping, is const:boot:0");

        const auto taken = plaintext_recording("binding_capture_plaintext_taken", {{"op:0", w0}}, {w0}, {w1});
        check(taken.objects.size() == 3 && is_constant(taken, "const:op:0", w1),
              "a plaintext tagged op:0 beside a captured const:op:0 is left out, and const:op:0 stays");
        check(left_out_alone("const:op:0"), "and the warning names const:op:0 and says the rest is kept");

        const auto bad = plaintext_recording("binding_capture_plaintext_bad_name", {{"my weights", w0}, {"w", w0}},
                                             {w0}, {w1});
        check(bad.objects.size() == 4 && is_constant(bad, "const:op:0", w1) && is_constant(bad, "const:w", w0),
              "a plaintext tagged 'my weights' is left out alone: const:op:0 and const:w stay");
        check(left_out_alone("'my weights'"), "and the warning names it and says the rest is kept");

        // Beside bootstrapping's constants, which stay too.
        compiler.reset();
        init();
        compiler.set_program_info("binding_capture_plaintext_boot", "1.0", "tagged plaintexts beside bootstrapping");
        compiler.set_program_directory(dir / "plaintext_boot");
        compiler.capture_crypto_context(boot_cc);
        const auto b0 = boot_cc->MakeCKKSPackedPlaintext(xs);
        said.str("");
        std::cout.rdbuf(said.rdbuf());
        compiler.tag_input("my weights", b0);
        compiler.tag_input("boot:0", b0);
        compiler.tag_input("w", b0);
        compiler.start();
        compiler.stop();
        std::cout.rdbuf(out);
        const auto beside = record_written();
        check(beside.objects.size() == boot_count + 1 &&
                  holds_constants(beside, boot_plaintexts(boot_cc), binding::boot_constant_label) &&
                  is_constant(beside, "const:w", b0),
              "plaintexts tagged 'my weights' and boot:0 beside bootstrapping are left out alone: its " +
                  std::to_string(boot_count) + " constants and const:w stay");
        check(left_out_alone("'my weights'") && left_out_alone("another object is already const:boot:0"),
              "and the warnings name both and say the rest is kept");
    }

    std::filesystem::remove_all(dir);
    std::cout << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed != 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
