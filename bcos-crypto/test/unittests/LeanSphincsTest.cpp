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
 * @brief Unit tests for leanSPHINCS (params, hash, WOTS+C, FORS, hypertree,
 *        key pair, SignatureCrypto and signature codec).
 */

#include "LeanSphincsTestGoldenKeygenVectors.h"
#include "LeanSphincsTestVectors.h"
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/signature/Exceptions.h>
#include <bcos-crypto/signature/codec/SignatureDataWithLeanSphincs.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsCommon.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsCrypto.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsFors.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsHash.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsHyperTree.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsKeyPair.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsWots.h>
#include <bcos-utilities/DataConvertUtility.h>
#include <bcos-utilities/testutils/TestPromptFixture.h>
#include <openssl/evp.h>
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

std::string bytesToHex(bytes const& _data)
{
    return toHex(bytesConstRef(_data.data(), _data.size()));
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

/// Independent SHAKE256 reference via a fresh OpenSSL EVP context (tests only; production
/// reuses a thread-local EVP_MD_CTX pool in LeanSphincsHash.h).
bytes opensslShake256(bytesConstRef _data, size_t _outLen)
{
    bytes out(_outLen);
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    if (ctx == nullptr)
    {
        return {};
    }
    EVP_DigestInit_ex(ctx, EVP_shake256(), nullptr);
    if (_data.size() > 0)
    {
        EVP_DigestUpdate(ctx, _data.data(), _data.size());
    }
    EVP_DigestFinalXOF(ctx, out.data(), _outLen);
    EVP_MD_CTX_free(ctx);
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

leansphincs::Node keccak256Node(bytesConstRef _data)
{
    leansphincs::LeanSphincsHasher hasher(leansphincs::HashAlgorithm::Keccak256);
    hasher.update(_data);
    std::array<bcos::byte, 32> digest{};
    hasher.finalize(digest.data(), digest.size());
    return *reinterpret_cast<leansphincs::Node const*>(digest.data());
}

bytes shake256(bytesConstRef _data, size_t _outLen)
{
    bytes out(_outLen, 0);
    leansphincs::LeanSphincsHasher sponge(leansphincs::HashAlgorithm::Shake256);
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

LeanSphincsKeyPair& sharedKeyPair()
{
    static std::shared_ptr<LeanSphincsKeyPair> keyPair = [] {
        std::array<bcos::byte, leansphincs::SEED_LEN> seed{};
        return std::make_shared<LeanSphincsKeyPair>(
            std::make_shared<KeyImpl>(bytes(seed.begin(), seed.end())));
    }();
    return *keyPair;
}
}  // namespace

BOOST_AUTO_TEST_CASE(testHashVectors)
{
    using namespace bcos::crypto::leansphincs;
    // keccak256("") == c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470
    auto const empty = keccak256Hash(bytesConstRef());
    BOOST_CHECK_EQUAL(toHex(bytesConstRef(empty.data(), empty.size())),
        "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");

    // shake256("", 4) == 46b9dd2b (evm/sphincs.py self-check)
    auto const shake = shake256(bytesConstRef(), 4);
    BOOST_CHECK_EQUAL(bytesToHex(bytesConstRef(shake.data(), shake.size())), "46b9dd2b");

    // SHAKE256("abc", 126) — FIPS 202 / formal/Tests/Vectors.lean known answer.
    std::string const abc = "abc";
    auto const shakeAbc =
        shake256(bytesConstRef(reinterpret_cast<bcos::byte const*>(abc.data()), abc.size()), 126);
    BOOST_CHECK_EQUAL(bytesToHex(bytesConstRef(shakeAbc.data(), shakeAbc.size())),
        "483366601360a8771c6863080cc4114d8db44530f8f1e1ee4f94ea37e78b5739"
        "d5a15bef186a5386c75744c0527e1faa9f8726e462a12a4feb06bd8801e751e4"
        "1385141204f329979fd3047a13c5657724ada64d2470157b3cdc288620944d78"
        "dbcddbd912993f0913f164fb2ce95131a2d09a3e6d51cbfc622720d7a75c");

    // SHAKE256 output is prefix-consistent across lengths.
    auto const longer = shake256(bytesConstRef(), 200);
    auto const shorter = shake256(bytesConstRef(), 136);
    BOOST_CHECK_EQUAL(bytesToHex(bytesConstRef(shorter.data(), shorter.size())),
        bytesToHex(bytesConstRef(longer.data(), shorter.size())));
}

BOOST_AUTO_TEST_CASE(testKeccakAndShakeSponge)
{
    using namespace bcos::crypto::leansphincs;

    // Known answers: Keccak-256("") and Keccak-256("abc").
    BOOST_CHECK_EQUAL(toHex(asRef(keccak256(bytesConstRef()))),
        "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");
    std::string const abc = "abc";
    bytesConstRef const abcRef(reinterpret_cast<bcos::byte const*>(abc.data()), abc.size());
    BOOST_CHECK_EQUAL(toHex(asRef(keccak256(abcRef))),
        "4e03657aea45a94fc7d47ba826c8d667c0d1e6e33a64a036ec44f58fa12d6c45");
    BOOST_CHECK_EQUAL(toHex(asRef(shake256(bytesConstRef(), 4))), "46b9dd2b");

    // Keccak-256 bit-for-bit vs OpenSSL for many lengths including rate boundaries,
    // and the 20-byte node truncation.
    for (size_t const len : {size_t{0}, size_t{1}, size_t{2}, size_t{3}, size_t{55}, size_t{62},
             size_t{66}, size_t{82}, size_t{84}, size_t{111}, size_t{112}, size_t{120}, size_t{135},
             size_t{136}, size_t{137}, size_t{272}, size_t{300}, size_t{648}, size_t{1024}})
    {
        auto const data = deterministicBytes(len, static_cast<uint32_t>(len + 1));
        bytesConstRef const ref(data.data(), data.size());
        auto const ours = keccak256(ref);
        auto const reference = keccak256Hash(ref);
        BOOST_REQUIRE_EQUAL(ours.size(), reference.size());
        BOOST_CHECK(std::equal(ours.begin(), ours.end(), reference.begin()));
        auto const node = keccak256Node(ref);
        BOOST_CHECK(std::equal(node.begin(), node.end(), reference.begin()));
    }

    // SHAKE256 vs OpenSSL EVP for single-input calls, including multi-block outputs.
    for (size_t const inLen : {size_t{0}, size_t{3}, size_t{82}, size_t{136}, size_t{300}})
    {
        auto const data = deterministicBytes(inLen, static_cast<uint32_t>(inLen + 7));
        bytesConstRef const ref(data.data(), data.size());
        for (size_t const outLen :
            {size_t{4}, size_t{20}, size_t{72}, size_t{80}, size_t{82}, size_t{84}, size_t{135},
                size_t{136}, size_t{137}, size_t{272}, size_t{300}, size_t{648}, size_t{18432}})
        {
            auto const ours = shake256(ref, outLen);
            auto const reference = opensslShake256(ref, outLen);
            BOOST_REQUIRE_EQUAL(ours.size(), reference.size());
            BOOST_CHECK(std::equal(ours.begin(), ours.end(), reference.begin()));
        }
    }

    // Incremental absorption (per-byte/irregular chunking) matches one-shot Keccak-256.
    for (size_t const len : {size_t{0}, size_t{1}, size_t{7}, size_t{82}, size_t{136}, size_t{137},
             size_t{300}, size_t{1000}})
    {
        auto const data = deterministicBytes(len, static_cast<uint32_t>(len + 13));
        bytesConstRef const ref(data.data(), data.size());
        auto const oneShot = keccak256(ref);
        for (size_t const chunk : {size_t{1}, size_t{3}, size_t{7}, size_t{17}, size_t{64}})
        {
            LeanSphincsHasher sponge(HashAlgorithm::Keccak256);
            for (size_t offset = 0; offset < data.size(); offset += chunk)
            {
                size_t const take = std::min(chunk, data.size() - offset);
                sponge.update(data.data() + offset, take);
            }
            bytes out(32, 0);
            sponge.finalize(out.data(), out.size());
            BOOST_CHECK(std::equal(oneShot.begin(), oneShot.end(), out.begin()));
        }
    }

    // Incremental SHAKE256 absorption matches one-shot output for large outputs too.
    for (size_t const len : {size_t{0}, size_t{82}, size_t{136}, size_t{137}, size_t{300}})
    {
        auto const data = deterministicBytes(len, static_cast<uint32_t>(len + 23));
        bytesConstRef const ref(data.data(), data.size());
        auto const oneShot = shake256(ref, 648);
        for (size_t const chunk : {size_t{1}, size_t{7}, size_t{64}})
        {
            LeanSphincsHasher sponge(HashAlgorithm::Shake256);
            for (size_t offset = 0; offset < data.size(); offset += chunk)
            {
                sponge.update(data.data() + offset, std::min(chunk, data.size() - offset));
            }
            bytes out(648, 0);
            sponge.finalize(out.data(), out.size());
            BOOST_CHECK(std::equal(oneShot.begin(), oneShot.end(), out.begin()));
        }
    }

    // Pooled context reuse across many sponge objects: constructing/finalizing fresh
    // sponges repeatedly must neither leak state nor mix Keccak-256 and SHAKE256 results.
    for (uint32_t iter = 0; iter < 1000; ++iter)
    {
        auto const data = deterministicBytes(static_cast<size_t>((iter * 37) % 300), iter + 100);
        bytesConstRef const ref(data.data(), data.size());
        auto const expected = keccak256(ref);
        bytes out(32, 0);
        {
            LeanSphincsHasher sponge(HashAlgorithm::Keccak256);
            sponge.update(data.data(), data.size());
            sponge.finalize(out.data(), out.size());
        }
        BOOST_REQUIRE(std::equal(expected.begin(), expected.end(), out.begin()));

        auto const shakeExpected = shake256(ref, 72);
        bytes shakeOut(72, 0);
        {
            LeanSphincsHasher sponge(HashAlgorithm::Shake256);
            sponge.update(data.data(), data.size());
            sponge.finalize(shakeOut.data(), shakeOut.size());
        }
        BOOST_REQUIRE(std::equal(shakeExpected.begin(), shakeExpected.end(), shakeOut.begin()));
    }

    // Empty message for both algorithms (finalize without update).
    {
        LeanSphincsHasher keccakSponge(HashAlgorithm::Keccak256);
        bytes keccakOut(32, 0);
        keccakSponge.finalize(keccakOut.data(), keccakOut.size());
        BOOST_CHECK_EQUAL(bytesToHex(asRef(keccakOut)),
            "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470");

        LeanSphincsHasher shakeSponge(HashAlgorithm::Shake256);
        bytes shakeOut(4, 0);
        shakeSponge.finalize(shakeOut.data(), shakeOut.size());
        BOOST_CHECK_EQUAL(bytesToHex(asRef(shakeOut)), "46b9dd2b");
    }

    // secret(tag, profileB, keysAddress, S, out, outLen) matches the keygen SHAKE256 domain.
    {
        std::array<bcos::byte, 80> buf{};
        buf.fill(0xEE);
        auto const keys = makeAdrs(0, 0, AdrsType::KEYS);
        bytes seed(SEED_LEN, 0x42);
        secret(TAG, PROFILE_STANDARD_B, keys, asRef(seed), buf.data() + 4, 52);
        bytes input;
        input.insert(input.end(), TAG.begin(), TAG.end());
        input.insert(input.end(), NODE_LEN - 12, 0);
        input.push_back(static_cast<bcos::byte>(PROFILE_STANDARD_B));
        input.insert(input.end(), keys.begin(), keys.end());
        input.insert(input.end(), seed.begin(), seed.end());
        auto const expected = shake256(asRef(input), 52);
        BOOST_CHECK(std::equal(expected.begin(), expected.end(), buf.begin() + 4));
        BOOST_CHECK_EQUAL(int(buf[0]), 0xEE);
        BOOST_CHECK_EQUAL(int(buf[3]), 0xEE);
        BOOST_CHECK_EQUAL(int(buf[56]), 0xEE);
        BOOST_CHECK_EQUAL(int(buf[79]), 0xEE);
    }

    // Repeated standalone calls are stable.
    for (int i = 0; i < 1000; ++i)
    {
        BOOST_CHECK_EQUAL(
            bytesToHex(asRef(keccak256Node(abcRef))), "4e03657aea45a94fc7d47ba826c8d667c0d1e6e3");
        BOOST_CHECK_EQUAL(
            bytesToHex(asRef(shake256(abcRef, 20))), "483366601360a8771c6863080cc4114d8db44530");
    }

    // secret(P, S, address, ...): SHAKE256(P || address || S, count*NODE_LEN), fixed arrays.
    Node P{};
    for (size_t i = 0; i < NODE_LEN; ++i)
    {
        P[i] = static_cast<bcos::byte>(i + 1);
    }
    bytes S(SEED_LEN, 0x5a);
    auto const address = makeAdrs(0, 0, AdrsType::FORS_PRF, 3, 0, 1024);
    auto const secretsBig = secret<FORS_LEAVES_PER_TREE>(P, asRef(S), address);
    BOOST_REQUIRE_EQUAL(secretsBig.size(), FORS_LEAVES_PER_TREE);
    bytes input;
    input.reserve(NODE_LEN + ADDRESS_LEN + SEED_LEN);
    input.insert(input.end(), P.begin(), P.end());
    input.insert(input.end(), address.begin(), address.end());
    input.insert(input.end(), S.begin(), S.end());
    auto const referenceSecrets =
        opensslShake256(bytesConstRef(input.data(), input.size()), FORS_LEAVES_PER_TREE * NODE_LEN);
    BOOST_CHECK(
        std::memcmp(secretsBig.data(), referenceSecrets.data(), referenceSecrets.size()) == 0);
    auto const secretsSmall = secret<WOTS_V>(P, asRef(S), address);
    BOOST_CHECK(std::memcmp(secretsSmall.data(), referenceSecrets.data(),
                    secretsSmall.size() * NODE_LEN) == 0);

    // secret writes exactly outLen bytes and leaves surrounding guard bytes untouched.
    {
        std::array<bcos::byte, 48> buf{};
        buf.fill(0xCC);
        auto const adrs = makeAdrs(1, 2, AdrsType::WOTS_PRF, 4);
        secret(P, asRef(S), adrs, buf.data() + 4, 40);
        bytes input2;
        input2.insert(input2.end(), P.begin(), P.end());
        input2.insert(input2.end(), adrs.begin(), adrs.end());
        input2.insert(input2.end(), S.begin(), S.end());
        auto const expected = shake256(asRef(input2), 40);
        BOOST_CHECK(std::equal(expected.begin(), expected.end(), buf.begin() + 4));
        BOOST_CHECK_EQUAL(int(buf[0]), 0xCC);
        BOOST_CHECK_EQUAL(int(buf[3]), 0xCC);
        BOOST_CHECK_EQUAL(int(buf[44]), 0xCC);
        BOOST_CHECK_EQUAL(int(buf[47]), 0xCC);
    }
}

BOOST_AUTO_TEST_CASE(testCommonPrimitivesAndBoundaries)
{
    using namespace bcos::crypto::leansphincs;

    // makeAdrs: 1-byte layer || 8-byte BE tree || 1-byte type || 3 x 4-byte BE words.
    {
        auto const address = makeAdrs(
            0x07, 0x0102030405060708ULL, AdrsType::FORS_TREE, 0x11223344, 0x55667788, 0x99aabbcc);
        std::array<bcos::byte, ADDRESS_LEN> expected{};
        expected[0] = 0x07;
        uint64_t const tree = 0x0102030405060708ULL;
        for (size_t i = 0; i < 8; ++i)
        {
            expected[1 + i] = static_cast<bcos::byte>((tree >> (8 * (7 - i))) & 0xff);
        }
        expected[9] = static_cast<bcos::byte>(AdrsType::FORS_TREE);
        uint32_t const words[3] = {0x11223344, 0x55667788, 0x99aabbcc};
        for (size_t w = 0; w < 3; ++w)
        {
            for (size_t i = 0; i < 4; ++i)
            {
                expected[10 + w * 4 + i] =
                    static_cast<bcos::byte>((words[w] >> (8 * (3 - i))) & 0xff);
            }
        }
        BOOST_CHECK(address == expected);

        auto const zero = makeAdrs(0, 0, AdrsType::CHAIN);
        std::array<bcos::byte, ADDRESS_LEN> zeros{};
        BOOST_CHECK(zero == zeros);
    }

    // position(): boundary indices and manual formula for all layers.
    {
        auto const [zeroTree, zeroLeaf] = position(0, 0);
        BOOST_CHECK_EQUAL(zeroTree, uint64_t{0});
        BOOST_CHECK_EQUAL(zeroLeaf, uint32_t{0});

        uint64_t const last = (uint64_t{1} << HYPERTREE_TOTAL_HEIGHT) - 1;  // 2^30 - 1
        {
            auto const [tree, leaf] = position(last, 0);
            BOOST_CHECK_EQUAL(tree, last >> 5);
            BOOST_CHECK_EQUAL(leaf, uint32_t{31});
        }
        {
            auto const [tree, leaf] = position(last, 1);
            BOOST_CHECK_EQUAL(tree, last >> 10);
            BOOST_CHECK_EQUAL(leaf, uint32_t{31});
        }
        {
            auto const [tree, leaf] = position(last, 2);
            BOOST_CHECK_EQUAL(tree, uint64_t{0});
            BOOST_CHECK_EQUAL(leaf, uint32_t{(1u << 20) - 1});
        }
        for (uint64_t idx = 1; idx < 100; ++idx)
        {
            uint64_t const value = (idx * 0x9E3779B97F4A7C15ULL) & last;
            for (size_t layer = 0; layer < HYPERTREE_LAYERS; ++layer)
            {
                uint64_t shift = 0;
                for (size_t l = 0; l < layer; ++l)
                {
                    shift += LAYER_HEIGHTS[l];
                }
                uint64_t const e = value >> shift;
                auto const [tree, leaf] = position(value, layer);
                BOOST_CHECK_EQUAL(tree, e >> LAYER_HEIGHTS[layer]);
                BOOST_CHECK_EQUAL(
                    leaf, static_cast<uint32_t>(e & ((uint64_t{1} << LAYER_HEIGHTS[layer]) - 1)));
            }
        }
        BOOST_CHECK_THROW(position(0, HYPERTREE_LAYERS), std::out_of_range);
        BOOST_CHECK_THROW(position(0, size_t{100}), std::out_of_range);
    }

    // digest() must equal the manual Keccak-256 over R||P||root||FRAME||msg and use the
    // specified bit/byte extraction for the FORS indices and hypertree leaf.
    {
        Node R{};
        Node P{};
        Node root{};
        Message msg{};
        auto const rBytes = deterministicBytes(NODE_LEN, 1001);
        auto const pBytes = deterministicBytes(NODE_LEN, 1002);
        auto const rootBytes = deterministicBytes(NODE_LEN, 1003);
        auto const msgBytes = deterministicBytes(MSG_LEN, 1004);
        std::memcpy(R.data(), rBytes.data(), NODE_LEN);
        std::memcpy(P.data(), pBytes.data(), NODE_LEN);
        std::memcpy(root.data(), rootBytes.data(), NODE_LEN);
        std::memcpy(msg.data(), msgBytes.data(), MSG_LEN);

        auto const dig = digest(R, P, root, msg);
        bytes buffer;
        buffer.insert(buffer.end(), R.begin(), R.end());
        buffer.insert(buffer.end(), P.begin(), P.end());
        buffer.insert(buffer.end(), root.begin(), root.end());
        buffer.insert(buffer.end(), FRAME.begin(), FRAME.end());
        buffer.insert(buffer.end(), msg.begin(), msg.end());
        auto const hash = keccak256(asRef(buffer));
        BOOST_REQUIRE_EQUAL(hash.size(), 32);

        constexpr size_t md = (FORS_K * FORS_A + 7) / 8;  // 22 bytes = 176 bits
        for (size_t c = 0; c < FORS_K; ++c)
        {
            uint32_t value = 0;
            for (size_t bit = 0; bit < FORS_A; ++bit)
            {
                size_t const bitIndex = c * FORS_A + bit;
                size_t const byteIndex = bitIndex / 8;
                size_t const bitInByte = 7 - (bitIndex % 8);
                value = (value << 1) | ((hash[byteIndex] >> bitInByte) & 1u);
            }
            BOOST_CHECK_EQUAL(dig.indices[c], value);
            BOOST_CHECK_LT(dig.indices[c], static_cast<uint32_t>(FORS_LEAVES_PER_TREE));
        }
        uint64_t const be =
            (static_cast<uint64_t>(hash[md]) << 24) | (static_cast<uint64_t>(hash[md + 1]) << 16) |
            (static_cast<uint64_t>(hash[md + 2]) << 8) | static_cast<uint64_t>(hash[md + 3]);
        uint64_t const expectedIndex = ((be % (uint64_t{1} << 25)) << 5) | (hash[md + 4] % 32);
        BOOST_CHECK_EQUAL(dig.index, expectedIndex);
        BOOST_CHECK_LT(dig.index, uint64_t{1} << HYPERTREE_TOTAL_HEIGHT);
    }

    // th(): the stack-buffered branch (x <= 40) and the streaming branch (x > 40)
    // must equal Keccak-256(P || adrs || x)[:NODE_LEN].
    {
        Node P{};
        for (size_t i = 0; i < NODE_LEN; ++i)
        {
            P[i] = static_cast<bcos::byte>(i + 1);
        }
        leansphincs::Address adrs{};
        for (size_t i = 0; i < ADDRESS_LEN; ++i)
        {
            adrs[i] = static_cast<bcos::byte>(i + 2);
        }
        for (size_t const xLen :
            {size_t{0}, size_t{1}, size_t{20}, size_t{40}, size_t{41}, size_t{340}, size_t{800}})
        {
            auto const xBytes = deterministicBytes(xLen, static_cast<uint32_t>(xLen + 10));
            bytes input;
            input.insert(input.end(), P.begin(), P.end());
            input.insert(input.end(), adrs.begin(), adrs.end());
            input.insert(input.end(), xBytes.begin(), xBytes.end());
            auto const hash = keccak256(asRef(input));
            Node expected{};
            std::memcpy(expected.data(), hash.data(), NODE_LEN);
            BOOST_CHECK(th(P, adrs, asRef(xBytes)) == expected);
        }
        // th() is domain separated by the address: different address => different node.
        auto const otherAdrs = makeAdrs(1, 0, AdrsType::TREE, 0, 0, 0);
        BOOST_CHECK(th(P, adrs, asRef(P)) != th(P, otherAdrs, asRef(P)));
    }

    // toNode truncates to NODE_LEN and right-pads short inputs with zeros.
    {
        auto const empty = toNode(bytesConstRef());
        Node zeros{};
        BOOST_CHECK(empty == zeros);
        auto const full = deterministicBytes(25, 55);
        auto const nodeFull = toNode(asRef(full));
        BOOST_CHECK(std::equal(nodeFull.begin(), nodeFull.end(), full.begin()));
        bytes const shortBytes{1, 2, 3};
        auto const nodeShort = toNode(asRef(shortBytes));
        BOOST_CHECK_EQUAL(int(nodeShort[0]), 1);
        BOOST_CHECK_EQUAL(int(nodeShort[1]), 2);
        BOOST_CHECK_EQUAL(int(nodeShort[2]), 3);
        BOOST_CHECK_EQUAL(int(nodeShort[3]), 0);
        BOOST_CHECK_EQUAL(int(nodeShort[NODE_LEN - 1]), 0);
        auto const nodeCropped = toNode(asRef(shortBytes).getCroppedData(1, 2));
        BOOST_CHECK_EQUAL(int(nodeCropped[0]), 2);
        BOOST_CHECK_EQUAL(int(nodeCropped[1]), 3);
        BOOST_CHECK_EQUAL(int(nodeCropped[2]), 0);
        auto const nodeCroppedTail = toNode(asRef(shortBytes).getCroppedData(1));
        BOOST_CHECK_EQUAL(int(nodeCroppedTail[0]), 2);
        BOOST_CHECK_EQUAL(int(nodeCroppedTail[1]), 3);
        BOOST_CHECK_EQUAL(int(nodeCroppedTail[2]), 0);
        auto const nodeBeyond = toNode(asRef(shortBytes).getCroppedData(100, 2));
        BOOST_CHECK(nodeBeyond == zeros);
    }

    // toMessage: 32-byte hash expanded to 40-byte message as hash || 0x00 * 8.
    {
        bcos::crypto::HashType hash;
        for (size_t i = 0; i < hash.size(); ++i)
        {
            hash[i] = static_cast<bcos::byte>(i + 1);
        }
        auto const msg = toMessage(hash);
        BOOST_CHECK_EQUAL(msg.size(), MSG_LEN);
        BOOST_CHECK(std::equal(hash.begin(), hash.end(), msg.begin()));
        for (size_t i = 32; i < MSG_LEN; ++i)
        {
            BOOST_CHECK_EQUAL(int(msg[i]), 0);
        }
        bcos::crypto::HashType zeroHash{};
        auto const zeroMsg = toMessage(zeroHash);
        Message zeroMessage{};
        BOOST_CHECK(zeroMsg == zeroMessage);
    }
}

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

BOOST_AUTO_TEST_CASE(testKeyPairCryptoAndCodec)
{
    using namespace bcos::crypto::leansphincs;
    auto& keyPair = sharedKeyPair();
    BOOST_CHECK(keyPair.keyPairType() == KeyPairType::LeanSphincs);
    BOOST_CHECK_EQUAL(keyPair.publicKey()->size(), PUBLIC_KEY_LEN);
    BOOST_CHECK_EQUAL(keyPair.secretKey()->size(), SEED_LEN);
    BOOST_CHECK(keyPair.state() != nullptr);

    LeanSphincsCrypto crypto;
    auto const hash = keccak256Hash(
        bytesConstRef(reinterpret_cast<bcos::byte const*>("hello"), sizeof("hello") - 1));

    // sign with and without the appended public key
    auto const sigWithPub = crypto.sign(keyPair, hash, true);
    BOOST_REQUIRE_EQUAL(sigWithPub.size(), SIGNATURE_WITH_PUB_LEN);
    auto const sigOnly = bytesConstRef(sigWithPub.data(), SIGNATURE_LEN);
    BOOST_CHECK(crypto.verify(*keyPair.publicKey(), hash, sigOnly));

    auto const sigOnlyBytes = crypto.sign(keyPair, hash, false);
    BOOST_REQUIRE_EQUAL(sigOnlyBytes.size(), SIGNATURE_LEN);
    BOOST_CHECK(std::equal(sigOnlyBytes.begin(), sigOnlyBytes.end(), sigWithPub.begin()));
    BOOST_CHECK(crypto.verify(*keyPair.publicKey(), hash, asRef(sigOnlyBytes)));

    // Different hash is rejected.
    auto const otherHash = keccak256Hash(
        bytesConstRef(reinterpret_cast<bcos::byte const*>("other"), sizeof("other") - 1));
    BOOST_CHECK(!crypto.verify(*keyPair.publicKey(), otherHash, asRef(sigOnlyBytes)));

    // tampered signature fails verification
    bytes tampered = sigWithPub;
    tampered[SIGNATURE_LEN / 2] ^= 0xff;
    BOOST_CHECK(
        !crypto.verify(*keyPair.publicKey(), hash, bytesConstRef(tampered.data(), SIGNATURE_LEN)));

    // recover / recoverAddress from sig || pub
    auto const recovered = crypto.recover(hash, asRef(sigWithPub));
    BOOST_CHECK_EQUAL(bytesToHex(recovered.data()), bytesToHex(keyPair.publicKey()->data()));

    auto const hashImpl = std::make_shared<Keccak256>();
    auto const expectedAddr = calculateAddress(*hashImpl, *keyPair.publicKey());
    auto const recoveredAddr = crypto.recoverAddress(*hashImpl, hash, asRef(sigWithPub));
    BOOST_CHECK_EQUAL(bytesToHex(bytesConstRef(recoveredAddr.data(), recoveredAddr.size())),
        bytesToHex(expectedAddr.ref()));

    // precompiled-style input: hash(32) || pub(40) || sig(6772)
    bytes precompiledInput;
    precompiledInput.insert(precompiledInput.end(), hash.begin(), hash.end());
    auto const& pubBytes = keyPair.publicKey()->data();
    precompiledInput.insert(precompiledInput.end(), pubBytes.begin(), pubBytes.end());
    precompiledInput.insert(
        precompiledInput.end(), sigWithPub.begin(), sigWithPub.begin() + SIGNATURE_LEN);
    auto const [ok, addr] = crypto.recoverAddress(*hashImpl, asRef(precompiledInput));
    BOOST_CHECK(ok);
    BOOST_CHECK_EQUAL(
        bytesToHex(bytesConstRef(addr.data(), addr.size())), bytesToHex(expectedAddr.ref()));

    // precompiled edge cases: bad length, tampered signature, tampered hash, empty input.
    {
        auto tamperedInput = precompiledInput;
        tamperedInput[32 + PUBLIC_KEY_LEN + 100] ^= 0x01;
        auto const [okTampered, addrTampered] =
            crypto.recoverAddress(*hashImpl, asRef(tamperedInput));
        BOOST_CHECK(!okTampered);
        BOOST_CHECK(addrTampered.empty());

        auto hashTampered = precompiledInput;
        hashTampered[0] ^= 0x01;
        auto const [okHash, addrHash] = crypto.recoverAddress(*hashImpl, asRef(hashTampered));
        BOOST_CHECK(!okHash);
        BOOST_CHECK(addrHash.empty());

        auto shortInput = precompiledInput;
        shortInput.pop_back();
        BOOST_CHECK(!crypto.recoverAddress(*hashImpl, asRef(shortInput)).first);
        auto longInput = precompiledInput;
        longInput.push_back(0);
        BOOST_CHECK(!crypto.recoverAddress(*hashImpl, asRef(longInput)).first);
        BOOST_CHECK(!crypto.recoverAddress(*hashImpl, bytesConstRef()).first);
    }

    // wrong public key length in verify throws InvalidKey (normalized to false by verify(Public&))
    bytes shortPk(pubBytes.begin(), pubBytes.end() - 1);
    BOOST_CHECK_THROW(
        crypto.verify(bytesConstRef(shortPk.data(), shortPk.size()), hash, sigOnly), InvalidKey);
    bytes longPk = pubBytes;
    longPk.push_back(0);
    BOOST_CHECK_THROW(
        crypto.verify(bytesConstRef(longPk.data(), longPk.size()), hash, sigOnly), InvalidKey);

    // wrong signature length returns false
    BOOST_CHECK(!crypto.verify(*keyPair.publicKey(), hash, bytesConstRef(sigWithPub.data(), 10)));
    BOOST_CHECK(!crypto.verify(*keyPair.publicKey(), hash, bytesConstRef()));

    // recover requires the sig||pub form and rejects an invalid signature
    BOOST_CHECK_THROW(crypto.recover(hash, sigOnly), InvalidSignature);
    BOOST_CHECK_THROW(
        crypto.recover(hash, bytesConstRef(sigWithPub.data(), 100)), InvalidSignature);
    {
        auto badSigWithPub = sigWithPub;
        badSigWithPub[SIGNATURE_LEN / 2] ^= 0x01;
        BOOST_CHECK_THROW(crypto.recover(hash, asRef(badSigWithPub)), InvalidSignature);
        BOOST_CHECK_THROW(
            crypto.recoverAddress(*hashImpl, hash, asRef(badSigWithPub)), InvalidSignature);
    }

    // key pair / secret validation
    {
        SecretPtr const nullSecret;
        BOOST_CHECK_THROW(leanSphincsPriToPub(nullSecret), GenerateKeyPairException);
        BOOST_CHECK_THROW((LeanSphincsKeyPair{nullSecret}), GenerateKeyPairException);
        for (size_t const len : {size_t{0}, size_t{31}, size_t{33}})
        {
            auto const badSecret = std::make_shared<KeyImpl>(bytes(len, 0));
            BOOST_CHECK_THROW(leanSphincsPriToPub(badSecret), GenerateKeyPairException);
            BOOST_CHECK_THROW((LeanSphincsKeyPair{badSecret}), GenerateKeyPairException);
            BOOST_CHECK_THROW(crypto.createKeyPair(badSecret), GenerateKeyPairException);
        }
        auto const derived = keyPair.priToPub(keyPair.secretKey());
        BOOST_REQUIRE(derived != nullptr);
        BOOST_CHECK(derived->data() == keyPair.publicKey()->data());
        auto const derivedDirect = leanSphincsPriToPub(keyPair.secretKey());
        BOOST_REQUIRE(derivedDirect != nullptr);
        BOOST_CHECK(derivedDirect->data() == keyPair.publicKey()->data());
        BOOST_CHECK_THROW(keyPair.priToPub(nullSecret), GenerateKeyPairException);
    }

    // generateKeyPair produces a usable random key.
    {
        auto generated = crypto.generateKeyPair();
        BOOST_REQUIRE(generated != nullptr);
        BOOST_CHECK(generated->keyPairType() == KeyPairType::LeanSphincs);
        BOOST_CHECK_EQUAL(generated->publicKey()->size(), PUBLIC_KEY_LEN);
        BOOST_CHECK_EQUAL(generated->secretKey()->size(), SEED_LEN);
        auto const randomHash = keccak256Hash(
            bytesConstRef(reinterpret_cast<bcos::byte const*>("random"), sizeof("random") - 1));
        auto const randomSig = crypto.sign(*generated, randomHash, false);
        BOOST_CHECK(crypto.verify(*generated->publicKey(), randomHash, asRef(randomSig)));
    }

    // codec roundtrip
    LeanSphincsSignatureData data(bytesConstRef(sigWithPub.data(), SIGNATURE_LEN));
    BOOST_CHECK_EQUAL(data.R().size(), NODE_LEN);
    BOOST_CHECK_EQUAL(data.forsSignature().size(), FORS_SIGNATURE_LEN);
    for (size_t layer = 0; layer < HYPERTREE_LAYERS; ++layer)
    {
        BOOST_CHECK_EQUAL(data.layerSignature(layer).size(), WOTS_SIGNATURE_LEN);
        BOOST_CHECK_EQUAL(data.layerPath(layer).size(), layerPathLen(layer));
    }
    auto const encoded = data.encode();
    BOOST_REQUIRE_EQUAL(encoded->size(), SIGNATURE_LEN);
    BOOST_CHECK(std::equal(encoded->begin(), encoded->end(), sigWithPub.begin()));

    auto const encodedWithPub = data.encodeWithPub(asRef(pubBytes));
    BOOST_REQUIRE_EQUAL(encodedWithPub->size(), SIGNATURE_WITH_PUB_LEN);
    BOOST_CHECK(std::equal(encodedWithPub->begin(), encodedWithPub->end(), sigWithPub.begin()));

    auto const [decodedFromPub, decodedPub] =
        LeanSphincsSignatureData::decodeWithPub(asRef(sigWithPub));
    auto const reencoded = decodedFromPub.encode();
    BOOST_CHECK(std::equal(reencoded->begin(), reencoded->end(), sigWithPub.begin()));
    BOOST_CHECK(decodedPub == pubBytes);

    // decode rejects wrong lengths
    BOOST_CHECK_THROW(
        LeanSphincsSignatureData(bytesConstRef(sigWithPub.data(), 100)), InvalidSignatureData);
    BOOST_CHECK_THROW(
        LeanSphincsSignatureData::decodeWithPub(bytesConstRef(sigWithPub.data(), 100)),
        InvalidSignatureData);
    for (size_t const len : {size_t{0}, size_t{1}, SIGNATURE_LEN - 1, SIGNATURE_LEN + 1})
    {
        bytes const source(len, 0xAB);
        BOOST_CHECK_THROW(LeanSphincsSignatureData(asRef(source)), InvalidSignatureData);
    }
    for (size_t const len : {size_t{0}, SIGNATURE_LEN, SIGNATURE_LEN - 1,
             SIGNATURE_WITH_PUB_LEN - 1, SIGNATURE_WITH_PUB_LEN + 1})
    {
        bytes const source(len, 0xCD);
        BOOST_CHECK_THROW(
            LeanSphincsSignatureData::decodeWithPub(asRef(source)), InvalidSignatureData);
    }

    // encode validation: bad FORS size, bad layer sizes, bad public key size, default object.
    {
        std::array<LeanSphincsSignatureData::Layer, 3> layers;
        for (size_t layer = 0; layer < HYPERTREE_LAYERS; ++layer)
        {
            layers[layer].signature = data.layerSignature(layer);
            layers[layer].path = data.layerPath(layer);
        }
        auto const Rnode = data.R();
        auto const forsCopy = data.forsSignature();

        auto badLayers = layers;
        badLayers[0].signature.resize(WOTS_SIGNATURE_LEN - 1);
        BOOST_CHECK_THROW(
            LeanSphincsSignatureData(Rnode, forsCopy, badLayers).encode(), InvalidSignatureData);
        badLayers = layers;
        badLayers[1].path.resize(layerPathLen(1) + 1);
        BOOST_CHECK_THROW(
            LeanSphincsSignatureData(Rnode, forsCopy, badLayers).encode(), InvalidSignatureData);
        badLayers = layers;
        badLayers[2].signature.clear();
        BOOST_CHECK_THROW(
            LeanSphincsSignatureData(Rnode, forsCopy, badLayers).encode(), InvalidSignatureData);
        BOOST_CHECK_THROW(
            LeanSphincsSignatureData(Rnode, bytes(10, 0), layers).encode(), InvalidSignatureData);
        BOOST_CHECK_THROW(LeanSphincsSignatureData().encode(), InvalidSignatureData);

        BOOST_CHECK_THROW(data.encodeWithPub(bytesConstRef(pubBytes.data(), PUBLIC_KEY_LEN - 1)),
            InvalidSignatureData);
        BOOST_CHECK_THROW(data.encodeWithPub(bytesConstRef()), InvalidSignatureData);
        BOOST_CHECK_THROW(data.layerSignature(3), std::out_of_range);
        BOOST_CHECK_THROW(data.layerPath(3), std::out_of_range);
    }

    // key pair construction: valid seed and invalid profile.
    {
        auto const seed = keyPair.secretKey();
        auto recreated = std::make_unique<LeanSphincsKeyPair>(seed);
        BOOST_CHECK(recreated->keyPairType() == KeyPairType::LeanSphincs);
        BOOST_CHECK_EQUAL(recreated->publicKey()->size(), PUBLIC_KEY_LEN);
        BOOST_CHECK_EQUAL(recreated->secretKey()->size(), SEED_LEN);
        BOOST_CHECK_EQUAL(bytesToHex(recreated->publicKey()->data()), bytesToHex(pubBytes));
        BOOST_CHECK_THROW((LeanSphincsKeyPair{seed, 11}), std::invalid_argument);
    }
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

    // Random 6772-byte signature bytes decode and re-encode losslessly (codec sanity).
    {
        auto const randomSig = deterministicBytes(SIGNATURE_LEN, 4242);
        LeanSphincsSignatureData decodedRandom(asRef(randomSig));
        auto const reencoded = decodedRandom.encode();
        BOOST_CHECK(*reencoded == randomSig);
        auto randomWithPub = randomSig;
        auto const randomPub = deterministicBytes(PUBLIC_KEY_LEN, 77);
        randomWithPub.insert(randomWithPub.end(), randomPub.begin(), randomPub.end());
        auto const [decodedWithPub, decodedPub] =
            LeanSphincsSignatureData::decodeWithPub(asRef(randomWithPub));
        BOOST_CHECK(*decodedWithPub.encode() == randomSig);
        BOOST_CHECK(decodedPub == randomPub);
    }
}
BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
