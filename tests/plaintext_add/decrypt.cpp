// Copyright 2024-present Niobium Microsystems, Inc.
// Licensed under the Apache License, Version 2.0.
//
// Plaintext-add example — decrypt and verify
//
// Loads the CKKS crypto context, secret key, and result ciphertext produced
// by the server. Decrypts and verifies that each of the 10 meaningful slots
// equals 2 * (i+1), i.e. [2, 4, 6, 8, 10, 12, 14, 16, 18, 20], plus the
// server's adders for --mode: 2 for stacked, 5 for stacked-untagged.
//
// Usage: ./plaintext_add_decrypt [key_dir [ct_file]] [--mode MODE]

#include "openfhe.h"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "ciphertext-ser.h"
#include "cryptocontext-ser.h"
#include "key/key-ser.h"
#include "scheme/ckksrns/ckksrns-ser.h"

using namespace lbcrypto;

int main(int argc, char* argv[]) {
    std::string keyDir = "plaintext_add_keys";
    std::string ct_file = "ct_result.bin";
    std::string mode;
    std::vector<std::string> positional;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--mode" && i + 1 < argc)
            mode = argv[++i];
        else
            positional.push_back(arg);
    }
    if (!positional.empty()) keyDir = positional[0];
    if (positional.size() > 1) ct_file = positional[1];
    double offset = 0.0;
    if (mode == "stacked") {
        offset = 2.0;
    } else if (mode == "stacked-untagged") {
        offset = 5.0;
    } else if (!mode.empty()) {
        std::cerr << "[ERROR] unknown --mode " << mode << std::endl;
        return 1;
    }

    std::cout << "=== CKKS Plaintext-Add — Decrypt & Verify (ct=" << ct_file << ") ===" << std::endl;
    std::cout << "Loading from: " << keyDir << std::endl;

    // ---- Load crypto context ----
    CryptoContext<DCRTPoly> cc;
    if (!Serial::DeserializeFromFile(keyDir + "/cc.bin", cc, SerType::BINARY))
        throw std::runtime_error("Failed to load crypto context");

    // ---- Load secret key ----
    PrivateKey<DCRTPoly> secretKey;
    if (!Serial::DeserializeFromFile(keyDir + "/sk.bin", secretKey, SerType::BINARY))
        throw std::runtime_error("Failed to load secret key");

    // ---- Load result ciphertext ----
    Ciphertext<DCRTPoly> ct_result;
    if (!Serial::DeserializeFromFile(keyDir + "/" + ct_file, ct_result, SerType::BINARY))
        throw std::runtime_error("Failed to load result ciphertext: " + ct_file);

    // ---- Decrypt ----
    constexpr size_t encodedLength = 10;
    Plaintext result;
    cc->Decrypt(secretKey, ct_result, &result);
    result->SetLength(encodedLength);

    std::cout << "Output after plaintext-add:\n\t" << result << std::endl;

    // ---- Verify each of the 10 meaningful slots ----
    std::vector<double> expected = {2.0, 4.0, 6.0, 8.0, 10.0,
                                    12.0, 14.0, 16.0, 18.0, 20.0};
    for (auto& e : expected) e += offset;
    auto decoded = result->GetRealPackedValue();

    double logPrecision = result->GetLogPrecision() - 2;
    const double tolerance = std::max(0.01, std::pow(2.0, -logPrecision));
    std::cout << "Tolerance: " << tolerance
              << " (log precision: " << logPrecision << ")" << std::endl;

    bool success = true;
    for (size_t i = 0; i < expected.size(); i++) {
        double diff = std::abs(decoded[i] - expected[i]);
        if (std::abs(expected[i]) > 1.0)
            diff /= std::abs(expected[i]);
        if (diff > tolerance) {
            std::cerr << "[ERROR] Mismatch at index " << i
                      << ": expected " << expected[i]
                      << ", got " << decoded[i]
                      << " (diff = " << diff << ")" << std::endl;
            success = false;
        }
    }

    if (success) {
        std::cout << "[PASS] All values match expected within tolerance" << std::endl;
        return 0;
    }
    std::cerr << "[FAIL] Output does not match expected values" << std::endl;
    return 1;
}
