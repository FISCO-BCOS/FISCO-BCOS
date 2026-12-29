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
 * @file LeanSphincsHyperTree.h
 */

#pragma once

#include "LeanSphincsCommon.h"
#include "LeanSphincsFors.h"
#include "LeanSphincsWots.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace bcos::crypto::leansphincs
{
struct SignerState
{
    bytes S;
    Node P{};
    Prf prf{};
    Node root{};
    uint8_t profileB{PROFILE_STANDARD_B};
    std::array<Node, PROFILE_STANDARD_HIGH_TREE_NODES> highTree{};
    std::array<Node, LAYER_HEIGHTS[2]> surrogates{};
    size_t surrogateCount{0};

    std::size_t estimatedSize() const
    {
        size_t nodes = surrogateCount + highTree.size();
        return nodes * NODE_LEN + S.size() + 2 * NODE_LEN + PRF_LEN;
    }
};

SignerState keygen(bytesConstRef _S, uint8_t _profileB = PROFILE_STANDARD_B);

std::optional<bytes> sign(SignerState const& _state, Message const& _msg);

bool verify(bytesConstRef _pk, Message const& _msg, bytesConstRef _sig);
}  // namespace bcos::crypto::leansphincs
