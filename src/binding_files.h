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
 * the files it writes (with_binding_labels), never to the capture itself.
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

struct BindingCapture {
    binding::BindingRecord record;
    binding::OutputMetadata metadata;
    std::unordered_map<std::uint64_t, std::uint16_t> modulus_index;  ///< prime -> index into record.moduli
    std::string key_tag;                                             ///< the client's, from the first input
    /// A capture step failed: what was captured is incomplete, so the
    /// recording gets no binding files at all rather than wrong ones.
    bool failed = false;
};

/// The Compiler's capture (defined in compiler.cpp).
BindingCapture& binding_capture();

/// Runs `step` on the Compiler's capture unless it has failed already. Capture
/// is a by-product of recording and never fails one: an exception from `step`
/// warns, naming `what`, and marks the capture failed.
void capture_step(const char* what, const std::function<void(BindingCapture&)>& step);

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
