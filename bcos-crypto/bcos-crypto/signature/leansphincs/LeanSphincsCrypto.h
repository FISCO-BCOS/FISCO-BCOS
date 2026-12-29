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
 * @file LeanSphincsCrypto.h
 */

#pragma once

#include "LeanSphincsKeyPair.h"
#include <bcos-crypto/interfaces/crypto/Signature.h>

namespace bcos::crypto
{
constexpr int LEANSPHINCS_SIGNATURE_LEN = static_cast<int>(leansphincs::SIGNATURE_LEN);
constexpr int LEANSPHINCS_SIGNATURE_WITH_PUB_LEN =
    static_cast<int>(leansphincs::SIGNATURE_WITH_PUB_LEN);

class LeanSphincsCrypto : public SignatureCrypto
{
public:
    using Ptr = std::shared_ptr<LeanSphincsCrypto>;
    using SignatureCrypto::createKeyPair;
    using SignatureCrypto::verify;
    LeanSphincsCrypto() = default;
    ~LeanSphincsCrypto() override = default;

    bytes sign(const KeyPairInterface& _keyPair, const HashType& _hash,
        bool _signatureWithPub = false) const override;

    bool verify(bytesConstRef _pubKeyBytes, const HashType& _hash,
        bytesConstRef _signatureData) const override;

    KeyImpl recover(const HashType& _hash, bytesConstRef _signatureData) const override;

    bytes recoverAddress(crypto::Hash& _hashImpl, const HashType& _hash,
        bytesConstRef _signatureData) const override;

    std::pair<bool, bytes> recoverAddress(Hash& _hashImpl, bytesConstRef _in) const override;

    std::unique_ptr<KeyPairInterface> generateKeyPair() const override;

    std::unique_ptr<KeyPairInterface> createKeyPair(SecretPtr _secretKey) const override;
};
}  // namespace bcos::crypto
