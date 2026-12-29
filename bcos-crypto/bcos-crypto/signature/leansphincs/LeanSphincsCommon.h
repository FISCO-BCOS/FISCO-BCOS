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
 * @file LeanSphincsCommon.h
 */

#pragma once

#include "LeanSphincsHash.h"
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>

namespace bcos::crypto::leansphincs
{
inline Address makeAdrs(uint8_t _layer, uint64_t _tree, AdrsType _type, uint32_t _keypair = 0,
    uint32_t _word2 = 0, uint32_t _word3 = 0)
{
    Address address{};
    address[0] = _layer;
    for (size_t i = 0; i < 8; ++i)
    {
        address[1 + i] = static_cast<bcos::byte>((_tree >> (8 * (7 - i))) & 0xff);
    }
    address[9] = static_cast<bcos::byte>(_type);
    uint32_t const words[3] = {_keypair, _word2, _word3};
    for (size_t w = 0; w < 3; ++w)
    {
        for (size_t i = 0; i < 4; ++i)
        {
            address[10 + w * 4 + i] = static_cast<bcos::byte>((words[w] >> (8 * (3 - i))) & 0xff);
        }
    }
    return address;
}

inline Node th(Node const& _P, Address const& _address, bytesConstRef _x)
{
    LeanSphincsHasher hasher(HashAlgorithm::Keccak256);
    if (_x.size() <= NODE_LEN * 2)
    {
        std::array<bcos::byte, NODE_LEN + ADDRESS_LEN + NODE_LEN * 2> input{};
        size_t offset = 0;
        std::memcpy(input.data() + offset, _P.data(), _P.size());
        offset += _P.size();
        std::memcpy(input.data() + offset, _address.data(), _address.size());
        offset += _address.size();
        if (_x.size() > 0)
        {
            std::memcpy(input.data() + offset, _x.data(), _x.size());
            offset += _x.size();
        }
        hasher.update(input.data(), offset);
    }
    else
    {
        hasher.update(_P.data(), _P.size());
        hasher.update(_address.data(), _address.size());
        hasher.update(_x);
    }
    std::array<bcos::byte, 32> digest{};
    hasher.finalize(digest.data(), digest.size());
    return *reinterpret_cast<Node const*>(digest.data());
}

struct DigestResult
{
    uint64_t index{0};
    std::array<uint32_t, FORS_K> indices{};
};

inline DigestResult digest(Node const& _R, Node const& _P, Node const& _root, Message const& _msg)
{
    std::array<bcos::byte, NODE_LEN * 3 + FRAME_LEN + MSG_LEN> buffer{};
    size_t offset = 0;
    std::memcpy(buffer.data() + offset, _R.data(), NODE_LEN);
    offset += NODE_LEN;
    std::memcpy(buffer.data() + offset, _P.data(), NODE_LEN);
    offset += NODE_LEN;
    std::memcpy(buffer.data() + offset, _root.data(), NODE_LEN);
    offset += NODE_LEN;
    std::memcpy(buffer.data() + offset, FRAME.data(), FRAME_LEN);
    offset += FRAME_LEN;
    std::memcpy(buffer.data() + offset, _msg.data(), MSG_LEN);

    std::array<bcos::byte, 32> hash{};
    LeanSphincsHasher hasher(HashAlgorithm::Keccak256);
    hasher.update(buffer.data(), buffer.size());
    hasher.finalize(hash.data(), hash.size());

    DigestResult result{};
    constexpr size_t md = (FORS_K * FORS_A + 7) / 8;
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
        result.indices[c] = value;
    }

    uint64_t const be =
        (static_cast<uint64_t>(hash[md]) << 24) | (static_cast<uint64_t>(hash[md + 1]) << 16) |
        (static_cast<uint64_t>(hash[md + 2]) << 8) | static_cast<uint64_t>(hash[md + 3]);
    uint64_t const low25 = be % (uint64_t{1} << 25);
    uint64_t const tail = hash[md + 4] % 32;
    result.index = (low25 << 5) | tail;
    return result;
}

inline void secret(
    Node const& _P, bytesConstRef _S, Address const& _address, bcos::byte* _out, size_t _outLen)
{
    LeanSphincsHasher hasher(HashAlgorithm::Shake256);
    hasher.update(_P.data(), _P.size());
    hasher.update(_address.data(), _address.size());
    hasher.update(_S);
    hasher.finalize(_out, _outLen);
}

inline void secret(std::string_view _tag, uint8_t _profileB, Address const& _keysAddress,
    bytesConstRef _S, bcos::byte* _out, size_t _outLen)
{
    std::array<bcos::byte, NODE_LEN - 12> zeros{};
    bcos::byte const profile = static_cast<bcos::byte>(_profileB);
    LeanSphincsHasher hasher(HashAlgorithm::Shake256);
    hasher.update(reinterpret_cast<bcos::byte const*>(_tag.data()), _tag.size());
    hasher.update(zeros.data(), zeros.size());
    hasher.update(&profile, 1);
    hasher.update(_keysAddress.data(), _keysAddress.size());
    hasher.update(_S);
    hasher.finalize(_out, _outLen);
}

template <size_t Count>
std::array<Node, Count> secret(Node const& _P, bytesConstRef _S, Address const& _address)
{
    std::array<Node, Count> result{};
    secret(_P, _S, _address, reinterpret_cast<bcos::byte*>(result.data()), Count * NODE_LEN);
    return result;
}

inline std::pair<uint64_t, uint32_t> position(uint64_t _index, size_t _layer)
{
    if (_layer >= HYPERTREE_LAYERS)
    {
        throw std::out_of_range("leanSPHINCS position: layer out of range");
    }
    uint64_t shift = 0;
    for (size_t i = 0; i < _layer; ++i)
    {
        shift += LAYER_HEIGHTS[i];
    }
    uint64_t const e = _index >> shift;
    uint64_t const height = LAYER_HEIGHTS[_layer];
    uint64_t const tree = e >> height;
    uint64_t const leafMask = (uint64_t{1} << height) - 1;
    return {tree, static_cast<uint32_t>(e & leafMask)};
}

inline Node toNode(bytesConstRef _data)
{
    Node node{};
    auto const n = std::min(_data.size(), NODE_LEN);
    for (size_t i = 0; i < n; ++i)
    {
        node[i] = _data[i];
    }
    return node;
}

inline bytesConstRef asRef(Node const& _node)
{
    return bytesConstRef(_node.data(), _node.size());
}

inline bytesConstRef asRef(bytes const& _data)
{
    return bytesConstRef(_data.data(), _data.size());
}

enum class TreeType
{
    HyperTree,
    Fors,
};

namespace detail
{
inline Node treeNodeHash(
    Node const& _P, Address const& _baseAdrs, uint32_t _z, uint32_t _word3, bytesConstRef _input)
{
    Address address = _baseAdrs;
    for (size_t i = 0; i < 4; ++i)
    {
        address[14 + i] = static_cast<bcos::byte>((_z >> (8 * (3 - i))) & 0xff);
        address[18 + i] = static_cast<bcos::byte>((_word3 >> (8 * (3 - i))) & 0xff);
    }
    return th(_P, address, _input);
}

template <class Fn>
inline void buildLevel(size_t _count, bool _parallel, Fn&& _compute)
{
    if (_parallel && _count >= 64)
    {
        tbb::parallel_for(tbb::blocked_range<size_t>(0, _count, 32), [&](auto const& _range) {
            for (size_t i = _range.begin(); i != _range.end(); ++i)
            {
                _compute(i);
            }
        });
    }
    else
    {
        for (size_t i = 0; i < _count; ++i)
        {
            _compute(i);
        }
    }
}
}  // namespace detail

template <TreeType T>
Node buildTree(Node* _nodes, size_t _height, Node const& _P, uint8_t _layer, uint64_t _tree)
{
    Address baseAdrs{};
    uint32_t word3Base = 0;
    if constexpr (T == TreeType::HyperTree)
    {
        baseAdrs = makeAdrs(_layer, _tree, AdrsType::TREE);
    }
    else
    {
        static_assert(T == TreeType::HyperTree, "buildTree supports HyperTree only");
    }
    for (size_t z = 1; z <= _height; ++z)
    {
        size_t const prevOffset = (size_t{1} << (_height + 1)) - (size_t{1} << (_height + 2 - z));
        size_t const curOffset = (size_t{1} << (_height + 1)) - (size_t{1} << (_height + 1 - z));
        size_t const count = size_t{1} << (_height - z);
        Node* const low = _nodes + prevOffset;
        Node* const next = _nodes + curOffset;
        detail::buildLevel(count, true, [&](size_t i) {
            next[i] = detail::treeNodeHash(_P, baseAdrs, static_cast<uint32_t>(z),
                static_cast<uint32_t>((word3Base >> z) + i),
                bytesConstRef(low[2 * i].data(), NODE_LEN * 2));
        });
    }
    return _nodes[(size_t{1} << (_height + 1)) - 2];
}

template <TreeType T>
Node buildTreeProof(Node* _leaves, size_t _height, size_t _index, bcos::byte* _out, Node const& _P,
    uint8_t _layer, uint64_t _tree, uint32_t _leaf = 0, uint32_t _forsTree = 0)
{
    if (_height > FORS_A)
    {
        throw std::invalid_argument("leanSPHINCS buildTreeProof: height too large");
    }
    Address baseAdrs{};
    uint32_t word3Base = 0;
    if constexpr (T == TreeType::HyperTree)
    {
        baseAdrs = makeAdrs(_layer, _tree, AdrsType::TREE);
    }
    else
    {
        baseAdrs = makeAdrs(0, _tree, AdrsType::FORS_TREE, _leaf);
        word3Base = _forsTree << FORS_A;
    }
    std::array<Node, (size_t{1} << (FORS_A - 1))> buffer{};
    Node* low = _leaves;
    Node* next = buffer.data();
    size_t count = size_t{1} << _height;
    for (size_t z = 0; z < _height; ++z)
    {
        std::memcpy(_out + z * NODE_LEN, low[(_index >> z) ^ 1].data(), NODE_LEN);
        size_t const nextCount = count / 2;
        detail::buildLevel(nextCount, T == TreeType::HyperTree, [&](size_t i) {
            next[i] = detail::treeNodeHash(_P, baseAdrs, static_cast<uint32_t>(z + 1),
                static_cast<uint32_t>((word3Base >> (z + 1)) + i),
                bytesConstRef(low[2 * i].data(), NODE_LEN * 2));
        });
        count = nextCount;
        std::swap(low, next);
    }
    return low[0];
}

template <TreeType T>
Node verifyTree(Node _value, uint64_t _index, std::span<Node const> _path, Node const& _P,
    uint8_t _layer, uint64_t _tree, uint32_t _leaf = 0, uint32_t _forsTree = 0)
{
    Address baseAdrs{};
    uint32_t word3Base = 0;
    if constexpr (T == TreeType::HyperTree)
    {
        baseAdrs = makeAdrs(_layer, _tree, AdrsType::TREE);
    }
    else
    {
        baseAdrs = makeAdrs(0, _tree, AdrsType::FORS_TREE, _leaf);
        word3Base = _forsTree << FORS_A;
    }
    for (size_t z = 1; z <= _path.size(); ++z)
    {
        Node const& sibling = _path[z - 1];
        std::array<bcos::byte, NODE_LEN * 2> pair{};
        bool const currentIsRight = ((_index >> (z - 1)) & 1u) != 0;
        if (currentIsRight)
        {
            std::memcpy(pair.data(), sibling.data(), NODE_LEN);
            std::memcpy(pair.data() + NODE_LEN, _value.data(), NODE_LEN);
        }
        else
        {
            std::memcpy(pair.data(), _value.data(), NODE_LEN);
            std::memcpy(pair.data() + NODE_LEN, sibling.data(), NODE_LEN);
        }
        _value = detail::treeNodeHash(_P, baseAdrs, static_cast<uint32_t>(z),
            static_cast<uint32_t>((word3Base >> z) + (_index >> z)),
            bytesConstRef(pair.data(), pair.size()));
    }
    return _value;
}
}  // namespace bcos::crypto::leansphincs
