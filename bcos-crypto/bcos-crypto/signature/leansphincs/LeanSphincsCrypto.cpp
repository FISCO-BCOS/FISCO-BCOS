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
 * @file LeanSphincsCrypto.cpp
 */

#include "LeanSphincsCrypto.h"
#include <bcos-crypto/random/CryptoRandom.h>
#include <cstring>

namespace bcos::crypto
{
bytes LeanSphincsCrypto::sign(
    const KeyPairInterface& _keyPair, const HashType& _hash, bool _signatureWithPub) const
{
    auto const* keyPair = dynamic_cast<LeanSphincsKeyPair const*>(&_keyPair);
    if (keyPair == nullptr || keyPair->keyPairType() != KeyPairType::LeanSphincs ||
        !keyPair->state())
    {
        BOOST_THROW_EXCEPTION(
            SignException() << errinfo_comment("LeanSphincsCrypto::sign: invalid key pair type"));
    }

    auto const msg = leansphincs::toMessage(_hash);
    auto sig = leansphincs::sign(*keyPair->state(), msg);
    if (!sig)
    {
        BOOST_THROW_EXCEPTION(
            SignException() << errinfo_comment("LeanSphincsCrypto::sign: signing failed"));
    }

    if (!_signatureWithPub)
    {
        return std::move(*sig);
    }

    auto result = std::move(*sig);
    result.reserve(leansphincs::SIGNATURE_WITH_PUB_LEN);
    auto const& pub = keyPair->publicKey()->data();
    result.insert(result.end(), pub.begin(), pub.end());
    return result;
}

bool LeanSphincsCrypto::verify(
    bytesConstRef _pubKeyBytes, const HashType& _hash, bytesConstRef _signatureData) const
{
    if (_pubKeyBytes.size() != leansphincs::PUBLIC_KEY_LEN)
    {
        BOOST_THROW_EXCEPTION(InvalidKey() << errinfo_comment(
                                  "LeanSphincsCrypto::verify: public key must be 40 bytes, got " +
                                  std::to_string(_pubKeyBytes.size())));
    }
    if (_signatureData.size() != leansphincs::SIGNATURE_LEN)
    {
        return false;
    }
    auto const msg = leansphincs::toMessage(_hash);
    return leansphincs::verify(_pubKeyBytes, msg, _signatureData);
}

KeyImpl LeanSphincsCrypto::recover(const HashType& _hash, bytesConstRef _signatureData) const
{
    if (_signatureData.size() != leansphincs::SIGNATURE_WITH_PUB_LEN)
    {
        BOOST_THROW_EXCEPTION(InvalidSignature() << errinfo_comment(
                                  "LeanSphincsCrypto::recover: signature must be sig||pub (" +
                                  std::to_string(leansphincs::SIGNATURE_WITH_PUB_LEN) +
                                  " bytes), got " + std::to_string(_signatureData.size())));
    }
    auto const sig = _signatureData.getCroppedData(0, leansphincs::SIGNATURE_LEN);
    auto const pub =
        _signatureData.getCroppedData(leansphincs::SIGNATURE_LEN, leansphincs::PUBLIC_KEY_LEN);
    auto const msg = leansphincs::toMessage(_hash);
    if (!leansphincs::verify(pub, msg, sig))
    {
        BOOST_THROW_EXCEPTION(
            InvalidSignature() << errinfo_comment("LeanSphincsCrypto::recover: invalid signature"));
    }
    return KeyImpl(leansphincs::PUBLIC_KEY_LEN, pub);
}

bytes LeanSphincsCrypto::recoverAddress(
    crypto::Hash& _hashImpl, const HashType& _hash, bytesConstRef _signatureData) const
{
    auto const pub = recover(_hash, _signatureData);
    return calculateAddress(_hashImpl, pub).asBytes();
}

std::pair<bool, bytes> LeanSphincsCrypto::recoverAddress(Hash& _hashImpl, bytesConstRef _in) const
{
    constexpr size_t inputLen = 32 + leansphincs::PUBLIC_KEY_LEN + leansphincs::SIGNATURE_LEN;
    if (_in.size() != inputLen)
    {
        return {false, {}};
    }
    try
    {
        HashType hash;
        std::memcpy(hash.data(), _in.data(), 32);
        auto const pub = _in.getCroppedData(32, leansphincs::PUBLIC_KEY_LEN);
        auto const sig =
            _in.getCroppedData(32 + leansphincs::PUBLIC_KEY_LEN, leansphincs::SIGNATURE_LEN);
        auto const msg = leansphincs::toMessage(hash);
        if (!leansphincs::verify(pub, msg, sig))
        {
            return {false, {}};
        }
        auto const pubKey = KeyImpl(leansphincs::PUBLIC_KEY_LEN, pub);
        return {true, calculateAddress(_hashImpl, pubKey).asBytes()};
    }
    catch (...)
    {
        return {false, {}};
    }
}

std::unique_ptr<KeyPairInterface> LeanSphincsCrypto::generateKeyPair() const
{
    auto seed = bcos::crypto::cryptoRandomBytes(leansphincs::SEED_LEN);
    return createKeyPair(std::make_shared<KeyImpl>(std::move(seed)));
}

std::unique_ptr<KeyPairInterface> LeanSphincsCrypto::createKeyPair(SecretPtr _secretKey) const
{
    return std::make_unique<LeanSphincsKeyPair>(std::move(_secretKey));
}
}  // namespace bcos::crypto
