// Copyright 2024-present Niobium Microsystems, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//

/**
 * @file binding_files.h
 * @brief Internal, OpenFHE-free: the binding record and output metadata a
 *        recording captures (docs/BINDING_RECORD.md), and writing them.
 *
 * The Compiler owns one BindingCapture, next to its captured inputs, and
 * clears it with them. The auto-facade fills it from OpenFHE objects
 * (binding_capture.h). The IR builder's binding labels belong to one recording
 * cycle, as its registries do: stop() adds them to a copy of the capture for
 * the files it writes (with_binding_labels), never to the capture itself. The
 * constants captured from OpenFHE wait beside the record in the same way, and
 * join that copy last (with_captured_constants). Bootstrapping's constants
 * belong to the crypto context, which captures them once for every cycle;
 * an operation's belong to the cycle that captures them, so start() and
 * stop_epoch() clear them. The author's, the plaintexts tagged with
 * tag_input, stay as tagged inputs do: until reset().
 */
#pragma once

#include "niobium/binding_record.h"
#include "niobium/output_metadata.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace niobium::detail {

/// One residue of a captured constant: the prime it is under, and where it is.
struct ConstantTower {
    std::uint64_t modulus;
    std::uint64_t address;
};

/// A constant captured from OpenFHE: one big polynomial, by tower. Its primes
/// become record indices only in with_captured_constants.
struct CapturedConstant {
    std::string label;
    std::vector<ConstantTower> towers;
};

/// A crypto context's ring dimension and primes, Q's then P's, each with the
/// root of unity its NTT uses.
struct ContextPrimes {
    std::uint64_t ring_dim = 0;
    std::vector<std::uint64_t> moduli;
    std::vector<std::uint64_t> roots;
};

/// Where OpenFHE built a constant: bootstrapping's precomputation, or inside
/// an operation.
enum class ConstantSource : std::uint8_t { Bootstrap, Operation };

/// The constants captured from one source, numbered from 0 in capture order.
struct CapturedConstants {
    std::vector<CapturedConstant> objects;
    std::uint64_t next = 0;  ///< the number of the next constant
    /// A capture from this source failed: the record gets none of the
    /// constants, from either source.
    bool failed = false;
    /// The primes of the context the first constant came from: the record's
    /// when it has no others (its only objects are constants).
    ContextPrimes primes;
};

struct BindingCapture {
    binding::BindingRecord record;
    binding::OutputMetadata metadata;
    std::unordered_map<std::uint64_t, std::uint16_t> modulus_index;  ///< prime -> index into record.moduli
    std::string key_tag;                                             ///< the client's, from the first input
    /// A capture step failed: what was captured is incomplete, so the
    /// recording gets no binding files at all rather than wrong ones.
    bool failed = false;
    /// The constants captured from OpenFHE, kept out of `record` until
    /// with_captured_constants: a constant that cannot be recorded costs the
    /// record its constants, never its inputs, keys or outputs.
    CapturedConstants boot_constants;  ///< const:boot:<n>, until reset()
    CapturedConstants op_constants;    ///< const:op:<n>, this cycle's
    /// The plaintexts the author tagged, const:<name>, one per label, until
    /// reset(). Each joins the record on its own (with_captured_constants):
    /// one that cannot be recorded costs the record nothing else.
    std::vector<CapturedConstant> author_constants;
    ContextPrimes author_primes;  ///< as CapturedConstants::primes
};

/// The Compiler's capture (defined in compiler.cpp).
BindingCapture& binding_capture();

/// Runs `step` on the Compiler's capture unless it has failed already. Capture
/// is a by-product of recording and never fails one: an exception from `step`
/// warns, naming `what`, and marks the capture failed.
void capture_step(const char* what, const std::function<void(BindingCapture&)>& step);

/// Runs `step` on the Compiler's constants from `source` unless the capture,
/// or those constants, have failed already. An exception from `step` warns
/// and fails that source's constants, so the record gets none of the
/// constants; the rest of the capture is unaffected.
void capture_constant_step(ConstantSource source, const std::function<void(CapturedConstants&)>& step);

/// Keeps the author's constant `const:<name>` at `towers`, in place of an
/// earlier one of that label, unless the capture has failed. `primes` gives
/// the primes of its context, asked for once. A name that makes no valid
/// label warns, naming it, and keeps nothing; no other object is affected.
void add_author_constant(const std::string& name, std::vector<ConstantTower> towers,
                         const std::function<ContextPrimes()>& primes);

/// Adds the primes of `moduli` the capture does not hold yet, each with its
/// root of unity `roots[i]`, after those it holds. Throws when `ring_dim`
/// differs from the capture's, when a prime it holds comes with another root,
/// or past 65535 primes.
void add_moduli(BindingCapture& capture, std::uint64_t ring_dim, const std::vector<std::uint64_t>& moduli,
                const std::vector<std::uint64_t>& roots);

/// `capture` with the objects and output metadata the IR builder's binding
/// labels name (fhetch_api.h, tag_label and tag_output_metadata), as one
/// capture step: any label it cannot record whole fails the returned capture,
/// with a warning.
BindingCapture with_binding_labels(BindingCapture capture);

/// `capture` with its captured constants added to the record when the record
/// stays valid with them, and with their context's primes when it has none.
/// When it does not, with a warning, `capture` as it is: its inputs, keys and
/// outputs are written without the constants, and its primes are unchanged.
/// A constant with the same towers as one before it, bootstrapping's first,
/// keeps its number and has no object.
///
/// The author's constants come after those, each on its own: the record is
/// what it is without them, plus every one it can hold. One with the towers
/// of a constant before it has no object; one whose label or one of whose
/// addresses an object already holds, or under a prime the program lacks, is
/// left out with a warning naming it.
BindingCapture with_captured_constants(BindingCapture capture);

/// The files write_binding_files wrote, relative to its directory; empty for
/// one it did not write.
struct BindingFiles {
    std::string binding_record;   ///< <prog>.nbbr
    std::string output_metadata;  ///< <prog>.nbom
};

/// Writes `capture` into `dir` as <prog>.nbbr and <prog>.nbom, each when it
/// has content, and removes stale ones otherwise. A failed capture, or a
/// failure to write either file, writes neither: it warns and removes both.
BindingFiles write_binding_files(const BindingCapture& capture, const std::filesystem::path& dir,
                                 const std::string& prog);

}  // namespace niobium::detail
