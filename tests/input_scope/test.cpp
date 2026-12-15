// Copyright 2024-present Niobium Microsystems, Inc.
// Licensed under the Apache License, Version 2.0.
//
// An input's scope (fhetch::tag_input with an InputScope) reaches the inputs
// index the recorder writes, and nothing else changes:
//   - tagged with no scope and tagged InputScope::PerRequest, the recordings'
//     inputs indexes are equal (but for the timestamp) and carry no "scope";
//   - tagged InputScope::Fixed, an input's entry gains "scope": "fixed", and
//     the index is otherwise equal;
//   - a name tagged again with the other scope, and a Fixed name containing
//     '.', are refused with std::runtime_error naming the input, and leave no
//     entry behind; reset_for_epoch() lets a name take another scope.

#include "niobium/compiler.h"
#include "niobium/fhetch_api.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>

namespace fhetch = niobium::fhetch;
using fhetch::InputScope;
using fhetch::ModuliBase;
using fhetch::MRP;
using fhetch::MRPArray;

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
const ModuliBase kQ{kQ1, kQ2};

enum class Mode { NoScope, PerRequest, Fixed };

// Whether f throws a runtime_error naming the input `name`.
bool refused(const std::string& name, const std::function<void()>& f) {
    try {
        f();
    } catch (const std::runtime_error& e) {
        return std::string(e.what()).find("'" + name + "'") != std::string::npos;
    }
    return false;
}

// Records x + w and x + wa[0], with x tagged with no scope and w (an MRP) and
// wa (an MRPArray) as `mode` says, and returns the inputs index without its
// timestamp. Checks the refusals on the way.
nlohmann::json record(const std::filesystem::path& root, const std::string& name, Mode mode) {
    auto& compiler = niobium::compiler();
    compiler.reset();
    compiler.set_program_info(name, "1.0", "input scope");
    compiler.set_program_directory(root / name);
    std::ostringstream said;
    auto* const out = std::cout.rdbuf(said.rdbuf());
    compiler.start();
    MRP x{kQ, kRingDim};
    MRP w{kQ, kRingDim};
    MRPArray wa(1);
    wa[0] = MRP{kQ, kRingDim};
    fhetch::tag_input("x", x);
    if (mode == Mode::NoScope) {
        fhetch::tag_input("w", w);
        fhetch::tag_input("wa", wa);
    } else {
        const InputScope scope = mode == Mode::Fixed ? InputScope::Fixed : InputScope::PerRequest;
        fhetch::tag_input("w", w, scope);
        fhetch::tag_input("wa", wa, scope);
    }
    const InputScope other = mode == Mode::Fixed ? InputScope::PerRequest : InputScope::Fixed;
    const bool other_refused = refused("w", [&] { fhetch::tag_input("w", w, other); });
    const bool dot_refused = refused("w.0", [&] { fhetch::tag_input("w.0", w, InputScope::Fixed); });
    fhetch::tag_output("s0", fhetch::mr_addp(x, w));
    fhetch::tag_output("s1", fhetch::mr_addp(x, wa[0]));
    compiler.stop();
    std::cout.rdbuf(out);
    check(other_refused, name + ": w tagged again with the other scope is refused, naming it");
    check(dot_refused, name + ": a Fixed name containing '.' is refused, naming it");

    nlohmann::json index;
    for (const auto& entry : std::filesystem::directory_iterator(compiler.get_program_directory())) {
        const std::string file = entry.path().filename().string();
        if (file.size() > 12 && file.compare(file.size() - 12, 12, ".inputs.json") == 0) {
            std::ifstream(entry.path()) >> index;
        }
    }
    check(index.contains("inputs"), name + ": the recording has an inputs index");
    if (!index.contains("inputs")) std::cout << said.str();
    index.erase("timestamp");
    return index;
}

std::map<std::string, std::string> scopes_of(const nlohmann::json& index) {
    std::map<std::string, std::string> scopes;
    for (const auto& entry : index.value("inputs", nlohmann::json::array()))
        if (entry.contains("scope")) scopes[entry.at("name").get<std::string>()] = entry.at("scope").get<std::string>();
    return scopes;
}

void check_reset_frees_the_name() {
    fhetch::reset_for_epoch();
    MRP w{kQ, kRingDim};
    fhetch::tag_input("w", w, InputScope::Fixed);
    const bool same_cycle = refused("w", [&] { fhetch::tag_input("w", w); });
    fhetch::reset_for_epoch();
    const bool next_cycle = !refused("w", [&] { fhetch::tag_input("w", w); });
    fhetch::reset_for_epoch();
    check(same_cycle && next_cycle, "one name takes one scope until reset_for_epoch(), and another after it");
}

}  // namespace

int main() {
    const auto root = std::filesystem::current_path() / "input_scope_test.tmp";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);

    std::string arg0 = "input_scope_test";
    std::string arg1 = "--no-ring-dim-check";
    char* argv[] = {arg0.data(), arg1.data(), nullptr};
    int argc = 2;
    niobium::compiler().init(argc, argv);
    niobium::compiler().set_ring_dimension(kRingDim);

    // One program name for all three, so the indexes may be compared whole.
    const auto no_scope = record(root / "no_scope", "scoped", Mode::NoScope);
    const auto per = record(root / "per", "scoped", Mode::PerRequest);
    const auto fixed = record(root / "fixed", "scoped", Mode::Fixed);

    check(no_scope.dump() == per.dump(), "no scope and InputScope::PerRequest record the same inputs index");
    check(scopes_of(no_scope).empty(), "an index with no fixed input carries no scope");
    std::map<std::string, std::string> names;
    for (const auto& entry : no_scope.value("inputs", nlohmann::json::array())) names[entry.at("name")] = "";
    check(names.size() == 3 && names.count("x") && names.count("w") && names.count("wa"),
          "the index lists x, w and wa only: a refused tag leaves no entry");
    const std::map<std::string, std::string> want{{"w", "fixed"}, {"wa", "fixed"}};
    check(scopes_of(fixed) == want, "InputScope::Fixed marks w and wa \"scope\": \"fixed\", and nothing else");
    auto unmarked = fixed;
    for (auto& entry : unmarked["inputs"]) entry.erase("scope");
    check(unmarked.dump() == per.dump(), "the Fixed index differs from the PerRequest one by the scopes only");

    check_reset_frees_the_name();

    std::filesystem::remove_all(root);
    std::cout << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed != 0 ? EXIT_FAILURE : EXIT_SUCCESS;
}
