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
 * @brief A producer that records through the IR builder alone names its
 *        objects with tag_label and tag_output_metadata, and the recorder
 *        writes them as the binding record and output metadata
 *        (docs/BINDING_RECORD.md).
 *
 * Records a program over N = 1024 with no crypto context: a ciphertext input
 * x = (c0, c1) over Q = {q1, q2}, a one-digit relinearization key over
 * Q·P = {q1, q2, q3}, and an output y = (c0 + c1, c1 * a0). Checks that
 *  - fhetch_replay.json names <prog>.nbbr and <prog>.nbom;
 *  - the record's ring dimension is the residues', and its moduli and roots
 *    are the labels', each prime once;
 *  - input:x, key:relin and output:y hold exactly the labelled residues'
 *    addresses, at the big polynomials the labels gave;
 *  - the output metadata is the one tag_output_metadata gave;
 *  - a label's name is the namer's choice (input:x:y, key:anything,
 *    key:a:b:c, output:r:0): only its kind prefix says what the object is;
 *  - a prime the trace transforms is labelled at the root its transforms
 *    use: the one they name, or for those that name none the minimal
 *    primitive 2N-th root (OpenFHE's RootOfUnity); a prime it never
 *    transforms keeps the label's;
 *  - a label that gives a prime no root labels it at the minimal one, as a
 *    transform that names none runs at it, whether the trace transforms the
 *    prime or not; the trace transforming it at another root refuses it;
 *  - a label set the recorder cannot write whole (a root that is not a
 *    primitive 2N-th root of unity, or not the one the trace transforms the
 *    prime at, among them) records the program with neither file and a
 *    warning that names the problem;
 *  - tag_label rejects an MRP its roots do not match;
 *  - start() clears labels given before it.
 */
#include "niobium/binding_record.h"
#include "niobium/compiler.h"
#include "niobium/fhetch_api.h"
#include "niobium/fhetch_recording.h"
#include "niobium/output_metadata.h"

#include "math/math-hal.h"
#include "math/nbtheory.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

namespace binding = niobium::binding;
namespace fhetch = niobium::fhetch;
namespace recording = niobium::fhetch::recording;
using fhetch::ModuliBase;
using fhetch::MRP;

namespace {

int g_failed = 0;
int g_passed = 0;

void check(bool ok, const std::string& what) {
    std::cout << (ok ? "  ok   " : "  FAIL ") << what << '\n';
    ++(ok ? g_passed : g_failed);
}

constexpr std::uint64_t kRingDim = 1024;
constexpr std::uint64_t kQ1 = 0x3FFFFE80001ULL;
constexpr std::uint64_t kQ2 = 0x40000560001ULL;
constexpr std::uint64_t kQ3 = 0x40000003001ULL;

std::uint64_t mul_mod(std::uint64_t a, std::uint64_t b, std::uint64_t q) {
    return static_cast<std::uint64_t>(static_cast<unsigned __int128>(a) * b % q);
}

std::uint64_t pow_mod(std::uint64_t base, std::uint64_t exp, std::uint64_t q) {
    std::uint64_t r = 1;
    for (base %= q; exp > 0; exp >>= 1U) {
        if ((exp & 1U) != 0U) r = mul_mod(r, base, q);
        base = mul_mod(base, base, q);
    }
    return r;
}

// A primitive 2N-th root of unity mod q: g^((q - 1) / 2N) for a quadratic
// non-residue g, whose N-th power is -1.
std::uint64_t root_of(std::uint64_t q) {
    std::uint64_t g = 2;
    while (pow_mod(g, (q - 1) / 2, q) != q - 1) ++g;
    return pow_mod(g, (q - 1) / (2 * kRingDim), q);
}

const std::uint64_t kRoot1 = root_of(kQ1);
const std::uint64_t kRoot2 = root_of(kQ2);
const std::uint64_t kRoot3 = root_of(kQ3);

const ModuliBase kQ{kQ1, kQ2};
const ModuliBase kQP{kQ1, kQ2, kQ3};
using Roots = std::vector<std::optional<std::uint64_t>>;
const Roots kRootsQ{kRoot1, kRoot2};
const Roots kRootsQP{kRoot1, kRoot2, kRoot3};

// The root a transform of q1 that names none runs at.
const std::uint64_t kMinimalRoot1 =
    lbcrypto::RootOfUnity<NativeInteger>(2 * kRingDim, NativeInteger(kQ1)).ConvertToInt();

// The program's polynomials, made after start(), which resets the addresses.
struct Program {
    MRP c0{kQ, kRingDim};
    MRP c1{kQ, kRingDim};
    MRP b0{kQP, kRingDim};
    MRP a0{kQP, kRingDim};
    MRP y0;
    MRP y1;
};

Program record_ops() {
    Program p;
    fhetch::tag_input("c0", p.c0);
    fhetch::tag_input("c1", p.c1);
    fhetch::tag_input("b0", p.b0);
    fhetch::tag_input("a0", p.a0);
    p.y0 = fhetch::mr_addp(p.c0, p.c1);
    p.y1 = fhetch::mr_mulp(p.c1, fhetch::mr_subset(p.a0, kQ));
    fhetch::tag_output("y0", p.y0);
    fhetch::tag_output("y1", p.y1);
    return p;
}

// Every label the program's objects take, q1 at `root1` (none: the minimal
// one), and y's output metadata.
void label_all(const Program& p, std::optional<std::uint64_t> root1 = kRoot1) {
    const Roots q{root1, kRoot2};
    const Roots qp{root1, kRoot2, kRoot3};
    fhetch::tag_label("input:x", 0, p.c0, q);
    fhetch::tag_label("input:x", 1, p.c1, q);
    fhetch::tag_label("key:relin", 0, p.b0, qp);
    fhetch::tag_label("key:relin", 1, p.a0, qp);
    fhetch::tag_label("output:y", 0, p.y0, q);
    fhetch::tag_label("output:y", 1, p.y1, q);
    fhetch::tag_output_metadata("output:y", 0x1p40, 1, 512);
}

// Transforms of c0's q1 residue: at `omega`, or at no named root.
void transform_q1(const Program& p, std::optional<std::uint64_t> omega) {
    if (omega)
        fhetch::sr_ntt_with_root(p.c0[kQ1], kQ1, *omega);
    else
        fhetch::sr_ntt(p.c0[kQ1], kQ1);
}

struct Recorded {
    std::filesystem::path dir;
    std::string prog;
    std::string said;  // what the recording printed
    bool has_record() const { return std::filesystem::exists(dir / (prog + ".nbbr")); }
    bool has_metadata() const { return std::filesystem::exists(dir / (prog + ".nbom")); }
};

// Records the program into its own directory, labelled by `label`.
Recorded record(const std::filesystem::path& root, const std::string& name,
                const std::function<void(const Program&)>& label) {
    auto& compiler = niobium::compiler();
    compiler.reset();
    compiler.set_program_info(name, "1.0", "binding labels");
    compiler.set_program_directory(root / name);
    std::ostringstream said;
    auto* const out = std::cout.rdbuf(said.rdbuf());
    compiler.start();
    const auto program = record_ops();
    label(program);
    compiler.stop();
    std::cout.rdbuf(out);
    return Recorded{compiler.get_program_directory(), compiler.program_name(), said.str()};
}

// A label set the recorder cannot write whole: the program records, with
// neither file, and the warning says why.
void check_refused(const std::filesystem::path& root, const std::string& name, const std::string& why,
                   const std::function<void(const Program&)>& label) {
    const auto r = record(root, name, label);
    const bool warned = r.said.find(why) != std::string::npos &&
                        r.said.find("will not accept uploads") != std::string::npos;
    check(std::filesystem::exists(r.dir) && !r.has_record() && !r.has_metadata() && warned,
          name + ": records with neither file, and warns \"" + why + "\"");
    if (!warned) std::cout << r.said;
}

using LimbKey = std::tuple<std::uint16_t, std::uint64_t, std::uint64_t>;  // big poly, prime, address

void append_run(const binding::BindingRecord& rec, const binding::Run& run, std::vector<LimbKey>& limbs) {
    for (std::uint16_t k = 0; k < run.limb_count; ++k)
        limbs.emplace_back(run.big_poly, rec.moduli.at(run.first_modulus + k), run.first_address + k);
}

// An object's limbs, as (big poly, prime, address), sorted.
std::vector<LimbKey> limbs_of(const binding::BindingRecord& rec, const binding::Object& obj) {
    std::vector<LimbKey> limbs;
    for (const auto& run : obj.runs) append_run(rec, run, limbs);
    std::sort(limbs.begin(), limbs.end());
    return limbs;
}

void append_big_poly(std::uint16_t big_poly, const MRP& m, std::vector<LimbKey>& limbs) {
    for (const auto q : m.base()) limbs.emplace_back(big_poly, q, recording::polynomial_address(m[q]));
}

// The limbs `big_polys[i]` gives big polynomial i, sorted.
std::vector<LimbKey> expected_limbs(const std::vector<MRP>& big_polys) {
    std::vector<LimbKey> limbs;
    for (std::size_t i = 0; i < big_polys.size(); ++i)
        append_big_poly(static_cast<std::uint16_t>(i), big_polys[i], limbs);
    std::sort(limbs.begin(), limbs.end());
    return limbs;
}

void check_object(const binding::BindingRecord& rec, const std::string& label, binding::Kind kind,
                  const std::vector<MRP>& big_polys) {
    const auto* obj = rec.find(label);
    check(obj != nullptr && obj->kind == kind && obj->poly_count == big_polys.size() &&
              limbs_of(rec, *obj) == expected_limbs(big_polys),
          label + ": its kind, and the labelled residues' addresses at their big polynomials");
}

void check_written(const std::filesystem::path& root) {
    Program program;
    const auto r = record(root, "labelled", [&](const Program& p) {
        program = p;
        label_all(p);
    });

    nlohmann::json replay;
    std::ifstream(r.dir / "fhetch_replay.json") >> replay;
    const auto& files = replay.at("files");
    check(files.value("binding_record", "") == r.prog + ".nbbr" &&
              files.value("output_metadata", "") == r.prog + ".nbom",
          "fhetch_replay.json names " + r.prog + ".nbbr and " + r.prog + ".nbom");
    if (!r.has_record() || !r.has_metadata()) {
        check(false, "both files written");
        std::cout << r.said;
        return;
    }

    const auto rec = binding::BindingRecord::read(r.dir / (r.prog + ".nbbr"));
    check(rec.ring_dim == kRingDim, "the ring dimension is the residues'");
    check(rec.moduli == std::vector<std::uint64_t>{kQ1, kQ2, kQ3} &&
              rec.roots == std::vector<std::uint64_t>{kRoot1, kRoot2, kRoot3},
          "the moduli and roots are the labels', each prime once");
    check(rec.objects.size() == 3, "3 objects: input, key, output");
    check_object(rec, "input:x", binding::Kind::Input, {program.c0, program.c1});
    check_object(rec, "key:relin", binding::Kind::Key, {program.b0, program.a0});
    check_object(rec, "output:y", binding::Kind::Output, {program.y0, program.y1});

    const auto meta = binding::OutputMetadata::read(r.dir / (r.prog + ".nbom"));
    const auto* y = meta.find("output:y");
    check(meta.entries.size() == 1 && y != nullptr && y->scaling_factor == 0x1p40 && y->scale_degree == 1 &&
              y->slots == 512,
          "the output metadata is tag_output_metadata's");
}

// Names that say nothing about their objects record like the recorder's own:
// the key's limbs are the same under either name.
void check_opaque_names(const std::filesystem::path& root) {
    for (const std::string key : {"key:anything", "key:a:b:c"}) {
        const auto name = "opaque_" + std::to_string(key.size());
        Program program;
        const auto r = record(root, name, [&](const Program& p) {
            program = p;
            fhetch::tag_label("input:x:y", 0, p.c0, kRootsQ);
            fhetch::tag_label("input:x:y", 1, p.c1, kRootsQ);
            fhetch::tag_label(key, 0, p.b0, kRootsQP);
            fhetch::tag_label(key, 1, p.a0, kRootsQP);
            fhetch::tag_label("output:r:0", 0, p.y0, kRootsQ);
            fhetch::tag_label("output:r:0", 1, p.y1, kRootsQ);
            fhetch::tag_output_metadata("output:r:0", 0x1p40, 1, 512);
        });
        if (!r.has_record() || !r.has_metadata()) {
            check(false, name + ": both files written");
            std::cout << r.said;
            continue;
        }
        const auto rec = binding::BindingRecord::read(r.dir / (r.prog + ".nbbr"));
        check(rec.objects.size() == 3, name + ": 3 objects");
        check_object(rec, "input:x:y", binding::Kind::Input, {program.c0, program.c1});
        check_object(rec, key, binding::Kind::Key, {program.b0, program.a0});
        check_object(rec, "output:r:0", binding::Kind::Output, {program.y0, program.y1});
        check(binding::OutputMetadata::read(r.dir / (r.prog + ".nbom")).find("output:r:0") != nullptr,
              name + ": the output metadata is under the output's label");
    }
}

void check_refusals(const std::filesystem::path& root) {
    check_refused(root, "twice", "input:x's big polynomial 0 is named twice", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("input:x", 0, p.c1, kRootsQ);
    });
    check_refused(root, "left_out", "key:relin:3's big polynomial 0 is not named", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("key:relin:3", 1, p.a0, kRootsQP);
    });
    check_refused(root, "odd_key", "a (b, a) pair per digit", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("key:galois:5", 0, p.b0, kRootsQP);
    });
    check_refused(root, "two_roots", "comes at roots", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("input:z", 0, p.c0, {pow_mod(kRoot1, 3, kQ1), kRoot2});
    });
    check_refused(root, "not_a_root", "is not a primitive root of unity", [](const Program& p) {
        fhetch::tag_label("input:x", 0, p.c0, {kRoot1, mul_mod(kRoot2, kRoot2, kQ2)});
        fhetch::tag_label("input:x", 1, p.c1, {kRoot1, mul_mod(kRoot2, kRoot2, kQ2)});
    });
    check_refused(root, "other_ring", "ring dimension 512", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("input:z", 0, MRP(kQ, kRingDim / 2), kRootsQ);
    });
    check_refused(root, "no_prefix", "x has no kind prefix", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("x", 0, p.c0, kRootsQ);
    });
    check_refused(root, "bad_label", "input:a b", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("input:a b", 0, p.c0, kRootsQ);
    });
    check_refused(root, "no_name", "'key:' has no name after 'key:'", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("key:", 0, p.b0, kRootsQP);
    });
    check_refused(root, "unknown_kind", "secret:x has no kind prefix", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("secret:x", 0, p.c0, kRootsQ);
    });
    check_refused(root, "too_long", "is not 1 to 255 bytes", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("input:" + std::string(250, 'a'), 0, p.c0, kRootsQ);
    });
    check_refused(root, "no_metadata", "output:w has no output metadata", [](const Program& p) {
        label_all(p);
        fhetch::tag_label("output:w", 0, p.y0, kRootsQ);
    });
    check_refused(root, "stray_metadata", "which no tag_label names an output", [](const Program& p) {
        label_all(p);
        fhetch::tag_output_metadata("output:w", 0x1p40, 1, 512);
    });
    check_refused(root, "metadata_twice", "output:y's output metadata is given twice", [](const Program& p) {
        label_all(p);
        fhetch::tag_output_metadata("output:y", 0x1p40, 1, 512);
    });
}

// The trace's transforms fix the roots of the primes they transform.
void check_trace_roots(const std::filesystem::path& root) {
    check(kMinimalRoot1 != kRoot1, "the test's q1 root is not the minimal one");
    const auto written = [&](const std::string& name, const std::function<void(const Program&)>& label) {
        const auto r = record(root, name, label);
        check(r.has_record() && r.has_metadata(), name + ": writes both files");
        if (!r.has_record()) std::cout << r.said;
    };
    written("named_root", [](const Program& p) {
        fhetch::mr_ntt_with_roots(p.c0, {kRoot1, kRoot2});
        label_all(p);
    });
    written("default_root", [](const Program& p) {
        transform_q1(p, std::nullopt);
        label_all(p, kMinimalRoot1);
    });
    // A label that gives q1 no root: the record holds the minimal one.
    const auto at_default = [&](const std::string& name, const std::function<void(const Program&)>& ops) {
        const auto r = record(root, name, [&](const Program& p) {
            ops(p);
            label_all(p, std::nullopt);
        });
        bool minimal = false;
        if (r.has_record()) {
            const auto rec = binding::BindingRecord::read(r.dir / (r.prog + ".nbbr"));
            minimal = !rec.roots.empty() && rec.moduli.front() == kQ1 && rec.roots.front() == kMinimalRoot1 &&
                      rec.roots.at(1) == kRoot2;
        }
        check(r.has_record() && r.has_metadata() && minimal, name + ": writes both files, q1 at the minimal root");
        if (!r.has_record()) std::cout << r.said;
    };
    at_default("no_root_transformed", [](const Program& p) { transform_q1(p, std::nullopt); });
    at_default("no_root_untransformed", [](const Program&) {});
    check_refused(root, "no_root_but_named",
                  "gives prime " + std::to_string(kQ1) + " root " + std::to_string(kMinimalRoot1) +
                      ", but the trace transforms it at " + std::to_string(kRoot1),
                  [](const Program& p) {
                      transform_q1(p, kRoot1);
                      label_all(p, std::nullopt);
                  });
    check_refused(root, "not_the_default_root",
                  "gives prime " + std::to_string(kQ1) + " root " + std::to_string(kRoot1) +
                      ", but the trace transforms it at " + std::to_string(kMinimalRoot1),
                  [](const Program& p) {
                      transform_q1(p, std::nullopt);
                      label_all(p);
                  });
    check_refused(root, "not_the_named_root", "but the trace transforms it at", [](const Program& p) {
        transform_q1(p, pow_mod(kRoot1, 3, kQ1));
        label_all(p);
    });
    check_refused(root, "trace_two_roots", "the trace transforms prime " + std::to_string(kQ1) + " at roots",
                  [](const Program& p) {
                      transform_q1(p, kRoot1);
                      transform_q1(p, std::nullopt);
                      label_all(p);
                  });
}

bool throws_invalid_argument(const std::function<void()>& f) {
    try {
        f();
    } catch (const std::invalid_argument&) {
        return true;
    }
    return false;
}

void check_arguments() {
    const MRP x(kQ, kRingDim);
    check(throws_invalid_argument([&] { fhetch::tag_label("input:x", 0, x, kRootsQP); }),
          "tag_label rejects roots that are not one per prime");
    check(throws_invalid_argument([&] { fhetch::tag_label("input:x", 0, MRP(), {}); }),
          "tag_label rejects an MRP with no primes");
    fhetch::reset_for_epoch();
}

void check_start_clears(const std::filesystem::path& root) {
    auto& compiler = niobium::compiler();
    compiler.reset();
    compiler.set_program_info("before_start", "1.0", "labels given before start()");
    compiler.set_program_directory(root / "before_start");
    fhetch::tag_label("input:x", 0, MRP(kQ, kRingDim), kRootsQ);
    fhetch::sr_ntt(MRP(kQ, kRingDim)[kQ1], kQ1);
    compiler.start();
    record_ops();
    compiler.stop();
    const auto dir = compiler.get_program_directory();
    const auto prog = compiler.program_name();
    check(recording::labelled_polynomials().empty() && recording::transform_roots().empty() &&
              !std::filesystem::exists(dir / (prog + ".nbbr")),
          "start() clears labels and transform roots given before it");
}

// One cycle of a program recorded again and again without reset(), as a
// producer's epochs are: labels `label` gives, or none.
Recorded record_cycle(const std::function<void(const Program&)>& label, Program* kept = nullptr) {
    auto& compiler = niobium::compiler();
    std::ostringstream said;
    auto* const out = std::cout.rdbuf(said.rdbuf());
    compiler.start();
    const auto program = record_ops();
    label(program);
    compiler.stop();
    std::cout.rdbuf(out);
    if (kept != nullptr) *kept = program;
    return Recorded{compiler.get_program_directory(), compiler.program_name(), said.str()};
}

void check_cycles(const std::filesystem::path& root) {
    auto& compiler = niobium::compiler();
    compiler.reset();
    compiler.set_program_info("cycles", "1.0", "labels in successive cycles");
    compiler.set_program_directory(root / "cycles");
    const auto refused = record_cycle([](const Program& p) {
        label_all(p);
        fhetch::tag_label("input:x", 0, p.c1, kRootsQ);
    });
    check(!refused.has_record() && refused.said.find("named twice") != std::string::npos,
          "a cycle whose labels cannot go whole writes no record");

    Program program;
    const auto labelled = record_cycle([](const Program& p) { label_all(p); }, &program);
    check(labelled.has_record() && labelled.has_metadata() && labelled.said.find("WARNING") == std::string::npos,
          "the next cycle's labels are written whole: a failed cycle fails no other");
    if (!labelled.has_record()) std::cout << labelled.said;
    if (labelled.has_record()) {
        const auto rec = binding::BindingRecord::read(labelled.dir / (labelled.prog + ".nbbr"));
        check(rec.objects.size() == 3, "the next cycle's record holds its own 3 objects");
        check_object(rec, "input:x", binding::Kind::Input, {program.c0, program.c1});
    }

    const auto again = record_cycle([](const Program& p) { label_all(p); });
    check(again.has_record() && again.said.find("WARNING") == std::string::npos,
          "the same labels in a third cycle are no second naming of them");
    if (!again.has_record()) std::cout << again.said;

    const auto unlabelled = record_cycle([](const Program&) {});
    check(!unlabelled.has_record() && !unlabelled.has_metadata(),
          "a cycle that labels nothing writes neither file: no label outlives its cycle");
}

}  // namespace

int main() {
    const auto root = std::filesystem::current_path() / "binding_labels_test.tmp";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);

    std::string arg0 = "binding_labels_test";
    std::string arg1 = "--no-ring-dim-check";
    char* argv[] = {arg0.data(), arg1.data(), nullptr};
    int argc = 2;
    niobium::compiler().init(argc, argv);
    niobium::compiler().set_ring_dimension(kRingDim);

    check_written(root);
    check_opaque_names(root);
    check_refusals(root);
    check_trace_roots(root);
    check_arguments();
    check_start_clears(root);
    check_cycles(root);

    std::filesystem::remove_all(root);
    std::cout << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed != 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
