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
 * @file LeanSphincsKeyPair.cpp
 */

#include "LeanSphincsKeyPair.h"
#include <bcos-crypto/signature/Exceptions.h>
#include <cstring>

namespace bcos::crypto
{
namespace
{
std::shared_ptr<KeyImpl> makePublicKey(leansphincs::Node const& _P, leansphincs::Node const& _root)
{
    auto key = std::make_shared<KeyImpl>(LEANSPHINCS_PUBLIC_LEN);
    auto* out = key->mutableData();
    std::memcpy(out, _P.data(), leansphincs::NODE_LEN);
    std::memcpy(out + leansphincs::NODE_LEN, _root.data(), leansphincs::NODE_LEN);
    return key;
}
}  // namespace

PublicPtr leanSphincsPriToPub(SecretPtr const& _secret, uint8_t _profileB)
{
    if (!_secret || _secret->size() != leansphincs::SEED_LEN)
    {
        BOOST_THROW_EXCEPTION(GenerateKeyPairException()
                              << errinfo_comment("leanSphincsPriToPub: invalid secret length " +
                                                 std::to_string(_secret ? _secret->size() : 0)));
    }
    auto const state = leansphincs::keygen(leansphincs::asRef(_secret->data()), _profileB);
    return makePublicKey(state.P, state.root);
}

LeanSphincsKeyPair::LeanSphincsKeyPair(SecretPtr _secretKey, uint8_t _profileB)
  : KeyPair(LEANSPHINCS_PUBLIC_LEN, LEANSPHINCS_PRIVATE_LEN, KeyPairType::LeanSphincs)
{
    if (!_secretKey || _secretKey->size() != leansphincs::SEED_LEN)
    {
        BOOST_THROW_EXCEPTION(GenerateKeyPairException() << errinfo_comment(
                                  "LeanSphincsKeyPair: invalid secret length " +
                                  std::to_string(_secretKey ? _secretKey->size() : 0)));
    }
    auto state = std::make_shared<leansphincs::SignerState>(
        leansphincs::keygen(leansphincs::asRef(_secretKey->data()), _profileB));
    m_publicKey = makePublicKey(state->P, state->root);
    m_state = std::move(state);
    m_secretKey = std::move(_secretKey);
}

PublicPtr LeanSphincsKeyPair::priToPub(SecretPtr const& _secretKey, uint8_t _profileB)
{
    return leanSphincsPriToPub(_secretKey, _profileB);
}
}  // namespace bcos::crypto
