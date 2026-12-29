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
 * @file LeanSphincsFors.cpp
 */

#include "LeanSphincsFors.h"
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <cstring>
#include <stdexcept>

namespace bcos::crypto::leansphincs
{
namespace
{
constexpr size_t FORS_OPENING_LEN = (FORS_A + 1) * NODE_LEN;
}  // namespace

Node forsSign(Node const& _P, bytesConstRef _S, uint64_t _tree, uint32_t _leaf,
    std::array<uint32_t, FORS_K> const& _indices, bcos::byte* _out)
{
    for (auto const index : _indices)
    {
        if (index >= FORS_LEAVES_PER_TREE)
        {
            throw std::out_of_range("leanSPHINCS forsSign: FORS index out of range");
        }
    }

    std::array<Node, FORS_K> roots{};
    tbb::parallel_for(tbb::blocked_range<size_t>(0, FORS_K, 1), [&](auto const& _range) {
        for (size_t c = _range.begin(); c != _range.end(); ++c)
        {
            uint32_t const index = _indices[c];
            uint32_t const word3Base = static_cast<uint32_t>(c << FORS_A);
            Address const prfAddress = makeAdrs(0, _tree, AdrsType::FORS_PRF, _leaf, 0, word3Base);

            std::array<Node, (size_t{1} << FORS_A)> leaves{};
            secret(_P, _S, prfAddress, reinterpret_cast<bcos::byte*>(leaves.data()),
                FORS_LEAVES_PER_TREE * NODE_LEN);
            Node const chosenSecret = leaves[index];
            for (size_t j = 0; j < FORS_LEAVES_PER_TREE; ++j)
            {
                Address const address = makeAdrs(
                    0, _tree, AdrsType::FORS_TREE, _leaf, 0, word3Base + static_cast<uint32_t>(j));
                leaves[j] = th(_P, address, asRef(leaves[j]));
            }
            bcos::byte* dest = _out + c * FORS_OPENING_LEN;
            std::memcpy(dest, chosenSecret.data(), NODE_LEN);
            roots[c] = buildTreeProof<TreeType::Fors>(leaves.data(), FORS_A, index, dest + NODE_LEN,
                _P, 0, _tree, _leaf, static_cast<uint32_t>(c));
        }
    });

    Address const rootsAddress = makeAdrs(0, _tree, AdrsType::FORS_ROOTS, _leaf);
    return th(_P, rootsAddress,
        bytesConstRef(reinterpret_cast<bcos::byte const*>(roots.data()), sizeof(roots)));
}

std::optional<Node> forsPkFromSig(Node const& _P, uint64_t _tree, uint32_t _leaf,
    std::array<uint32_t, FORS_K> const& _indices, bytesConstRef _sig)
{
    if (_sig.size() != FORS_SIGNATURE_LEN)
    {
        return std::nullopt;
    }
    for (auto const index : _indices)
    {
        if (index >= FORS_LEAVES_PER_TREE)
        {
            return std::nullopt;
        }
    }

    std::array<Node, FORS_K> roots{};
    tbb::parallel_for(tbb::blocked_range<size_t>(0, FORS_K, 2), [&](auto const& _range) {
        for (size_t c = _range.begin(); c != _range.end(); ++c)
        {
            uint32_t const index = _indices[c];
            uint32_t const word3Base = static_cast<uint32_t>(c << FORS_A);
            bytesConstRef const opening =
                _sig.getCroppedData(c * FORS_OPENING_LEN, FORS_OPENING_LEN);
            bytesConstRef const secretBytes = opening.getCroppedData(0, NODE_LEN);
            Address const leafAddress =
                makeAdrs(0, _tree, AdrsType::FORS_TREE, _leaf, 0, word3Base + index);
            Node const leaf = th(_P, leafAddress, secretBytes);
            std::array<Node, FORS_A> siblings{};
            for (size_t z = 0; z < FORS_A; ++z)
            {
                siblings[z] = toNode(opening.getCroppedData((z + 1) * NODE_LEN, NODE_LEN));
            }
            roots[c] = verifyTree<TreeType::Fors>(leaf, index, std::span<Node const>(siblings), _P,
                0, _tree, _leaf, static_cast<uint32_t>(c));
        }
    });

    Address const rootsAddress = makeAdrs(0, _tree, AdrsType::FORS_ROOTS, _leaf);
    return th(_P, rootsAddress,
        bytesConstRef(reinterpret_cast<bcos::byte const*>(roots.data()), sizeof(roots)));
}
}  // namespace bcos::crypto::leansphincs
