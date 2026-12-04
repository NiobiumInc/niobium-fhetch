// Copyright 2024-present Niobium Microsystems, Inc.
// Licensed under the Apache License, Version 2.0.
//
// Disk-driven local FHETCH replay: run a replay purely from a project directory
// (no Compiler singleton state) so many replays can run as isolated subprocesses
// without racing OpenFHE's process-global transform caches.

#pragma once

#include "niobium/fhetch_parser.h"  // DriveInputs

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace niobium {

// Drive the simulator over the on-disk project at `dir` and write
// fhetch_replay_outputs.json + serialized_probes/<name>.ct into it. Returns
// true on a zero-error run that wrote the outputs file and, when any output
// has a ciphertext template, wrote at least one probe in this call. A project
// with no templates (nothing to reconstruct) returns true with no probes. A
// run whose outputs file cannot be read back returns false.
bool run_local_replay_from_project(const std::filesystem::path& dir);

// What one reconstruct_probes_in call did: the outputs with a ciphertext
// template, and the probes it wrote.
struct ProbeReconstruction {
    size_t templates = 0;
    size_t written = 0;
};

// Fill ciphertext_templates/<name>.template from fhetch_replay_outputs.json in
// `dir` and serialize to serialized_probes/<name>.ct (defined in auto_facade.cpp).
// Returns the counts, or std::nullopt when it did not read the outputs file:
// the call was re-entered, or the file is missing, cannot be opened, is not
// JSON or has no "outputs".
[[nodiscard]] std::optional<ProbeReconstruction> reconstruct_probes_in(
    const std::filesystem::path& dir);

namespace fhetch {

// Receives one polynomial tower as it is decoded from a .bin file. The
// vector is the callee's to keep (loaders donate the buffer).
using PolySink =
    std::function<void(uint64_t addr, std::vector<uint64_t>&& values, uint64_t modulus)>;

// Load the inputs (<prog>.inputs.json + .bin/.ids) and keys
// (<prog>.{mk,rk,bp}.bin/.ids) recorded under `dir`, keyed by the FHETCH
// address recorded in each .ids file. The sink forms stream each tower as
// it is decoded (one DCRTPoly resident at a time); the DriveInputs forms
// are wrappers that collect everything into `inputs.data`.
bool load_source_inputs(const std::filesystem::path& dir, const std::string& prog,
                        const PolySink& sink);
bool load_source_keys(const std::filesystem::path& dir, const std::string& prog,
                      const PolySink& sink);

// One entry of <prog>.inputs.json, its .bin/.ids paths resolved against `dir`.
// A name tagged more than once records each later tag as its own input,
// `<name>_<n>`, whose entry names the input it repeats (`instance_of`).
struct SourceInput {
    std::string name;
    std::filesystem::path bin;
    std::filesystem::path ids;
    std::string instance_of;
};

// The entries of <prog>.inputs.json under `dir`, in recorded order. An absent
// index is an empty list; an unreadable one returns std::nullopt.
[[nodiscard]] std::optional<std::vector<SourceInput>> list_source_inputs(
    const std::filesystem::path& dir, const std::string& prog);
bool load_source_inputs(const std::filesystem::path& dir, const std::string& prog,
                        DriveInputs& inputs);
bool load_source_keys(const std::filesystem::path& dir, const std::string& prog,
                      DriveInputs& inputs);

}  // namespace fhetch
}  // namespace niobium
