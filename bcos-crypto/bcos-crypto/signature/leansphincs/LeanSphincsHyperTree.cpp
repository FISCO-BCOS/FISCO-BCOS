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
 * @file LeanSphincsHyperTree.cpp
 */

#include "LeanSphincsHyperTree.h"
#include <tbb/blocked_range.h>
#include <tbb/parallel_for.h>
#include <array>
#include <cstring>
#include <stdexcept>

namespace bcos::crypto::leansphincs
{
SignerState keygen(bytesConstRef _S, uint8_t _profileB)
{
    if (_S.size() != SEED_LEN)
    {
        throw std::invalid_argument("leanSPHINCS keygen: seed must be 32 bytes");
    }
    if (_profileB != PROFILE_STANDARD_B)
    {
        throw std::invalid_argument("leanSPHINCS keygen: unsupported signing profile");
    }

    std::array<bcos::byte, NODE_LEN + PRF_LEN> derived{};
    secret(TAG, _profileB, makeAdrs(0, 0, AdrsType::KEYS), _S, derived.data(), derived.size());

    SignerState state;
    state.S = _S.toBytes();
    std::memcpy(state.P.data(), derived.data(), NODE_LEN);
    std::memcpy(state.prf.data(), derived.data() + NODE_LEN, PRF_LEN);
    state.profileB = _profileB;

    size_t const keptLeaves = size_t{1} << _profileB;
    tbb::parallel_for(tbb::blocked_range<size_t>(0, keptLeaves, 32), [&](auto const& _range) {
        for (size_t j = _range.begin(); j != _range.end(); ++j)
        {
            state.highTree[j] = wotsPublicKey(state.P, _S, 2, 0, static_cast<uint32_t>(j));
        }
    });
    Node root = buildTree<TreeType::HyperTree>(state.highTree.data(), _profileB, state.P, 2, 0);

    if (_profileB < LAYER_HEIGHTS[2])
    {
        state.surrogateCount = LAYER_HEIGHTS[2] - _profileB;
        secret(state.P, _S, makeAdrs(2, 0, AdrsType::SURROGATE),
            reinterpret_cast<bcos::byte*>(state.surrogates.data()),
            state.surrogateCount * NODE_LEN);
    }

    for (size_t z = _profileB + 1; z <= LAYER_HEIGHTS[2]; ++z)
    {
        Node const& surrogate = state.surrogates[z - _profileB - 1];
        std::array<bcos::byte, NODE_LEN * 2> pair{};
        std::memcpy(pair.data(), root.data(), NODE_LEN);
        std::memcpy(pair.data() + NODE_LEN, surrogate.data(), NODE_LEN);
        root = th(state.P, makeAdrs(2, 0, AdrsType::TREE, 0, static_cast<uint32_t>(z), 0),
            bytesConstRef(pair.data(), pair.size()));
    }
    state.root = root;
    return state;
}

std::optional<bytes> sign(SignerState const& _state, Message const& _msg)
{
    bytesConstRef const seedRef(_state.S.data(), _state.S.size());

    std::array<bcos::byte, PRF_LEN + NODE_LEN + FRAME_LEN + MSG_LEN> r0Input{};
    size_t r0Offset = 0;
    std::memcpy(r0Input.data() + r0Offset, _state.prf.data(), PRF_LEN);
    r0Offset += PRF_LEN;
    std::memcpy(r0Input.data() + r0Offset, _state.P.data(), NODE_LEN);
    r0Offset += NODE_LEN;
    std::memcpy(r0Input.data() + r0Offset, FRAME.data(), FRAME_LEN);
    r0Offset += FRAME_LEN;
    std::memcpy(r0Input.data() + r0Offset, _msg.data(), MSG_LEN);

    std::array<bcos::byte, 32> r0Digest{};
    {
        LeanSphincsHasher hasher(HashAlgorithm::Keccak256);
        hasher.update(r0Input.data(), r0Input.size());
        hasher.finalize(r0Digest.data(), r0Digest.size());
    }
    Node R = *reinterpret_cast<Node const*>(r0Digest.data());

    // The randomizer search must stay sequential: the first match is part of the signature.
    DigestResult dig{};
    bool selected = false;
    for (uint64_t attempt = 0; attempt < ATTEMPTS; ++attempt)
    {
        dig = digest(R, _state.P, _state.root, _msg);
        auto const [topTree, topLeaf] = position(dig.index, 2);
        (void)topTree;
        if (topLeaf < (uint32_t{1} << _state.profileB))
        {
            selected = true;
            break;
        }
        for (size_t i = R.size(); i > 0; --i)
        {
            auto& byte = R[i - 1];
            if (++byte != 0)
            {
                break;
            }
        }
    }
    if (!selected)
    {
        return std::nullopt;
    }

    bytes sig(SIGNATURE_LEN, 0);
    std::memcpy(sig.data(), R.data(), NODE_LEN);
    auto const [forsTree, forsLeaf] = position(dig.index, 0);
    Node M = forsSign(
        _state.P, seedRef, forsTree, forsLeaf, dig.indices, sig.data() + FORS_SIGNATURE_OFFSET);
    for (size_t layer = 0; layer < HYPERTREE_LAYERS; ++layer)
    {
        auto const [tree, leaf] = position(dig.index, layer);
        if (!wotsSign(_state.P, seedRef, static_cast<uint8_t>(layer), tree, leaf, M,
                sig.data() + layerSignatureOffset(layer)))
        {
            return std::nullopt;
        }

        if (layer + 1 < HYPERTREE_LAYERS)
        {
            static_assert(LAYER_HEIGHTS[0] == LAYER_HEIGHTS[1],
                "lower hypertree layers must share a fixed height for the fixed buffer");
            constexpr size_t kLowerHeight = LAYER_HEIGHTS[0];
            std::array<Node, (size_t{1} << kLowerHeight)> leaves{};
            size_t const count = size_t{1} << kLowerHeight;
            tbb::parallel_for(tbb::blocked_range<size_t>(0, count, 1), [&](auto const& _range) {
                for (size_t j = _range.begin(); j != _range.end(); ++j)
                {
                    leaves[j] = wotsPublicKey(_state.P, seedRef, static_cast<uint8_t>(layer), tree,
                        static_cast<uint32_t>(j));
                }
            });
            M = buildTreeProof<TreeType::HyperTree>(leaves.data(), kLowerHeight, leaf,
                sig.data() + layerPathOffset(layer), _state.P, static_cast<uint8_t>(layer), tree);
        }
        else
        {
            size_t const pathOffset = layerPathOffset(layer);
            for (size_t z = 0; z < _state.profileB; ++z)
            {
                size_t const levelOffset =
                    (size_t{1} << (_state.profileB + 1)) - (size_t{1} << (_state.profileB + 1 - z));
                auto const& sibling = _state.highTree[levelOffset + ((leaf >> z) ^ 1)];
                std::memcpy(sig.data() + pathOffset + z * NODE_LEN, sibling.data(), NODE_LEN);
            }
            for (size_t z = 0; z < _state.surrogateCount; ++z)
            {
                std::memcpy(sig.data() + pathOffset + (_state.profileB + z) * NODE_LEN,
                    _state.surrogates[z].data(), NODE_LEN);
            }
        }
    }
    return sig;
}

bool verify(bytesConstRef _pk, Message const& _msg, bytesConstRef _sig)
{
    if (_pk.size() != PUBLIC_KEY_LEN || _sig.size() != SIGNATURE_LEN)
    {
        return false;
    }
    Node const P = toNode(_pk.getCroppedData(0, NODE_LEN));
    Node const root = toNode(_pk.getCroppedData(NODE_LEN, NODE_LEN));
    Node const R = toNode(_sig.getCroppedData(0, NODE_LEN));
    auto const dig = digest(R, P, root, _msg);

    size_t const forsOffset = NODE_LEN;
    auto const [forsTree, forsLeaf] = position(dig.index, 0);
    auto const forsPk = forsPkFromSig(
        P, forsTree, forsLeaf, dig.indices, _sig.getCroppedData(forsOffset, FORS_SIGNATURE_LEN));
    if (!forsPk)
    {
        return false;
    }
    Node M = *forsPk;

    size_t offset = NODE_LEN + FORS_SIGNATURE_LEN;
    std::array<Node, LAYER_HEIGHTS[2]> pathNodes{};
    for (size_t layer = 0; layer < HYPERTREE_LAYERS; ++layer)
    {
        auto const [tree, leaf] = position(dig.index, layer);
        auto const wotsPk = wotsPkFromSig(P, static_cast<uint8_t>(layer), tree, leaf, M,
            _sig.getCroppedData(offset, WOTS_SIGNATURE_LEN));
        if (!wotsPk)
        {
            return false;
        }
        offset += WOTS_SIGNATURE_LEN;

        size_t const height = LAYER_HEIGHTS[layer];
        auto const pathBytes = _sig.getCroppedData(offset, height * NODE_LEN);
        for (size_t z = 0; z < height; ++z)
        {
            pathNodes[z] = toNode(pathBytes.getCroppedData(z * NODE_LEN, NODE_LEN));
        }
        offset += height * NODE_LEN;

        M = verifyTree<TreeType::HyperTree>(*wotsPk, leaf,
            std::span<Node const>(pathNodes.data(), height), P, static_cast<uint8_t>(layer), tree);
    }
    return M == root;
}
}  // namespace bcos::crypto::leansphincs
