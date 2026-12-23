// Copyright 2024-present Niobium Microsystems, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//

/**
 * @file binding_capture.cpp
 * @brief The recorder's binding record and output metadata capture from
 *        OpenFHE objects (binding_capture.h, docs/BINDING_RECORD.md).
 */
#include "binding_capture.h"

#include "binding_files.h"
#include "niobium/binding_record.h"
#include "niobium/output_metadata.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace niobium::detail {

namespace {

using binding::Kind;
using lbcrypto::DCRTPoly;

// The ring dimension, then Q's primes followed by P's, each with the root of
// unity its NTT uses.
ContextPrimes context_primes(const lbcrypto::CryptoContext<DCRTPoly>& cc) {
    const auto rns = std::dynamic_pointer_cast<lbcrypto::CryptoParametersRNS>(cc->GetCryptoParameters());
    if (!rns) throw std::runtime_error("only RNS schemes are supported");
    ContextPrimes primes;
    primes.ring_dim = cc->GetRingDimension();
    const auto add_towers = [&](const std::shared_ptr<lbcrypto::ILDCRTParams<lbcrypto::BigInteger>>& params) {
        if (!params) return;
        for (const auto& tower : params->GetParams()) {
            primes.moduli.push_back(tower->GetModulus().ConvertToInt());
            primes.roots.push_back(tower->GetRootOfUnity().ConvertToInt());
        }
    };
    add_towers(cc->GetElementParams());
    add_towers(rns->GetParamsP());
    return primes;
}

// The record's primes, taken once from the program's crypto context: an
// object under another context's primes then fails add_object.
void set_params(BindingCapture& capture, const lbcrypto::CryptoContext<DCRTPoly>& cc) {
    if (capture.record.ring_dim != 0) return;
    const auto primes = context_primes(cc);
    add_moduli(capture, primes.ring_dim, primes.moduli, primes.roots);
}

// The limbs of `label` from the towers the walk gave addresses.
std::vector<binding::Limb> limbs_from_towers(const BindingCapture& capture, const std::string& label,
                                             const ObjectTowers& towers) {
    std::vector<binding::Limb> limbs;
    limbs.reserve(towers.towers.size());
    for (const auto& tower : towers.towers) {
        const auto it = capture.modulus_index.find(tower.modulus);
        if (it == capture.modulus_index.end())
            throw std::runtime_error(label + " has modulus " + std::to_string(tower.modulus) +
                                     ", which is not among the program's moduli");
        limbs.push_back(binding::Limb{static_cast<std::uint16_t>(tower.big_poly), it->second, tower.address});
    }
    return limbs;
}

// Records `label`, of `big_polys` big polynomials, from the towers the walk
// gave addresses; replaces an object of the same label.
void add_object(BindingCapture& capture, const std::string& label, Kind kind, std::size_t big_polys,
                const ObjectTowers& towers) {
    if (big_polys > UINT16_MAX) throw std::runtime_error(label + " has more than 65535 big polynomials");
    const auto limbs = limbs_from_towers(capture, label, towers);
    capture.record.remove_object(label);
    capture.record.add_object(label, kind, static_cast<std::uint16_t>(big_polys), limbs);
}

// The towers of a constant, each with its prime and address.
std::vector<ConstantTower> constant_towers(const ObjectTowers& towers) {
    std::vector<ConstantTower> out;
    out.reserve(towers.towers.size());
    for (const auto& tower : towers.towers) out.push_back(ConstantTower{tower.modulus, tower.address});
    return out;
}

}  // namespace

void capture_binding_input(const std::string& name, const lbcrypto::Ciphertext<DCRTPoly>& ct,
                           const ObjectTowers& towers) {
    capture_step("input", [&](BindingCapture& capture) {
        set_params(capture, ct->GetCryptoContext());
        // The client is whoever encrypted the inputs: its keys are the ones to bind.
        if (capture.key_tag.empty()) capture.key_tag = ct->GetKeyTag();
        add_object(capture, binding::make_label(Kind::Input, name), Kind::Input, ct->GetElements().size(), towers);
    });
}

void capture_binding_output(const std::string& name, const lbcrypto::Ciphertext<DCRTPoly>& ct,
                            const ObjectTowers& towers) {
    capture_step("output", [&](BindingCapture& capture) {
        set_params(capture, ct->GetCryptoContext());
        const auto label = binding::make_label(Kind::Output, name);
        add_object(capture, label, Kind::Output, ct->GetElements().size(), towers);
        capture.metadata.set(binding::OutputMetadataEntry{label, ct->GetScalingFactor(),
                                                          static_cast<std::uint32_t>(ct->GetNoiseScaleDeg()),
                                                          ct->GetSlots()});
    });
}

std::optional<std::string> binding_key_tag() {
    std::optional<std::string> tag;
    capture_step("keys", [&](BindingCapture& capture) {
        if (!capture.key_tag.empty()) {
            tag = capture.key_tag;
            return;
        }
        using CC = lbcrypto::CryptoContextImpl<DCRTPoly>;
        std::set<std::string> tags;
        for (const auto& entry : CC::GetAllEvalMultKeys()) tags.insert(entry.first);
        for (const auto& entry : CC::GetAllEvalAutomorphismKeys()) tags.insert(entry.first);
        if (tags.size() > 1)
            throw std::runtime_error(std::to_string(tags.size()) + " key tags and no tagged input to choose the client's");
        if (!tags.empty()) tag = *tags.begin();
    });
    return tag;
}

void capture_binding_constant(const lbcrypto::CryptoContext<DCRTPoly>& cc, ConstantSource source,
                              const ObjectTowers& towers) {
    // The record itself is left alone: a constant must not give it primes
    // that its inputs, keys or outputs then fail against.
    capture_constant_step(source, [&](CapturedConstants& constants) {
        if (cc && constants.primes.ring_dim == 0) constants.primes = context_primes(cc);
        const auto n = constants.next++;
        auto label = source == ConstantSource::Bootstrap ? binding::boot_constant_label(n)
                                                         : binding::op_constant_label(n);
        if (towers.towers.empty()) return;  // the trace reads none of it
        constants.objects.push_back(CapturedConstant{std::move(label), constant_towers(towers)});
    });
}

void capture_binding_author_constant(const lbcrypto::CryptoContext<DCRTPoly>& cc, const std::string& name,
                                     const ObjectTowers& towers) {
    add_author_constant(name, constant_towers(towers), [&] { return cc ? context_primes(cc) : ContextPrimes{}; });
}

void capture_binding_key(const lbcrypto::CryptoContext<DCRTPoly>& cc, const std::string& label,
                         const lbcrypto::EvalKey<DCRTPoly>& key, const ObjectTowers& towers) {
    capture_step("keys", [&](BindingCapture& capture) {
        set_params(capture, cc);
        const auto digits = key->GetBVector().size();
        if (key->GetAVector().size() != digits) throw std::runtime_error(label + " has unequal A and B digit counts");
        add_object(capture, label, Kind::Key, 2 * digits, towers);
    });
}

}  // namespace niobium::detail
