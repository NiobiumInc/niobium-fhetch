// Copyright 2024-present Niobium Microsystems, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//

/**
 * @file binding_files.cpp
 * @brief The OpenFHE-free half of the binding capture (binding_files.h):
 *        capture steps, the program's moduli, the IR builder's binding labels
 *        (checked against the roots the trace transforms at), and writing the
 *        binding record and output metadata.
 */
#include "binding_files.h"

#include "niobium/binding_record.h"
#include "niobium/checks.h"
#include "niobium/fhetch_recording.h"
#include "niobium/output_metadata.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace niobium::detail {

namespace {

using binding::Kind;
namespace rec = niobium::fhetch::recording;

void warn(const std::string& what) {
    std::cout << "[NIOBIUM] WARNING: binding record: " << what << std::endl;
}

// What a failed capture costs the program, said with every warning of one.
constexpr const char* kNoUploads =
    "; the program gets no binding record or output metadata, so it will not accept uploads";

// What a failed constant costs the program, said with every warning of one.
constexpr const char* kNoConstants =
    "; the binding record leaves out the recording's constants, and keeps its inputs, keys and outputs";

// What an author's constant that cannot be recorded costs the program.
constexpr const char* kNoAuthorConstant = "; the binding record leaves out that constant, and keeps the rest";

// One labelled object: its big polynomials' tag_label calls, by big polynomial.
using BigPolys = std::map<std::size_t, const rec::LabelledPolynomial*>;

// The labelled objects, by label.
std::map<std::string, BigPolys> group_by_label(const std::vector<rec::LabelledPolynomial>& labelled) {
    std::map<std::string, BigPolys> objects;
    for (const auto& entry : labelled) {
        if (!objects[entry.label].emplace(entry.big_poly, &entry).second)
            throw std::runtime_error(entry.label + "'s big polynomial " + std::to_string(entry.big_poly) +
                                     " is named twice");
    }
    return objects;
}

// The kind `label`'s prefix gives, once the label is well formed.
Kind labelled_kind(const std::string& label) {
    const auto kind = binding::kind_of_label(label);
    if (!kind) throw std::runtime_error(label + " has no kind prefix (input:, output:, key: or const:)");
    const auto problem = binding::label_problem(label, *kind);
    if (!problem.empty()) throw std::runtime_error(problem);
    return *kind;
}

// Big polynomials 0 .. n - 1, each named, in the count the object layout
// (docs/BINDING_RECORD.md) allows its kind.
std::size_t checked_poly_count(const std::string& label, Kind kind, const BigPolys& polys) {
    const auto count = polys.rbegin()->first + 1;
    if (polys.size() != count) {
        std::size_t missing = 0;
        while (polys.count(missing) != 0) ++missing;
        throw std::runtime_error(label + "'s big polynomial " + std::to_string(missing) + " is not named");
    }
    if (count > UINT16_MAX) throw std::runtime_error(label + " has more than 65535 big polynomials");
    if (kind == Kind::Key && count % 2 != 0)
        throw std::runtime_error(label + " has " + std::to_string(count) +
                                 " big polynomials; a key has a (b, a) pair per digit");
    if (kind == Kind::Constant && count != 1)
        throw std::runtime_error(label + " has " + std::to_string(count) + " big polynomials; a constant has 1");
    return count;
}

std::uint64_t mul_mod(std::uint64_t a, std::uint64_t b, std::uint64_t q) {
    return static_cast<std::uint64_t>((static_cast<unsigned __int128>(a) * b) % q);
}

std::uint64_t pow_mod(std::uint64_t base, std::uint64_t exp, std::uint64_t q) {
    std::uint64_t result = 1 % q;
    for (base %= q; exp != 0; exp >>= 1U) {
        if ((exp & 1U) != 0) result = mul_mod(result, base, q);
        base = mul_mod(base, base, q);
    }
    return result;
}

// The minimal primitive 2N-th root of unity mod q: the root a transform that names none runs at
// (fhetch_ir.h). g^((q-1)/2N) is a primitive root for any quadratic non-residue g, and the
// primitive roots are its odd powers. A prime's least non-residue is small (a few hundred for 64
// bits), so a search that finds none below kNonResidueBound is a modulus with no such root.
std::uint64_t minimal_root(std::uint64_t q, std::uint64_t n) {
    constexpr std::uint64_t kNonResidueBound = 1U << 16U;
    const auto none = [&] {
        return std::runtime_error("modulus " + std::to_string(q) + " has no primitive " + std::to_string(2 * n) +
                                  "-th root of unity");
    };
    if (q <= 2 || n == 0 || (q - 1) % (2 * n) != 0) throw none();
    std::uint64_t root = 0;
    for (std::uint64_t g = 2; root == 0 && g < std::min(q, kNonResidueBound); ++g) {
        const auto candidate = pow_mod(g, (q - 1) / (2 * n), q);
        if (niobium::is_primitive_2n_root(candidate, n, q)) root = candidate;
    }
    if (root == 0) throw none();
    const auto step = mul_mod(root, root, q);
    std::uint64_t least = root;
    for (std::uint64_t k = 1, power = root; k < n; ++k) {
        power = mul_mod(power, step, q);
        least = std::min(least, power);
    }
    return least;
}

// The root the trace transforms each prime at, where it transforms the prime: the root its
// transforms name, or the minimal one for those that name none. A labelled prime's root must be
// that one: the uploader evaluates the prime's data at the record's root, and the trace's
// transforms read and write that data at theirs.
class TraceRoots {
public:
    explicit TraceRoots(const rec::TransformRoots& transforms) : transforms_(transforms) {}

    // The roots `entry` labels its primes at: the one it gives, or the minimal one where it gives none.
    std::vector<std::uint64_t> labelled(const rec::LabelledPolynomial& entry) {
        const auto& base = entry.value.base();
        const auto n = entry.value[base.front()].ring_dimension();
        std::vector<std::uint64_t> roots;
        roots.reserve(base.size());
        for (std::size_t i = 0; i < base.size(); ++i)
            roots.push_back(entry.roots[i] ? *entry.roots[i] : minimal(base[i], n));
        return roots;
    }

    std::optional<std::uint64_t> of(std::uint64_t q, std::uint64_t n) {
        if (const auto known = resolved_.find(q); known != resolved_.end()) return known->second;
        const auto it = transforms_.find(q);
        std::optional<std::uint64_t> root;
        if (it != transforms_.end()) root = agreed_root(q, n, it->second);
        resolved_.emplace(q, root);
        return root;
    }

private:
    // A pass over N powers: computed once per prime.
    std::uint64_t minimal(std::uint64_t q, std::uint64_t n) {
        if (const auto known = minimal_.find(q); known != minimal_.end()) return known->second;
        return minimal_.emplace(q, minimal_root(q, n)).first->second;
    }

    std::uint64_t agreed_root(std::uint64_t q, std::uint64_t n,
                              const std::vector<std::optional<std::uint64_t>>& named) {
        std::optional<std::uint64_t> agreed;
        for (const auto& omega : named) {
            const auto root = omega ? *omega : minimal(q, n);
            if (agreed && *agreed != root)
                throw std::runtime_error("the trace transforms prime " + std::to_string(q) + " at roots " +
                                         std::to_string(*agreed) + " and " + std::to_string(root));
            agreed = root;
        }
        return agreed.value_or(0);
    }

    const rec::TransformRoots& transforms_;
    std::map<std::uint64_t, std::optional<std::uint64_t>> resolved_;
    std::map<std::uint64_t, std::uint64_t> minimal_;
};

void check_trace_roots(TraceRoots& trace_roots, const rec::LabelledPolynomial& entry,
                       const std::vector<std::uint64_t>& roots) {
    const auto& base = entry.value.base();
    const auto n = entry.value[base.front()].ring_dimension();
    for (std::size_t i = 0; i < base.size(); ++i) {
        const auto traced = trace_roots.of(base[i], n);
        if (traced && *traced != roots[i])
            throw std::runtime_error(entry.label + " gives prime " + std::to_string(base[i]) + " root " +
                                     std::to_string(roots[i]) + ", but the trace transforms it at " +
                                     std::to_string(*traced));
    }
}

// The limbs of one big polynomial, after adding its primes to the program's.
void append_limbs(BindingCapture& capture, TraceRoots& trace_roots, std::size_t big_poly,
                  const rec::LabelledPolynomial& entry, std::vector<binding::Limb>& limbs) {
    const auto& base = entry.value.base();
    const auto roots = trace_roots.labelled(entry);
    add_moduli(capture, entry.value[base.front()].ring_dimension(), base, roots);
    check_trace_roots(trace_roots, entry, roots);
    for (const auto q : base) {
        const auto address = rec::polynomial_address(entry.value[q]);
        limbs.push_back(binding::Limb{static_cast<std::uint16_t>(big_poly), capture.modulus_index.at(q), address});
    }
}

void add_labelled_object(BindingCapture& capture, TraceRoots& trace_roots, const std::string& label,
                         const BigPolys& polys) {
    const auto kind = labelled_kind(label);
    const auto count = checked_poly_count(label, kind, polys);
    if (capture.record.find(label) != nullptr)
        throw std::runtime_error(label + " is named both by tag_label and by the OpenFHE capture");
    std::vector<binding::Limb> limbs;
    for (const auto& [big_poly, entry] : polys) append_limbs(capture, trace_roots, big_poly, *entry, limbs);
    capture.record.add_object(label, kind, static_cast<std::uint16_t>(count), limbs);
}

// Every labelled output has one entry, and every entry a labelled output.
void add_labelled_metadata(BindingCapture& capture, const std::map<std::string, BigPolys>& objects,
                           const std::vector<rec::LabelledOutputMetadata>& entries) {
    std::map<std::string, bool> described;
    for (const auto& [label, polys] : objects) {
        if (binding::kind_of_label(label) == Kind::Output) described.emplace(label, false);
    }
    for (const auto& entry : entries) {
        const auto it = described.find(entry.label);
        if (it == described.end())
            throw std::runtime_error("output metadata for " + entry.label + ", which no tag_label names an output");
        if (it->second) throw std::runtime_error(entry.label + "'s output metadata is given twice");
        it->second = true;
        capture.metadata.set(binding::OutputMetadataEntry{entry.label, entry.scaling_factor, entry.scale_degree,
                                                          entry.slots});
    }
    for (const auto& [label, has_metadata] : described) {
        if (!has_metadata) throw std::runtime_error(label + " has no output metadata (tag_output_metadata)");
    }
}

// Adds `constant` to the record, its primes as the record's indices.
void add_constant(BindingCapture& capture, const CapturedConstant& constant) {
    std::vector<binding::Limb> limbs;
    limbs.reserve(constant.towers.size());
    for (const auto& tower : constant.towers) {
        const auto it = capture.modulus_index.find(tower.modulus);
        if (it == capture.modulus_index.end())
            throw std::runtime_error(constant.label + " has modulus " + std::to_string(tower.modulus) +
                                     ", which is not among the program's moduli");
        limbs.push_back(binding::Limb{0, it->second, tower.address});
    }
    capture.record.add_object(constant.label, Kind::Constant, 1, limbs);
}

// The constant's towers as (modulus, address) pairs, one after another.
std::vector<std::uint64_t> tower_key(const CapturedConstant& constant) {
    std::vector<std::uint64_t> key;
    key.reserve(2 * constant.towers.size());
    for (const auto& tower : constant.towers) key.insert(key.end(), {tower.modulus, tower.address});
    return key;
}

// The record's addresses, each the label of the object that holds it.
std::map<std::uint64_t, std::string> held_addresses(const binding::BindingRecord& record) {
    std::map<std::uint64_t, std::string> held;
    for (const auto& object : record.objects)
        for (const auto& run : object.runs)
            for (std::uint16_t i = 0; i < run.limb_count; ++i) held.emplace(run.first_address + i, object.label);
    return held;
}

// A constant's limbs, each its prime and its address, in order: the same for
// the same polynomial however its towers were walked.
using ConstantLimbs = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

ConstantLimbs limbs_of(const CapturedConstant& constant) {
    ConstantLimbs limbs;
    limbs.reserve(constant.towers.size());
    for (const auto& tower : constant.towers) limbs.emplace_back(tower.modulus, tower.address);
    std::sort(limbs.begin(), limbs.end());
    return limbs;
}

ConstantLimbs limbs_of(const binding::BindingRecord& record, const binding::Object& object) {
    ConstantLimbs limbs;
    for (const auto& run : object.runs)
        for (std::uint16_t i = 0; i < run.limb_count; ++i)
            limbs.emplace_back(record.moduli.at(run.first_modulus + i), run.first_address + i);
    std::sort(limbs.begin(), limbs.end());
    return limbs;
}

// `capture` with the numbered constants, bootstrapping's then the operations',
// all or none.
BindingCapture with_numbered_constants(const BindingCapture& capture) {
    const auto& boot = capture.boot_constants;
    const auto& op = capture.op_constants;
    if (boot.failed || op.failed || (boot.objects.empty() && op.objects.empty())) return capture;
    auto merged = capture;
    try {
        for (const auto* constants : {&boot, &op}) {
            const auto& primes = constants->primes;
            if (merged.record.ring_dim == 0 && primes.ring_dim != 0)
                add_moduli(merged, primes.ring_dim, primes.moduli, primes.roots);
        }
        // A polynomial captured again, as a second operation capture or a
        // bootstrapping plaintext captured inside an operation, holds the
        // limbs of its first capture: it keeps its number and has no object.
        std::set<std::vector<std::uint64_t>> recorded;
        for (const auto* constants : {&boot, &op})
            for (const auto& constant : constants->objects)
                if (recorded.insert(tower_key(constant)).second) add_constant(merged, constant);
        merged.record.validate();
    } catch (const std::exception& e) {
        warn(std::string("constants: ") + e.what() + kNoConstants);
        return capture;
    }
    return merged;
}

// `capture` with each of the author's constants its record can hold, after
// the constants the record has.
BindingCapture with_author_constants(const BindingCapture& capture) {
    if (capture.author_constants.empty()) return capture;
    auto merged = capture;
    try {
        const auto& primes = capture.author_primes;
        if (merged.record.ring_dim == 0 && primes.ring_dim != 0)
            add_moduli(merged, primes.ring_dim, primes.moduli, primes.roots);
        auto held = held_addresses(merged.record);
        // What the record's constants hold, read from the record itself.
        std::set<ConstantLimbs> recorded;
        for (const auto& object : merged.record.objects)
            if (object.kind == Kind::Constant) recorded.insert(limbs_of(merged.record, object));
        for (const auto& constant : capture.author_constants) {
            // The limbs of a constant before it: that one's object is its own.
            if (recorded.count(limbs_of(constant)) != 0) continue;
            try {
                if (merged.record.find(constant.label) != nullptr)
                    throw std::runtime_error("another object is already " + constant.label);
                for (const auto& tower : constant.towers)
                    if (const auto it = held.find(tower.address); it != held.end())
                        throw std::runtime_error("its address " + std::to_string(tower.address) + " is one of " +
                                                 it->second + "'s");
                add_constant(merged, constant);
            } catch (const std::exception& e) {
                warn(constant.label + ": " + e.what() + kNoAuthorConstant);
                continue;
            }
            recorded.insert(limbs_of(constant));
            for (const auto& tower : constant.towers) held.emplace(tower.address, constant.label);
        }
        merged.record.validate();
    } catch (const std::exception& e) {
        warn(std::string("tagged plaintexts: ") + e.what() +
             "; the binding record leaves them out, and keeps the rest");
        return capture;
    }
    return merged;
}

}  // namespace

void capture_step(const char* what, const std::function<void(BindingCapture&)>& step) {
    auto& capture = binding_capture();
    if (capture.failed) return;
    try {
        step(capture);
    } catch (const std::exception& e) {
        warn(std::string(what) + ": " + e.what() + kNoUploads);
        capture.failed = true;
    }
}

void capture_constant_step(ConstantSource source, const std::function<void(CapturedConstants&)>& step) {
    auto& capture = binding_capture();
    auto& constants = source == ConstantSource::Bootstrap ? capture.boot_constants : capture.op_constants;
    if (capture.failed || constants.failed) return;
    try {
        step(constants);
    } catch (const std::exception& e) {
        warn(std::string("constants: ") + e.what() + kNoConstants);
        constants.objects.clear();
        constants.failed = true;
    }
}

void add_author_constant(const std::string& name, std::vector<ConstantTower> towers,
                         const std::function<ContextPrimes()>& primes) {
    auto& capture = binding_capture();
    if (capture.failed || towers.empty()) return;
    try {
        CapturedConstant constant{binding::make_label(Kind::Constant, name), std::move(towers)};
        if (capture.author_primes.ring_dim == 0) capture.author_primes = primes();
        auto& kept = capture.author_constants;
        const auto same_label = [&](const CapturedConstant& old) { return old.label == constant.label; };
        kept.erase(std::remove_if(kept.begin(), kept.end(), same_label), kept.end());
        kept.push_back(std::move(constant));
    } catch (const std::exception& e) {
        warn("a plaintext tagged '" + name + "': " + e.what() + kNoAuthorConstant);
    }
}

void add_moduli(BindingCapture& capture, std::uint64_t ring_dim, const std::vector<std::uint64_t>& moduli,
                const std::vector<std::uint64_t>& roots) {
    if (ring_dim == 0 || ring_dim > UINT32_MAX)
        throw std::runtime_error("ring dimension " + std::to_string(ring_dim) + " does not fit the record");
    auto& record = capture.record;
    if (record.ring_dim == 0) record.ring_dim = static_cast<std::uint32_t>(ring_dim);
    if (record.ring_dim != ring_dim)
        throw std::runtime_error("ring dimension " + std::to_string(ring_dim) + " beside the program's " +
                                 std::to_string(record.ring_dim));
    if (roots.size() != moduli.size())
        throw std::runtime_error(std::to_string(roots.size()) + " roots for " + std::to_string(moduli.size()) +
                                 " primes");
    for (std::size_t i = 0; i < moduli.size(); ++i) {
        const auto it = capture.modulus_index.find(moduli[i]);
        if (it != capture.modulus_index.end() && record.roots[it->second] != roots[i])
            throw std::runtime_error("prime " + std::to_string(moduli[i]) + " comes at roots " +
                                     std::to_string(record.roots[it->second]) + " and " + std::to_string(roots[i]));
        if (it != capture.modulus_index.end()) continue;
        if (record.moduli.size() >= UINT16_MAX) throw std::runtime_error("more than 65535 moduli");
        capture.modulus_index.emplace(moduli[i], static_cast<std::uint16_t>(record.moduli.size()));
        record.moduli.push_back(moduli[i]);
        record.roots.push_back(roots[i]);
    }
}

BindingCapture with_binding_labels(BindingCapture capture) {
    const auto& labelled = rec::labelled_polynomials();
    const auto& metadata = rec::labelled_output_metadata();
    if (capture.failed || (labelled.empty() && metadata.empty())) return capture;
    try {
        const auto objects = group_by_label(labelled);
        TraceRoots trace_roots(rec::transform_roots());
        for (const auto& [label, polys] : objects) add_labelled_object(capture, trace_roots, label, polys);
        add_labelled_metadata(capture, objects, metadata);
    } catch (const std::exception& e) {
        warn(std::string("labels: ") + e.what() + kNoUploads);
        capture.failed = true;
    }
    return capture;
}

BindingCapture with_captured_constants(BindingCapture capture) {
    if (capture.failed) return capture;
    try {
        capture.record.validate();
    } catch (const std::exception&) {
        return capture;  // invalid without the constants: write_binding_files says why
    }
    return with_author_constants(with_numbered_constants(capture));
}

BindingFiles write_binding_files(const BindingCapture& capture, const std::filesystem::path& dir,
                                 const std::string& prog) {
    const auto record_path = dir / (prog + ".nbbr");
    const auto metadata_path = dir / (prog + ".nbom");
    const auto remove_both = [&] {
        std::error_code ec;
        std::filesystem::remove(record_path, ec);  // best effort
        std::filesystem::remove(metadata_path, ec);
    };
    remove_both();
    if (capture.failed) return {};
    BindingFiles out;
    try {
        if (!capture.record.objects.empty()) {
            capture.record.write(record_path);
            out.binding_record = record_path.filename().string();
        }
        if (!capture.metadata.entries.empty()) {
            capture.metadata.write(metadata_path);
            out.output_metadata = metadata_path.filename().string();
        }
    } catch (const std::exception& e) {
        warn(std::string("write: ") + e.what() + kNoUploads);
        remove_both();
        return {};
    }
    return out;
}

}  // namespace niobium::detail
