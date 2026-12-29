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
 * @file LeanSphincsParams.h
 */

#pragma once

#include <bcos-crypto/interfaces/crypto/CommonType.h>
#include <bcos-utilities/Common.h>
#include <array>
#include <cstdint>
#include <string_view>

namespace bcos::crypto::leansphincs
{
inline constexpr size_t NODE_LEN = 20;
inline constexpr size_t ADDRESS_LEN = 22;

inline constexpr size_t HYPERTREE_LAYERS = 3;
inline constexpr std::array<size_t, HYPERTREE_LAYERS> LAYER_HEIGHTS = {5, 5, 20};
inline constexpr size_t HYPERTREE_TOTAL_HEIGHT = 30;

inline constexpr size_t FORS_K = 17;
inline constexpr size_t FORS_A = 10;
inline constexpr size_t FORS_LEAVES_PER_TREE = 1u << FORS_A;

inline constexpr size_t WOTS_V = 40;
inline constexpr size_t WOTS_W = 16;
inline constexpr uint32_t WOTS_T = 375;
inline constexpr size_t WOTS_COUNTER_LEN = 4;

inline constexpr size_t MSG_LEN = 40;
inline constexpr size_t SEED_LEN = 32;
inline constexpr size_t PUBLIC_KEY_LEN = 40;
inline constexpr size_t PRF_LEN = 32;
inline constexpr size_t SECRET_KEY_LEN = SEED_LEN;

inline constexpr uint64_t ATTEMPTS = (uint64_t{1} << 32);

inline constexpr uint8_t PROFILE_STANDARD_B = 10;
inline constexpr uint8_t PROFILE_AUTOMATED_B = 20;
inline constexpr size_t PROFILE_STANDARD_HIGH_TREE_NODES =
    (size_t{1} << (PROFILE_STANDARD_B + 1)) - 1;

inline constexpr std::string_view TAG = "leanSPHINCS";
inline constexpr std::string_view CONTEXT = "leanSPHINCS:160-v1";
inline constexpr size_t FRAME_LEN = 2 + 18;

enum class AdrsType : uint8_t
{
    CHAIN = 0,
    WOTS_PK = 1,
    TREE = 2,
    FORS_TREE = 3,
    FORS_ROOTS = 4,
    WOTS_PRF = 5,
    FORS_PRF = 6,
    ENCODING = 7,
    SURROGATE = 8,
    KEYS = 9,
};

inline constexpr size_t FORS_SIGNATURE_LEN = FORS_K * (FORS_A + 1) * NODE_LEN;
inline constexpr size_t WOTS_CHAINS_LEN = WOTS_V * NODE_LEN;
inline constexpr size_t WOTS_SIGNATURE_LEN = WOTS_COUNTER_LEN + WOTS_CHAINS_LEN;

inline constexpr size_t layerPathLen(size_t _layer)
{
    return LAYER_HEIGHTS[_layer] * NODE_LEN;
}

inline constexpr size_t layerSignatureLen(size_t _layer)
{
    return WOTS_SIGNATURE_LEN + layerPathLen(_layer);
}

inline constexpr size_t LAYER0_SIGNATURE_LEN = layerSignatureLen(0);
inline constexpr size_t LAYER1_SIGNATURE_LEN = layerSignatureLen(1);
inline constexpr size_t LAYER2_SIGNATURE_LEN = layerSignatureLen(2);

inline constexpr size_t FORS_SIGNATURE_OFFSET = NODE_LEN;

inline constexpr size_t layerSignatureOffset(size_t _layer)
{
    size_t offset = NODE_LEN + FORS_SIGNATURE_LEN;
    for (size_t i = 0; i < _layer; ++i)
    {
        offset += layerSignatureLen(i);
    }
    return offset;
}

inline constexpr size_t layerPathOffset(size_t _layer)
{
    return layerSignatureOffset(_layer) + WOTS_SIGNATURE_LEN;
}

inline constexpr size_t SIGNATURE_LEN = NODE_LEN + FORS_SIGNATURE_LEN + LAYER0_SIGNATURE_LEN +
                                        LAYER1_SIGNATURE_LEN + LAYER2_SIGNATURE_LEN;
inline constexpr size_t SIGNATURE_WITH_PUB_LEN = SIGNATURE_LEN + PUBLIC_KEY_LEN;

using Node = std::array<bcos::byte, NODE_LEN>;
using Address = std::array<bcos::byte, ADDRESS_LEN>;
using Message = std::array<bcos::byte, MSG_LEN>;
using Prf = std::array<bcos::byte, PRF_LEN>;
using PublicKey = std::array<bcos::byte, PUBLIC_KEY_LEN>;
using Seed = std::array<bcos::byte, SEED_LEN>;
using WotsSignatureBytes = std::array<bcos::byte, WOTS_SIGNATURE_LEN>;
using ForsSignatureBytes = std::array<bcos::byte, FORS_SIGNATURE_LEN>;
using SignatureBytes = std::array<bcos::byte, SIGNATURE_LEN>;
using LayerPath = std::array<Node, LAYER_HEIGHTS[2]>;

namespace detail
{
constexpr std::array<bcos::byte, FRAME_LEN> makeFrame()
{
    std::array<bcos::byte, FRAME_LEN> frame{};
    frame[0] = 0x00;
    frame[1] = 0x12;
    for (size_t i = 0; i < CONTEXT.size(); ++i)
    {
        frame[2 + i] = static_cast<bcos::byte>(CONTEXT[i]);
    }
    return frame;
}
}  // namespace detail

inline constexpr auto FRAME = detail::makeFrame();

inline Message toMessage(bcos::crypto::HashType const& _hash)
{
    Message msg{};
    for (size_t i = 0; i < 32; ++i)
    {
        msg[i] = _hash[i];
    }
    return msg;
}
}  // namespace bcos::crypto::leansphincs
