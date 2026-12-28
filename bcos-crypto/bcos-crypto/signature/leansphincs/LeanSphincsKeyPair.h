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
 * @file LeanSphincsKeyPair.h
 */

#pragma once

#include "LeanSphincsHyperTree.h"
#include <bcos-crypto/signature/key/KeyPair.h>

namespace bcos::crypto
{
constexpr int LEANSPHINCS_PUBLIC_LEN = static_cast<int>(leansphincs::PUBLIC_KEY_LEN);
constexpr int LEANSPHINCS_PRIVATE_LEN = static_cast<int>(leansphincs::SECRET_KEY_LEN);

PublicPtr leanSphincsPriToPub(
    SecretPtr const& _secret, uint8_t _profileB = leansphincs::PROFILE_STANDARD_B);

class LeanSphincsKeyPair : public KeyPair
{
public:
    using Ptr = std::shared_ptr<LeanSphincsKeyPair>;

    explicit LeanSphincsKeyPair(
        SecretPtr _secretKey, uint8_t _profileB = leansphincs::PROFILE_STANDARD_B);

    PublicPtr priToPub(
        SecretPtr const& _secretKey, uint8_t _profileB = leansphincs::PROFILE_STANDARD_B);

    std::shared_ptr<const leansphincs::SignerState> const& state() const { return m_state; }

private:
    std::shared_ptr<const leansphincs::SignerState> m_state;
};
}  // namespace bcos::crypto
