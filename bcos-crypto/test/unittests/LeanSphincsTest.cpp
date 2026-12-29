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
 * @file LeanSphincsTest.cpp
 * @brief Unit tests for leanSPHINCS WOTS+C, FORS and hypertree.
 */

#include "LeanSphincsTestGoldenKeygenVectors.h"
#include "LeanSphincsTestVectors.h"
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsCommon.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsFors.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsHyperTree.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsWots.h>
#include <bcos-utilities/DataConvertUtility.h>
#include <bcos-utilities/testutils/TestPromptFixture.h>
#include <tbb/global_control.h>
#include <boost/test/unit_test.hpp>
#include <algorithm>
#include <cstring>
#include <string_view>

using namespace bcos;
using namespace bcos::crypto;

namespace bcos::test
{
BOOST_FIXTURE_TEST_SUITE(LeanSphincsTest, TestPromptFixture)

namespace
{
using bcos::crypto::leansphincs::asRef;

template <size_t N>
bytesConstRef asRef(std::array<bcos::byte, N> const& _data)
{
    return bytesConstRef(_data.data(), _data.size());
}

template <class Fn>
auto withMaxParallelism(size_t _maxParallelism, Fn&& _fn) -> decltype(_fn())
{
    tbb::global_control control(tbb::global_control::max_allowed_parallelism, _maxParallelism);
    return _fn();
}

std::string bytesToHex(bytesConstRef _data)
{
    return toHex(_data);
}

bytes hexToBytes(std::string_view _hex)
{
    auto nibble = [](char c) -> bcos::byte {
        if (c >= '0' && c <= '9')
        {
            return static_cast<bcos::byte>(c - '0');
        }
        if (c >= 'a' && c <= 'f')
        {
            return static_cast<bcos::byte>(c - 'a' + 10);
        }
        if (c >= 'A' && c <= 'F')
        {
            return static_cast<bcos::byte>(c - 'A' + 10);
        }
        return 0;
    };
    bytes out(_hex.size() / 2);
    for (size_t i = 0; i < out.size(); ++i)
    {
        out[i] = static_cast<bcos::byte>((nibble(_hex[2 * i]) << 4) | nibble(_hex[2 * i + 1]));
    }
    return out;
}

bytes deterministicBytes(size_t _len, uint32_t _seed)
{
    bytes out(_len);
    uint32_t x = _seed * 2654435761u + 0x9e3779b9u;
    for (size_t i = 0; i < _len; ++i)
    {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        out[i] = static_cast<bcos::byte>(x & 0xff);
    }
    return out;
}

/// Test/bench-only one-shot helpers (production code uses LeanSphincsHasher directly).
bytes keccak256(bytesConstRef _data)
{
    bytes out(32, 0);
    leansphincs::LeanSphincsHasher sponge(leansphincs::HashAlgorithm::Keccak256);
    sponge.update(_data);
    sponge.finalize(out.data(), out.size());
    return out;
}

leansphincs::PublicKey serializePublicKey(
    leansphincs::Node const& _P, leansphincs::Node const& _root)
{
    leansphincs::PublicKey out{};
    std::memcpy(out.data(), _P.data(), leansphincs::NODE_LEN);
    std::memcpy(out.data() + leansphincs::NODE_LEN, _root.data(), leansphincs::NODE_LEN);
    return out;
}

leansphincs::PublicKey serializePublicKey(leansphincs::SignerState const& _state)
{
    return serializePublicKey(_state.P, _state.root);
}

leansphincs::Node computeTopRoot(bytesConstRef _S, uint8_t _profileB)
{
    return leansphincs::keygen(_S, _profileB).root;
}

using WotsDigits = std::array<uint32_t, leansphincs::WOTS_V>;

WotsDigits wotsDigits(leansphincs::Node const& _P, uint8_t _layer, uint64_t _tree, uint32_t _leaf,
    leansphincs::Node const& _M, bytesConstRef _counter)
{
    if (_counter.size() < leansphincs::WOTS_COUNTER_LEN)
    {
        throw std::invalid_argument("leanSPHINCS wotsDigits: counter shorter than 4 bytes");
    }
    auto const address =
        leansphincs::makeAdrs(_layer, _tree, leansphincs::AdrsType::ENCODING, _leaf);
    bytes input;
    input.insert(input.end(), _P.begin(), _P.end());
    input.insert(input.end(), address.begin(), address.end());
    input.insert(input.end(), _M.begin(), _M.end());
    input.insert(input.end(), _counter.data(), _counter.data() + leansphincs::WOTS_COUNTER_LEN);
    auto const hash = keccak256(asRef(input));

    WotsDigits digits{};
    for (size_t i = 0; i < leansphincs::WOTS_V; ++i)
    {
        bcos::byte const nibble = (i % 2 == 0) ? (hash[i / 2] >> 4) : (hash[i / 2] & 0x0f);
        digits[i] = static_cast<uint32_t>(nibble);
    }
    return digits;
}

leansphincs::Node wotsChain(leansphincs::Node const& _P, uint8_t _layer, uint64_t _tree,
    uint32_t _leaf, uint32_t _i, leansphincs::Node _value, uint32_t _start, uint32_t _end)
{
    for (uint32_t j = _start; j < _end; ++j)
    {
        auto const address =
            leansphincs::makeAdrs(_layer, _tree, leansphincs::AdrsType::CHAIN, _leaf, _i, j);
        _value = leansphincs::th(_P, address, asRef(_value));
    }
    return _value;
}

/// Offset in a 6772-byte signature where layer @p _layer starts
/// (R 20 + FORS 3740 + previous layers).
constexpr size_t lsLayerStart(size_t _layer)
{
    size_t offset = leansphincs::NODE_LEN + leansphincs::FORS_SIGNATURE_LEN;
    for (size_t i = 0; i < _layer; ++i)
    {
        offset += leansphincs::layerSignatureLen(i);
    }
    return offset;
}
static_assert(lsLayerStart(0) == 3760, "layer 0 offset");
static_assert(lsLayerStart(1) == 4664, "layer 1 offset");
static_assert(lsLayerStart(2) == 5568, "layer 2 offset");
static_assert(lsLayerStart(3) == leansphincs::SIGNATURE_LEN, "signature length");

std::array<bcos::byte, 4> lsBe32(uint32_t _value)
{
    return {static_cast<bcos::byte>((_value >> 24) & 0xff),
        static_cast<bcos::byte>((_value >> 16) & 0xff),
        static_cast<bcos::byte>((_value >> 8) & 0xff), static_cast<bcos::byte>(_value & 0xff)};
}

/// Smallest counters c (big-endian, 4 bytes) whose WOTS+C digits sum to WOTS_T.
std::vector<uint32_t> lsFindWotsCounters(leansphincs::Node const& _P, uint8_t _layer,
    uint64_t _tree, uint32_t _leaf, leansphincs::Node const& _M, size_t _wanted)
{
    std::vector<uint32_t> result;
    for (uint64_t c = 0; c < 200000 && result.size() < _wanted; ++c)
    {
        auto const counterBytes = lsBe32(static_cast<uint32_t>(c));
        auto const digits = wotsDigits(
            _P, _layer, _tree, _leaf, _M, bytesConstRef(counterBytes.data(), counterBytes.size()));
        uint32_t sum = 0;
        for (auto const digit : digits)
        {
            sum += digit;
        }
        if (sum == leansphincs::WOTS_T)
        {
            result.push_back(static_cast<uint32_t>(c));
        }
    }
    return result;
}

template <class Container>
Container lsWithFlip(Container const& _data, size_t _offset, bcos::byte _mask = 0x01)
{
    auto copy = _data;
    copy.at(_offset) ^= _mask;
    return copy;
}
}  // namespace

BOOST_AUTO_TEST_CASE(testUpstreamGoldenVectors)
{
    using namespace bcos::crypto::leansphincs;
    using namespace bcos::test::leansphincs_vectors;
    BOOST_REQUIRE_GT(sizeof(kUpstreamVectors) / sizeof(kUpstreamVectors[0]), size_t{0});

    for (auto const& vec : kUpstreamVectors)
    {
        auto const pk = hexToBytes(vec.pk);
        auto const msgBytes = hexToBytes(vec.message);
        auto const sig = hexToBytes(vec.signature);
        BOOST_REQUIRE_EQUAL(pk.size(), PUBLIC_KEY_LEN);
        BOOST_REQUIRE_EQUAL(msgBytes.size(), MSG_LEN);
        BOOST_REQUIRE_EQUAL(sig.size(), SIGNATURE_LEN);

        Message msg{};
        std::memcpy(msg.data(), msgBytes.data(), MSG_LEN);
        bytesConstRef const pkRef(pk.data(), pk.size());
        bytesConstRef const sigRef(sig.data(), sig.size());

        for (size_t const concurrency : {size_t{1}, size_t{2}, size_t{4}, size_t{8}})
        {
            BOOST_CHECK(
                withMaxParallelism(concurrency, [&]() { return verify(pkRef, msg, sigRef); }));
        }

        // Tampering either half of the public key or either end of the message fails.
        for (size_t const offset : {size_t{0}, NODE_LEN - 1, NODE_LEN, PUBLIC_KEY_LEN - 1})
        {
            auto const badPk = lsWithFlip(pk, offset);
            BOOST_CHECK_MESSAGE(
                !verify(asRef(badPk), msg, sigRef), vec.label << ": pk byte " << offset);
        }
        for (size_t const offset : {size_t{0}, MSG_LEN - 1})
        {
            auto badMsg = msg;
            badMsg[offset] ^= 0x01;
            BOOST_CHECK_MESSAGE(
                !verify(pkRef, badMsg, sigRef), vec.label << ": msg byte " << offset);
        }

        // Tampering a byte in every signature region (R, FORS, each WOTS/counter/path).
        std::vector<size_t> signatureOffsets = {0, NODE_LEN - 1, NODE_LEN,
            NODE_LEN + FORS_SIGNATURE_LEN / 2, NODE_LEN + FORS_SIGNATURE_LEN - 1};
        for (size_t layer = 0; layer < HYPERTREE_LAYERS; ++layer)
        {
            auto const base = lsLayerStart(layer);
            signatureOffsets.push_back(base);                         // WOTS counter first byte
            signatureOffsets.push_back(base + WOTS_COUNTER_LEN - 1);  // counter last byte
            signatureOffsets.push_back(base + WOTS_COUNTER_LEN);      // first chain byte
            signatureOffsets.push_back(base + WOTS_COUNTER_LEN + NODE_LEN);  // second chain
            signatureOffsets.push_back(base + WOTS_SIGNATURE_LEN);           // first path byte
            signatureOffsets.push_back(
                base + WOTS_SIGNATURE_LEN + layerPathLen(layer) - 1);  // last path byte
        }
        for (auto const offset : signatureOffsets)
        {
            auto const badSig = lsWithFlip(sig, offset);
            BOOST_CHECK_MESSAGE(
                !verify(pkRef, msg, asRef(badSig)), vec.label << ": sig byte " << offset);
        }

        // Signature length must be exactly 6772; one extra byte fails.
        bytes longer = sig;
        longer.push_back(0);
        BOOST_CHECK(!verify(pkRef, msg, asRef(longer)));
        BOOST_CHECK(!verify(pkRef, msg, bytesConstRef(sig.data(), sig.size() - 1)));
        BOOST_CHECK(!verify(pkRef, msg, bytesConstRef()));
    }

    // Every 13th byte of the first signature is covered by a flip test, so all regions
    // including all path bytes and chain words are exercised across the signature.
    {
        auto const& vec = kUpstreamVectors[0];
        auto const pk = hexToBytes(vec.pk);
        auto const msgBytes = hexToBytes(vec.message);
        auto const sig = hexToBytes(vec.signature);
        Message msg{};
        std::memcpy(msg.data(), msgBytes.data(), MSG_LEN);
        bytesConstRef const pkRef(pk.data(), pk.size());
        for (size_t offset = 0; offset < SIGNATURE_LEN; offset += 13)
        {
            auto tampered = sig;
            tampered[offset] ^= 0x80;
            BOOST_CHECK_MESSAGE(!verify(pkRef, msg, asRef(tampered)), "byte " << offset);
        }
    }
}

BOOST_AUTO_TEST_CASE(testReferenceKeygenAndSign)
{
    using namespace bcos::crypto::leansphincs;
    using namespace bcos::test::leansphincs_vectors;

    for (auto const& vec : kReferenceKeygenSignVectors)
    {
        auto const seed = hexToBytes(vec.seed);
        auto const msgBytes = hexToBytes(vec.message);
        auto const expectedPk = hexToBytes(vec.pk);
        auto const expectedSig = hexToBytes(vec.signature);
        BOOST_REQUIRE_EQUAL(seed.size(), SEED_LEN);
        BOOST_REQUIRE_EQUAL(msgBytes.size(), MSG_LEN);
        BOOST_REQUIRE_EQUAL(expectedPk.size(), PUBLIC_KEY_LEN);
        BOOST_REQUIRE_EQUAL(expectedSig.size(), SIGNATURE_LEN);

        Message msg{};
        std::memcpy(msg.data(), msgBytes.data(), MSG_LEN);

        auto const state = keygen(asRef(seed), PROFILE_STANDARD_B);
        auto const pk = serializePublicKey(state);
        BOOST_CHECK_EQUAL(bytesToHex(asRef(pk)), std::string(vec.pk));

        auto const sig = sign(state, msg);
        BOOST_REQUIRE(sig.has_value());
        BOOST_CHECK_EQUAL(bytesToHex(asRef(*sig)), std::string(vec.signature));

        BOOST_CHECK(verify(asRef(pk), msg, asRef(*sig)));
        BOOST_CHECK(verify(asRef(expectedPk), msg, asRef(expectedSig)));

        auto const sig4 = withMaxParallelism(4, [&]() { return sign(state, msg); });
        BOOST_REQUIRE(sig4.has_value());
        BOOST_CHECK(*sig4 == *sig);
    }
}

BOOST_AUTO_TEST_CASE(testMultiThreadConsistency)
{
    using namespace bcos::crypto::leansphincs;
    Seed seed{};
    for (size_t i = 0; i < SEED_LEN; ++i)
    {
        seed[i] = static_cast<bcos::byte>((i * 7 + 3) & 0xff);
    }
    bytesConstRef const seedRef(seed.data(), seed.size());
    Message msg{};
    for (size_t i = 0; i < MSG_LEN; ++i)
    {
        msg[i] = static_cast<bcos::byte>((i * 13 + 1) & 0xff);
    }

    auto const state1 =
        withMaxParallelism(1, [&]() { return keygen(seedRef, PROFILE_STANDARD_B); });
    auto const pk1 = serializePublicKey(state1);
    auto const sig1 = withMaxParallelism(1, [&]() { return sign(state1, msg); });
    BOOST_REQUIRE(sig1.has_value());
    BOOST_CHECK(withMaxParallelism(1, [&]() {
        return verify(
            bytesConstRef(pk1.data(), pk1.size()), msg, bytesConstRef(sig1->data(), sig1->size()));
    }));

    for (size_t const concurrency : {size_t{2}, size_t{4}, size_t{8}, size_t{16}})
    {
        auto const stateN =
            withMaxParallelism(concurrency, [&]() { return keygen(seedRef, PROFILE_STANDARD_B); });
        auto const pkN = serializePublicKey(stateN);
        BOOST_CHECK(pk1 == pkN);
        auto const sigN = withMaxParallelism(concurrency, [&]() { return sign(stateN, msg); });
        BOOST_REQUIRE(sigN.has_value());
        BOOST_CHECK(*sig1 == *sigN);
        BOOST_CHECK(withMaxParallelism(concurrency, [&]() {
            return verify(bytesConstRef(pkN.data(), pkN.size()), msg,
                bytesConstRef(sigN->data(), sigN->size()));
        }));
    }

    // Component-level consistency under explicit concurrency scopes.
    Node P{};
    for (size_t i = 0; i < NODE_LEN; ++i)
    {
        P[i] = static_cast<bcos::byte>(i + 1);
    }
    bytes S(SEED_LEN, 0x3c);
    Node M{};
    for (size_t i = 0; i < NODE_LEN; ++i)
    {
        M[i] = static_cast<bcos::byte>(i + 2);
    }
    std::array<uint32_t, FORS_K> indices{};
    for (size_t c = 0; c < FORS_K; ++c)
    {
        indices[c] = static_cast<uint32_t>((c * 53 + 7) % FORS_LEAVES_PER_TREE);
    }
    auto const wotsPk1 =
        withMaxParallelism(1, [&]() { return wotsPublicKey(P, asRef(S), 0, 0, 5); });
    auto const wotsPk4 =
        withMaxParallelism(4, [&]() { return wotsPublicKey(P, asRef(S), 0, 0, 5); });
    BOOST_CHECK(wotsPk1 == wotsPk4);
    WotsSignatureBytes wotsSig1{};
    WotsSignatureBytes wotsSig4{};
    BOOST_REQUIRE(withMaxParallelism(
        1, [&]() { return wotsSign(P, asRef(S), 0, 0, 5, M, wotsSig1.data()); }));
    BOOST_REQUIRE(withMaxParallelism(
        4, [&]() { return wotsSign(P, asRef(S), 0, 0, 5, M, wotsSig4.data()); }));
    BOOST_CHECK(wotsSig1 == wotsSig4);

    auto const wotsRecovered1 =
        withMaxParallelism(1, [&]() { return wotsPkFromSig(P, 0, 0, 5, M, asRef(wotsSig1)); });
    auto const wotsRecovered4 =
        withMaxParallelism(4, [&]() { return wotsPkFromSig(P, 0, 0, 5, M, asRef(wotsSig1)); });
    BOOST_REQUIRE(wotsRecovered1.has_value());
    BOOST_REQUIRE(wotsRecovered4.has_value());
    BOOST_CHECK(*wotsRecovered1 == wotsPk1);
    BOOST_CHECK(*wotsRecovered4 == wotsPk1);

    ForsSignatureBytes forsSig1{};
    ForsSignatureBytes forsSig4{};
    auto const forsRoot1 = withMaxParallelism(
        1, [&]() { return forsSign(P, asRef(S), 0, 5, indices, forsSig1.data()); });
    auto const forsRoot4 = withMaxParallelism(
        4, [&]() { return forsSign(P, asRef(S), 0, 5, indices, forsSig4.data()); });
    BOOST_CHECK(forsRoot1 == forsRoot4);
    BOOST_CHECK(forsSig1 == forsSig4);
    auto const recovered1 =
        withMaxParallelism(1, [&]() { return forsPkFromSig(P, 0, 5, indices, asRef(forsSig1)); });
    auto const recovered4 =
        withMaxParallelism(4, [&]() { return forsPkFromSig(P, 0, 5, indices, asRef(forsSig1)); });
    BOOST_REQUIRE(recovered1.has_value());
    BOOST_REQUIRE(recovered4.has_value());
    BOOST_CHECK(*recovered1 == forsRoot1);
    BOOST_CHECK(*recovered4 == forsRoot1);
}

BOOST_AUTO_TEST_CASE(testWotsRoundtrip)
{
    using namespace bcos::crypto::leansphincs;
    Node P{};
    std::fill(P.begin(), P.end(), static_cast<bcos::byte>(0x01));
    bytes S(SEED_LEN, 0x02);
    Node M{};
    std::fill(M.begin(), M.end(), static_cast<bcos::byte>(0x03));

    constexpr uint8_t layer = 0;
    constexpr uint64_t tree = 0;
    constexpr uint32_t leaf = 7;

    auto const pk = wotsPublicKey(P, asRef(S), layer, tree, leaf);
    WotsSignatureBytes sig{};
    BOOST_REQUIRE(wotsSign(P, asRef(S), layer, tree, leaf, M, sig.data()));
    BOOST_CHECK_EQUAL(sig.size(), WOTS_SIGNATURE_LEN);

    auto const recovered = wotsPkFromSig(P, layer, tree, leaf, M, asRef(sig));
    BOOST_REQUIRE(recovered.has_value());
    BOOST_CHECK(*recovered == pk);

    // Counter search picks the smallest counter whose digit sum is WOTS_T.
    auto const validCounters = lsFindWotsCounters(P, layer, tree, leaf, M, 2);
    BOOST_REQUIRE_EQUAL(validCounters.size(), 2);
    auto const expectedCounter = lsBe32(validCounters[0]);
    BOOST_CHECK(std::equal(expectedCounter.begin(), expectedCounter.end(), sig.begin()));

    // A non-minimal counter with a valid digit sum is still accepted by wotsPkFromSig.
    {
        auto const counter2 = lsBe32(validCounters[1]);
        auto const digits2 =
            wotsDigits(P, layer, tree, leaf, M, bytesConstRef(counter2.data(), counter2.size()));
        auto const starts =
            secret<WOTS_V>(P, asRef(S), makeAdrs(layer, tree, AdrsType::WOTS_PRF, leaf));
        WotsSignatureBytes sig2{};
        std::memcpy(sig2.data(), counter2.data(), WOTS_COUNTER_LEN);
        for (size_t i = 0; i < WOTS_V; ++i)
        {
            auto const value =
                wotsChain(P, layer, tree, leaf, static_cast<uint32_t>(i), starts[i], 0, digits2[i]);
            std::memcpy(sig2.data() + WOTS_COUNTER_LEN + i * NODE_LEN, value.data(), NODE_LEN);
        }
        auto const recovered2 = wotsPkFromSig(P, layer, tree, leaf, M, asRef(sig2));
        BOOST_REQUIRE(recovered2.has_value());
        BOOST_CHECK(*recovered2 == pk);
    }

    // Tampering with a chain value must not recover the same public key.
    auto const tampered = lsWithFlip(sig, WOTS_COUNTER_LEN + 5, 0xff);
    auto const bad = wotsPkFromSig(P, layer, tree, leaf, M, asRef(tampered));
    BOOST_CHECK(!bad.has_value() || *bad != pk);

    // A counter whose digit sum is not T must be rejected.
    auto wrongCounter = sig;
    uint32_t counter = 0;
    bool foundBadCounter = false;
    for (uint32_t c = 0; c < 64; ++c)
    {
        auto const counterBytes = lsBe32(c);
        auto const digits = wotsDigits(
            P, layer, tree, leaf, M, bytesConstRef(counterBytes.data(), counterBytes.size()));
        uint32_t sum = 0;
        for (auto const d : digits)
        {
            sum += d;
        }
        if (sum != WOTS_T)
        {
            counter = c;
            foundBadCounter = true;
            break;
        }
    }
    BOOST_REQUIRE(foundBadCounter);
    auto const wrongCounterBytes = lsBe32(counter);
    std::memcpy(wrongCounter.data(), wrongCounterBytes.data(), WOTS_COUNTER_LEN);
    BOOST_CHECK(!wotsPkFromSig(P, layer, tree, leaf, M, asRef(wrongCounter)).has_value());

    // Wrong lengths (short, empty, long).
    BOOST_CHECK(!wotsPkFromSig(P, layer, tree, leaf, M, bytesConstRef(sig.data(), sig.size() - 1))
            .has_value());
    BOOST_CHECK(!wotsPkFromSig(P, layer, tree, leaf, M, bytesConstRef()).has_value());
    bytes longerSig(sig.begin(), sig.end());
    longerSig.push_back(0);
    BOOST_CHECK(!wotsPkFromSig(P, layer, tree, leaf, M, asRef(longerSig)).has_value());

    // wotsDigits requires at least 4 counter bytes.
    BOOST_CHECK_THROW(wotsDigits(P, layer, tree, leaf, M, bytesConstRef()), std::invalid_argument);
    std::array<bcos::byte, 3> shortCounter{1, 2, 3};
    BOOST_CHECK_THROW(wotsDigits(P, layer, tree, leaf, M,
                          bytesConstRef(shortCounter.data(), shortCounter.size())),
        std::invalid_argument);

    // Boundary messages (all zero / all 0xff) roundtrip and reject the wrong message.
    for (bcos::byte fill : {bcos::byte{0x00}, bcos::byte{0xff}})
    {
        Node boundaryM{};
        boundaryM.fill(fill);
        WotsSignatureBytes boundarySig{};
        BOOST_REQUIRE(wotsSign(P, asRef(S), layer, tree, leaf, boundaryM, boundarySig.data()));
        auto const boundaryPk = wotsPkFromSig(P, layer, tree, leaf, boundaryM, asRef(boundarySig));
        BOOST_REQUIRE(boundaryPk.has_value());
        BOOST_CHECK(*boundaryPk == pk);
        auto badM = boundaryM;
        badM[0] ^= 0x01;
        auto const badPk = wotsPkFromSig(P, layer, tree, leaf, badM, asRef(boundarySig));
        BOOST_CHECK(!badPk.has_value() || *badPk != pk);
    }

    // Different (layer, tree, leaf) produce a different one-time public key.
    BOOST_CHECK(wotsPublicKey(P, asRef(S), layer, tree, leaf + 1) != pk);
    BOOST_CHECK(wotsPublicKey(P, asRef(S), layer, tree + 1, leaf) != pk);
    BOOST_CHECK(wotsPublicKey(P, asRef(S), 1, tree, leaf) != pk);
}

BOOST_AUTO_TEST_CASE(testForsRoundtrip)
{
    using namespace bcos::crypto::leansphincs;
    Node P{};
    std::fill(P.begin(), P.end(), static_cast<bcos::byte>(0x11));
    bytes S(SEED_LEN, 0x22);
    constexpr uint64_t tree = 0;
    constexpr uint32_t leaf = 3;

    std::array<uint32_t, FORS_K> indices{};
    for (size_t c = 0; c < FORS_K; ++c)
    {
        indices[c] = static_cast<uint32_t>((c * 37) % FORS_LEAVES_PER_TREE);
    }

    ForsSignatureBytes forsSig{};
    auto const root = forsSign(P, asRef(S), tree, leaf, indices, forsSig.data());
    BOOST_CHECK_EQUAL(forsSig.size(), FORS_SIGNATURE_LEN);

    auto const recovered =
        forsPkFromSig(P, tree, leaf, indices, bytesConstRef(forsSig.data(), forsSig.size()));
    BOOST_REQUIRE(recovered.has_value());
    BOOST_CHECK(*recovered == root);

    // Wrong indices recover a different root.
    auto changed = indices;
    changed[0] = (changed[0] + 1) % FORS_LEAVES_PER_TREE;
    auto const badIdx = forsPkFromSig(P, tree, leaf, changed, asRef(forsSig));
    BOOST_CHECK(!badIdx.has_value() || *badIdx != root);

    // Tampered opening: chosen secret, first sibling, last sibling byte.
    for (size_t const offset : {size_t{0}, NODE_LEN, FORS_SIGNATURE_LEN - 1})
    {
        auto const tampered = lsWithFlip(forsSig, offset, 0xff);
        auto const bad = forsPkFromSig(P, tree, leaf, indices, asRef(tampered));
        BOOST_CHECK(!bad.has_value() || *bad != root);
    }

    // Wrong lengths (empty, short, one extra byte).
    BOOST_CHECK(
        !forsPkFromSig(P, tree, leaf, indices, bytesConstRef(forsSig.data(), forsSig.size() - 1))
            .has_value());
    BOOST_CHECK(!forsPkFromSig(P, tree, leaf, indices, bytesConstRef()).has_value());
    bytes longerSig(forsSig.begin(), forsSig.end());
    longerSig.push_back(0);
    BOOST_CHECK(!forsPkFromSig(P, tree, leaf, indices, asRef(longerSig)).has_value());

    // Index boundary values: 0 and FORS_LEAVES_PER_TREE - 1, and out-of-range rejection.
    auto const boundaryIndex = [&](uint32_t _i) {
        std::array<uint32_t, FORS_K> boundary{};
        boundary.fill(_i);
        return boundary;
    };
    for (uint32_t const indexValue : {uint32_t{0}, static_cast<uint32_t>(FORS_LEAVES_PER_TREE - 1)})
    {
        auto const boundary = boundaryIndex(indexValue);
        ForsSignatureBytes boundarySig{};
        auto const boundaryRoot = withMaxParallelism(
            4, [&]() { return forsSign(P, asRef(S), tree, leaf, boundary, boundarySig.data()); });
        auto const boundaryRecovered = withMaxParallelism(
            4, [&]() { return forsPkFromSig(P, tree, leaf, boundary, asRef(boundarySig)); });
        BOOST_REQUIRE(boundaryRecovered.has_value());
        BOOST_CHECK(*boundaryRecovered == boundaryRoot);
    }
    auto invalid = indices;
    invalid[3] = static_cast<uint32_t>(FORS_LEAVES_PER_TREE);
    BOOST_CHECK_THROW(
        forsSign(P, asRef(S), tree, leaf, invalid, forsSig.data()), std::out_of_range);
    BOOST_CHECK(!forsPkFromSig(P, tree, leaf, invalid, asRef(forsSig)).has_value());
    invalid[3] = static_cast<uint32_t>(FORS_LEAVES_PER_TREE + 100000);
    BOOST_CHECK_THROW(
        forsSign(P, asRef(S), tree, leaf, invalid, forsSig.data()), std::out_of_range);
    BOOST_CHECK(!forsPkFromSig(P, tree, leaf, invalid, asRef(forsSig)).has_value());

    // Different hypertree leaf/tree gives a different FORS root.
    auto const otherLeaf = withMaxParallelism(4, [&]() {
        ForsSignatureBytes tmp{};
        return forsSign(P, asRef(S), tree, leaf + 1, indices, tmp.data());
    });
    BOOST_CHECK(otherLeaf != root);
    auto const otherTree = withMaxParallelism(4, [&]() {
        ForsSignatureBytes tmp{};
        return forsSign(P, asRef(S), tree + 1, leaf, indices, tmp.data());
    });
    BOOST_CHECK(otherTree != root);
}

BOOST_AUTO_TEST_CASE(testHyperTreeSignVerify)
{
    using namespace bcos::crypto::leansphincs;
    std::array<bcos::byte, SEED_LEN> seedStorage{};
    bytesConstRef seed(seedStorage.data(), seedStorage.size());

    // Invalid seed lengths and profiles are rejected before any hashing.
    {
        std::array<bcos::byte, SEED_LEN + 8> storage{};
        for (size_t const len : {size_t{0}, size_t{1}, SEED_LEN - 1, SEED_LEN + 1})
        {
            bytesConstRef const badSeed(storage.data(), len);
            BOOST_CHECK_THROW(keygen(badSeed, PROFILE_STANDARD_B), std::invalid_argument);
            BOOST_CHECK_THROW(computeTopRoot(badSeed, PROFILE_STANDARD_B), std::invalid_argument);
        }
        for (uint8_t const profile : {uint8_t{0}, uint8_t{9}, uint8_t{11}, uint8_t{255}})
        {
            BOOST_CHECK_THROW(keygen(seed, profile), std::invalid_argument);
            BOOST_CHECK_THROW(computeTopRoot(seed, profile), std::invalid_argument);
        }
    }

    auto const state = keygen(seed, PROFILE_STANDARD_B);
    BOOST_CHECK_EQUAL(state.S.size(), SEED_LEN);
    BOOST_CHECK(std::equal(state.S.begin(), state.S.end(), seedStorage.begin()));
    BOOST_CHECK_EQUAL(int(state.profileB), int(PROFILE_STANDARD_B));
    BOOST_CHECK_EQUAL(state.highTree.size(), PROFILE_STANDARD_HIGH_TREE_NODES);
    BOOST_CHECK_EQUAL(state.surrogateCount, LAYER_HEIGHTS[2] - PROFILE_STANDARD_B);
    BOOST_CHECK_GT(state.estimatedSize(), size_t{0});

    auto const pk = serializePublicKey(state);
    BOOST_REQUIRE_EQUAL(pk.size(), PUBLIC_KEY_LEN);
    BOOST_CHECK(serializePublicKey(state.P, state.root) == pk);
    BOOST_CHECK_EQUAL(bytesToHex(bytesConstRef(state.P.data(), state.P.size())),
        bytesToHex(bytesConstRef(pk.data(), NODE_LEN)));
    BOOST_CHECK_EQUAL(bytesToHex(bytesConstRef(state.root.data(), state.root.size())),
        bytesToHex(bytesConstRef(pk.data() + NODE_LEN, NODE_LEN)));
    BOOST_CHECK(computeTopRoot(seed, PROFILE_STANDARD_B) == state.root);
    BOOST_CHECK(withMaxParallelism(4, [&]() { return computeTopRoot(seed, PROFILE_STANDARD_B); }) ==
                state.root);

    Message msg{};
    for (size_t i = 0; i < MSG_LEN; ++i)
    {
        msg[i] = static_cast<bcos::byte>(i);
    }

    auto const sig = sign(state, msg);
    BOOST_REQUIRE(sig.has_value());
    BOOST_REQUIRE_EQUAL(sig->size(), SIGNATURE_LEN);
    BOOST_CHECK(verify(asRef(pk), msg, asRef(*sig)));

    // Deterministic: signing the same message again yields the same signature.
    auto const sigAgain = sign(state, msg);
    BOOST_REQUIRE(sigAgain.has_value());
    BOOST_CHECK(*sigAgain == *sig);

    // Boundary messages (all zero / all 0xff) sign and verify, and differ from msg.
    for (bcos::byte fill : {bcos::byte{0x00}, bcos::byte{0xff}})
    {
        Message boundaryMsg{};
        boundaryMsg.fill(fill);
        auto const boundarySig = sign(state, boundaryMsg);
        BOOST_REQUIRE(boundarySig.has_value());
        BOOST_CHECK(*boundarySig != *sig);
        BOOST_CHECK(verify(asRef(pk), boundaryMsg, asRef(*boundarySig)));
        auto const boundaryAgain = sign(state, boundaryMsg);
        BOOST_REQUIRE(boundaryAgain.has_value());
        BOOST_CHECK(*boundaryAgain == *boundarySig);
    }

    // Tampered message / signature / public key are rejected.
    auto badMsg = msg;
    badMsg[0] ^= 0x01;
    BOOST_CHECK(!verify(asRef(pk), badMsg, asRef(*sig)));
    badMsg = msg;
    badMsg[MSG_LEN - 1] ^= 0x01;
    BOOST_CHECK(!verify(asRef(pk), badMsg, asRef(*sig)));

    for (size_t const offset : {size_t{0}, NODE_LEN - 1, NODE_LEN, PUBLIC_KEY_LEN - 1})
    {
        auto const badPk = lsWithFlip(pk, offset);
        BOOST_CHECK(!verify(asRef(badPk), msg, asRef(*sig)));
    }

    // Every signature region (R, FORS, layer WOTS, layer paths) and every bit of the
    // three 4-byte WOTS+C counters (offsets 3760, 4664, 5568) must be authenticated.
    auto const expectSignatureRejected = [&](bytes const& _badSig, size_t _offset) {
        BOOST_CHECK_MESSAGE(!verify(asRef(pk), msg, bytesConstRef(_badSig.data(), _badSig.size())),
            "tampered signature offset " << _offset);
    };
    {
        auto badSig = *sig;
        badSig[SIGNATURE_LEN - 1] ^= 0x01;
        expectSignatureRejected(badSig, SIGNATURE_LEN - 1);
        badSig = *sig;
        badSig[0] ^= 0x01;
        expectSignatureRejected(badSig, 0);
    }
    for (size_t layer = 0; layer < HYPERTREE_LAYERS; ++layer)
    {
        auto const base = lsLayerStart(layer);
        for (size_t const offset : {base, base + WOTS_COUNTER_LEN - 1, base + WOTS_COUNTER_LEN,
                 base + WOTS_COUNTER_LEN + NODE_LEN, base + WOTS_SIGNATURE_LEN,
                 base + WOTS_SIGNATURE_LEN + layerPathLen(layer) - 1})
        {
            auto badSig = *sig;
            badSig[offset] ^= 0x01;
            expectSignatureRejected(badSig, offset);
        }
        for (size_t byteIdx = 0; byteIdx < WOTS_COUNTER_LEN; ++byteIdx)
        {
            for (int bit = 0; bit < 8; ++bit)
            {
                auto badSig = *sig;
                auto const offset = base + byteIdx;
                badSig[offset] ^= static_cast<bcos::byte>(1u << bit);
                expectSignatureRejected(badSig, offset);
            }
        }
    }

    // Wrong lengths (short, empty, longer; signature with appended public key is not a raw sig).
    BOOST_CHECK(!verify(asRef(pk), msg, bytesConstRef(sig->data(), sig->size() - 1)));
    BOOST_CHECK(!verify(asRef(pk), msg, bytesConstRef()));
    bytes longerSig(sig->begin(), sig->end());
    longerSig.push_back(0);
    BOOST_CHECK(!verify(asRef(pk), msg, asRef(longerSig)));
    auto sigWithPub = *sig;
    sigWithPub.insert(sigWithPub.end(), pk.begin(), pk.end());
    BOOST_CHECK_EQUAL(sigWithPub.size(), SIGNATURE_WITH_PUB_LEN);
    BOOST_CHECK(!verify(asRef(pk), msg, asRef(sigWithPub)));

    BOOST_CHECK(!verify(bytesConstRef(pk.data(), pk.size() - 1), msg, asRef(*sig)));
    BOOST_CHECK(!verify(bytesConstRef(), msg, asRef(*sig)));
    bytes longerPk(pk.begin(), pk.end());
    longerPk.push_back(0);
    BOOST_CHECK(!verify(asRef(longerPk), msg, asRef(*sig)));
}

BOOST_AUTO_TEST_CASE(testMalformedAndFuzzInputs)
{
    using namespace bcos::crypto::leansphincs;
    using namespace bcos::test::leansphincs_vectors;
    auto const& vec = kUpstreamVectors[0];
    auto const goodPk = hexToBytes(vec.pk);
    auto const goodMsgBytes = hexToBytes(vec.message);
    auto const goodSig = hexToBytes(vec.signature);
    Message goodMsg{};
    std::memcpy(goodMsg.data(), goodMsgBytes.data(), MSG_LEN);

    // Deterministic fuzz of malformed lengths and random contents: never throws, false.
    for (uint32_t iter = 0; iter < 64; ++iter)
    {
        auto const pkLen = (iter % 4 == 0) ? PUBLIC_KEY_LEN : (iter * 7) % 64;
        auto const sigLen = (iter % 3 == 0) ? SIGNATURE_LEN : (iter * 101) % 7000;
        auto pkBytes = deterministicBytes(pkLen, iter + 2);
        auto sigBytes = deterministicBytes(sigLen, iter + 3);
        auto const msgBytes = deterministicBytes(MSG_LEN, iter + 1);
        Message msg{};
        std::memcpy(msg.data(), msgBytes.data(), MSG_LEN);
        bool const ok = verify(asRef(pkBytes), msg, asRef(sigBytes));
        BOOST_CHECK(!ok);
    }

    // All-zero / all-0xff inputs and empty inputs.
    for (bcos::byte fill : {bcos::byte{0x00}, bcos::byte{0xff}})
    {
        bytes pk(PUBLIC_KEY_LEN, fill);
        bytes sig(SIGNATURE_LEN, fill);
        BOOST_CHECK(!verify(asRef(pk), goodMsg, asRef(sig)));
        BOOST_CHECK(!verify(bytesConstRef(), Message{}, bytesConstRef()));
    }

    // Random signature under the valid key, and random key with the valid signature.
    for (uint32_t iter = 0; iter < 8; ++iter)
    {
        auto const randomSig = deterministicBytes(SIGNATURE_LEN, iter + 50);
        BOOST_CHECK(!verify(asRef(goodPk), goodMsg, asRef(randomSig)));
        auto const randomPk = deterministicBytes(PUBLIC_KEY_LEN, iter + 60);
        BOOST_CHECK(!verify(asRef(randomPk), goodMsg, asRef(goodSig)));
    }

    // Malformed lengths for raw verify.
    for (size_t const len : {size_t{0}, size_t{1}, PUBLIC_KEY_LEN - 1, PUBLIC_KEY_LEN + 1})
    {
        auto pkBytes = deterministicBytes(len, 99);
        BOOST_CHECK(!verify(asRef(pkBytes), goodMsg, asRef(goodSig)));
    }
    for (size_t const len :
        {size_t{0}, size_t{1}, SIGNATURE_LEN - 1, SIGNATURE_LEN + 1, SIGNATURE_WITH_PUB_LEN})
    {
        auto sigBytes = deterministicBytes(len, 98);
        BOOST_CHECK(!verify(asRef(goodPk), goodMsg, asRef(sigBytes)));
    }

    // Component fuzz: random signature lengths/content must not crash or throw.
    Node P{};
    std::memcpy(P.data(), goodPk.data(), NODE_LEN);
    Node wotsMessage{};
    std::memcpy(wotsMessage.data(), goodMsg.data(), NODE_LEN);
    std::array<uint32_t, FORS_K> indices{};
    for (uint32_t iter = 0; iter < 16; ++iter)
    {
        auto const len = (iter * 37) % (WOTS_SIGNATURE_LEN + 2);
        auto sigBytes = deterministicBytes(len, iter + 200);
        auto const wotsResult = wotsPkFromSig(P, 0, 0, 0, wotsMessage, asRef(sigBytes));
        if (len != WOTS_SIGNATURE_LEN)
        {
            BOOST_CHECK(!wotsResult.has_value());
        }
        auto forsBytes = deterministicBytes(len, iter + 300);
        auto const forsResult = forsPkFromSig(P, 0, 0, indices, asRef(forsBytes));
        if (len != FORS_SIGNATURE_LEN)
        {
            BOOST_CHECK(!forsResult.has_value());
        }
    }
}
BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
