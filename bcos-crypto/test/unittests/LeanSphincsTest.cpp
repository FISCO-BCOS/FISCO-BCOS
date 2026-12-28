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
 * @brief Unit tests for leanSPHINCS params, hash and common primitives.
 */

#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsCommon.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsHash.h>
#include <bcos-utilities/DataConvertUtility.h>
#include <bcos-utilities/testutils/TestPromptFixture.h>
#include <openssl/evp.h>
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

std::string bytesToHex(bytesConstRef _data)
{
    return toHex(_data);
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

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
