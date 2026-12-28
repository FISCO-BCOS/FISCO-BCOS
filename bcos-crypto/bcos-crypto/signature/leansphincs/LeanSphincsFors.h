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
 * @file LeanSphincsFors.h
 */

#pragma once

#include "LeanSphincsCommon.h"
#include <optional>

namespace bcos::crypto::leansphincs
{
Node forsSign(Node const& _P, bytesConstRef _S, uint64_t _tree, uint32_t _leaf,
    std::array<uint32_t, FORS_K> const& _indices, bcos::byte* _out);

std::optional<Node> forsPkFromSig(Node const& _P, uint64_t _tree, uint32_t _leaf,
    std::array<uint32_t, FORS_K> const& _indices, bytesConstRef _sig);
}  // namespace bcos::crypto::leansphincs
