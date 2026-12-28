/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 * @file leansphincs_bench.cpp
 * @brief Reproducible timing harness for leanSPHINCS (keygen / sign / verify and
 *        concurrency sweep 1, 2, 4, 8, 16). No external benchmark dependency.
 */

#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsFors.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsHash.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsHyperTree.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsParams.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsWots.h>
#include <tbb/global_control.h>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <vector>

using namespace bcos;
using namespace bcos::crypto;
using namespace bcos::crypto::leansphincs;

namespace
{
using Clock = std::chrono::steady_clock;

template <class Fn>
auto withMaxParallelism(size_t _maxParallelism, Fn&& _fn) -> decltype(_fn())
{
    tbb::global_control control(tbb::global_control::max_allowed_parallelism, _maxParallelism);
    return _fn();
}

template <class Fn>
double measureAvgUs(Fn&& _fn, int _iterations)
{
    // warm-up
    _fn();
    auto const start = Clock::now();
    for (int i = 0; i < _iterations; ++i)
    {
        _fn();
    }
    auto const end = Clock::now();
    return std::chrono::duration<double, std::micro>(end - start).count() / _iterations;
}

void printRow(std::string const& _name, double _us)
{
    std::cout << std::left << std::setw(18) << _name << std::right << std::fixed
              << std::setprecision(2) << std::setw(12) << _us << " us\n";
}

void printConcurrencyRow(std::string const& _name, size_t _threads, double _us)
{
    std::cout << std::left << std::setw(18) << _name << std::right << std::setw(8) << _threads
              << std::fixed << std::setprecision(2) << std::setw(12) << _us << " us\n";
}

/// Bench-only one-shot Keccak-256 node helper (production code uses LeanSphincsHasher directly).
Node keccak256Node(bytesConstRef _data)
{
    LeanSphincsHasher hasher(HashAlgorithm::Keccak256);
    hasher.update(_data);
    std::array<bcos::byte, 32> digest{};
    hasher.finalize(digest.data(), digest.size());
    return *reinterpret_cast<Node const*>(digest.data());
}

PublicKey serializePublicKey(Node const& _P, Node const& _root)
{
    PublicKey out{};
    std::memcpy(out.data(), _P.data(), NODE_LEN);
    std::memcpy(out.data() + NODE_LEN, _root.data(), NODE_LEN);
    return out;
}

PublicKey serializePublicKey(SignerState const& _state)
{
    return serializePublicKey(_state.P, _state.root);
}
}  // namespace

int main()
{
    Seed seed{};
    bytesConstRef const seedRef(seed.data(), seed.size());
    Message msg{};
    for (size_t i = 0; i < MSG_LEN; ++i)
    {
        msg[i] = static_cast<bcos::byte>(i);
    }

    auto const state1 = keygen(seedRef, PROFILE_STANDARD_B);
    auto const pk = serializePublicKey(state1);
    auto const sig = sign(state1, msg);
    if (!sig ||
        !verify(bytesConstRef(pk.data(), pk.size()), msg, bytesConstRef(sig->data(), sig->size())))
    {
        std::cerr << "leanSPHINCS self-check failed\n";
        return 1;
    }
    bytesConstRef const sigRef(sig->data(), sig->size());

    std::cout << "== Single-thread (max parallelism = 1) ==\n";
    double keygenUs = 0;
    double signUs = 0;
    double verifyUs = 0;
    withMaxParallelism(1, [&]() {
        keygenUs = measureAvgUs([&]() { return keygen(seedRef, PROFILE_STANDARD_B).root; }, 3);
        signUs = measureAvgUs([&]() { return sign(state1, msg); }, 20);
        verifyUs = measureAvgUs(
            [&]() { return verify(bytesConstRef(pk.data(), pk.size()), msg, sigRef); }, 200);
    });
    printRow("keygen", keygenUs);
    printRow("sign", signUs);
    printRow("verify", verifyUs);

    std::array<bcos::byte, 82> keccakInput{};
    keccakInput.fill(0x55);
    auto const keccakUs = measureAvgUs(
        [&]() { return keccak256Node(bytesConstRef(keccakInput.data(), keccakInput.size())); },
        20000);
    auto const keccakOpenSslUs = measureAvgUs(
        [&]() { return keccak256Hash(bytesConstRef(keccakInput.data(), keccakInput.size())); },
        20000);
    printRow("keccak256Node", keccakUs);
    printRow("openssl keccak", keccakOpenSslUs);

    Node P{};
    P.fill(0x11);
    bytes S(SEED_LEN, 0x22);
    Node M{};
    M.fill(0x33);
    std::array<uint32_t, FORS_K> indices{};
    for (size_t c = 0; c < FORS_K; ++c)
    {
        indices[c] = static_cast<uint32_t>((c * 37) % FORS_LEAVES_PER_TREE);
    }
    auto const wotsPk = wotsPublicKey(P, asRef(S), 0, 0, 3);
    WotsSignatureBytes wotsSig{};
    wotsSign(P, asRef(S), 0, 0, 3, M, wotsSig.data());
    ForsSignatureBytes forsSig{};
    auto const forsRoot = forsSign(P, asRef(S), 0, 3, indices, forsSig.data());
    (void)wotsPk;
    (void)wotsSig;
    (void)forsRoot;
    printRow("wotsPublicKey", withMaxParallelism(1, [&]() {
        return measureAvgUs([&]() { return wotsPublicKey(P, asRef(S), 0, 0, 3); }, 100);
    }));
    printRow("wotsSign", withMaxParallelism(1, [&]() {
        return measureAvgUs(
            [&]() { return wotsSign(P, asRef(S), 0, 0, 3, M, wotsSig.data()); }, 100);
    }));
    printRow("forsSign", withMaxParallelism(1, [&]() {
        return measureAvgUs(
            [&]() { return forsSign(P, asRef(S), 0, 3, indices, forsSig.data()); }, 10);
    }));

    std::cout << "\n== Concurrency sweep (wall clock) ==\n";
    std::cout << std::left << std::setw(18) << "operation" << std::right << std::setw(8)
              << "threads" << std::setw(12) << "time\n";
    for (size_t const threads : {size_t{1}, size_t{2}, size_t{4}, size_t{8}, size_t{16}})
    {
        double kg = 0;
        double sg = 0;
        double vf = 0;
        withMaxParallelism(threads, [&]() {
            kg = measureAvgUs([&]() { return keygen(seedRef, PROFILE_STANDARD_B).root; }, 2);
            sg = measureAvgUs([&]() { return sign(state1, msg); }, 5);
            vf = measureAvgUs(
                [&]() { return verify(bytesConstRef(pk.data(), pk.size()), msg, sigRef); }, 100);
        });
        printConcurrencyRow("keygen", threads, kg);
        printConcurrencyRow("sign", threads, sg);
        printConcurrencyRow("verify", threads, vf);
    }
    return 0;
}
