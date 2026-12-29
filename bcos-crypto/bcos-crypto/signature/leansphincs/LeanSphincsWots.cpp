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
 * @file LeanSphincsWots.cpp
 */

#include "LeanSphincsWots.h"
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <cstring>
#include <stdexcept>

namespace bcos::crypto::leansphincs
{
namespace
{
using WotsDigits = std::array<uint32_t, WOTS_V>;
constexpr size_t WOTS_ENCODING_LEN = NODE_LEN + ADDRESS_LEN + NODE_LEN + WOTS_COUNTER_LEN;

WotsDigits digitsFromEncoding(std::array<bcos::byte, WOTS_ENCODING_LEN> const& _encoding)
{
    LeanSphincsHasher hasher(HashAlgorithm::Keccak256);
    hasher.update(_encoding.data(), _encoding.size());
    std::array<bcos::byte, 32> digest{};
    hasher.finalize(digest.data(), digest.size());
    Node const hash = *reinterpret_cast<Node const*>(digest.data());

    WotsDigits digits{};
    for (size_t i = 0; i < WOTS_V; ++i)
    {
        bcos::byte const nibble = (i % 2 == 0) ? (hash[i / 2] >> 4) : (hash[i / 2] & 0x0f);
        digits[i] = static_cast<uint32_t>(nibble);
    }
    return digits;
}

void incrementBeCounter(bcos::byte* _counter)
{
    for (size_t i = WOTS_COUNTER_LEN; i > 0; --i)
    {
        if (++_counter[i - 1] != 0)
        {
            return;
        }
    }
}

Node wotsChain(Node const& _P, uint8_t _layer, uint64_t _tree, uint32_t _leaf, uint32_t _i,
    Node _value, uint32_t _start, uint32_t _end)
{
    for (uint32_t j = _start; j < _end; ++j)
    {
        Address const address = makeAdrs(_layer, _tree, AdrsType::CHAIN, _leaf, _i, j);
        _value = th(_P, address, asRef(_value));
    }
    return _value;
}
}  // namespace

Node wotsPublicKey(Node const& _P, bytesConstRef _S, uint8_t _layer, uint64_t _tree, uint32_t _leaf)
{
    Address const prfAddress = makeAdrs(_layer, _tree, AdrsType::WOTS_PRF, _leaf);
    auto const starts = secret<WOTS_V>(_P, _S, prfAddress);

    std::array<Node, WOTS_V> ends{};
    tbb::parallel_for(tbb::blocked_range<size_t>(0, WOTS_V, 4), [&](auto const& _range) {
        for (size_t i = _range.begin(); i != _range.end(); ++i)
        {
            ends[i] = wotsChain(
                _P, _layer, _tree, _leaf, static_cast<uint32_t>(i), starts[i], 0, WOTS_W - 1);
        }
    });

    Address const pkAddress = makeAdrs(_layer, _tree, AdrsType::WOTS_PK, _leaf);
    return th(_P, pkAddress,
        bytesConstRef(reinterpret_cast<bcos::byte const*>(ends.data()), sizeof(ends)));
}

bool wotsSign(Node const& _P, bytesConstRef _S, uint8_t _layer, uint64_t _tree, uint32_t _leaf,
    Node const& _M, bcos::byte* _out)
{
    std::array<bcos::byte, WOTS_ENCODING_LEN> encoding{};
    Address const encodingAddress = makeAdrs(_layer, _tree, AdrsType::ENCODING, _leaf);
    std::memcpy(encoding.data(), _P.data(), NODE_LEN);
    std::memcpy(encoding.data() + NODE_LEN, encodingAddress.data(), ADDRESS_LEN);
    std::memcpy(encoding.data() + NODE_LEN + ADDRESS_LEN, _M.data(), NODE_LEN);

    WotsDigits digits{};
    bool found = false;
    for (uint64_t attempt = 0; attempt < ATTEMPTS; ++attempt)
    {
        digits = digitsFromEncoding(encoding);
        uint32_t sum = 0;
        for (auto const digit : digits)
        {
            sum += digit;
        }
        if (sum == WOTS_T)
        {
            found = true;
            break;
        }
        incrementBeCounter(encoding.data() + NODE_LEN + ADDRESS_LEN + NODE_LEN);
    }
    if (!found)
    {
        return false;
    }

    Address const prfAddress = makeAdrs(_layer, _tree, AdrsType::WOTS_PRF, _leaf);
    auto const starts = secret<WOTS_V>(_P, _S, prfAddress);

    std::memcpy(_out, encoding.data() + NODE_LEN + ADDRESS_LEN + NODE_LEN, WOTS_COUNTER_LEN);
    tbb::parallel_for(tbb::blocked_range<size_t>(0, WOTS_V, 4), [&](auto const& _range) {
        for (size_t i = _range.begin(); i != _range.end(); ++i)
        {
            Node const value = wotsChain(
                _P, _layer, _tree, _leaf, static_cast<uint32_t>(i), starts[i], 0, digits[i]);
            std::memcpy(_out + WOTS_COUNTER_LEN + i * NODE_LEN, value.data(), NODE_LEN);
        }
    });
    return true;
}

std::optional<Node> wotsPkFromSig(Node const& _P, uint8_t _layer, uint64_t _tree, uint32_t _leaf,
    Node const& _M, bytesConstRef _sig)
{
    if (_sig.size() != WOTS_SIGNATURE_LEN)
    {
        return std::nullopt;
    }
    std::array<bcos::byte, WOTS_ENCODING_LEN> encoding{};
    Address const encodingAddress = makeAdrs(_layer, _tree, AdrsType::ENCODING, _leaf);
    std::memcpy(encoding.data(), _P.data(), NODE_LEN);
    std::memcpy(encoding.data() + NODE_LEN, encodingAddress.data(), ADDRESS_LEN);
    std::memcpy(encoding.data() + NODE_LEN + ADDRESS_LEN, _M.data(), NODE_LEN);
    std::memcpy(encoding.data() + NODE_LEN + ADDRESS_LEN + NODE_LEN, _sig.data(), WOTS_COUNTER_LEN);
    auto const digits = digitsFromEncoding(encoding);
    uint32_t sum = 0;
    for (auto const digit : digits)
    {
        sum += digit;
    }
    if (sum != WOTS_T)
    {
        return std::nullopt;
    }

    std::array<Node, WOTS_V> ends{};
    tbb::parallel_for(tbb::blocked_range<size_t>(0, WOTS_V, 4), [&](auto const& _range) {
        for (size_t i = _range.begin(); i != _range.end(); ++i)
        {
            Node value{};
            std::memcpy(value.data(), _sig.data() + WOTS_COUNTER_LEN + i * NODE_LEN, NODE_LEN);
            ends[i] = wotsChain(
                _P, _layer, _tree, _leaf, static_cast<uint32_t>(i), value, digits[i], WOTS_W - 1);
        }
    });
    Address const pkAddress = makeAdrs(_layer, _tree, AdrsType::WOTS_PK, _leaf);
    return th(_P, pkAddress,
        bytesConstRef(reinterpret_cast<bcos::byte const*>(ends.data()), sizeof(ends)));
}
}  // namespace bcos::crypto::leansphincs
