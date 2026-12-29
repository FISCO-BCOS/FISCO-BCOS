/**
 *  Copyright (C) 2021 FISCO BCOS.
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
 * @brief implementation for ed25519 signature algorithm
 * @file Ed25519Crypto.cpp
 * @date 2021.04.01
 * @author yujiechen
 */
#include <bcos-crypto/signature/Exceptions.h>
#include <bcos-crypto/signature/codec/SignatureDataWithPub.h>
#include <bcos-crypto/signature/ed25519/Ed25519Crypto.h>
#include <bcos-crypto/signature/ed25519/Ed25519KeyPair.h>
#include <wedpr-crypto/WedprCrypto.h>
#include <memory>

using namespace bcos;
using namespace bcos::crypto;
std::shared_ptr<bytes> bcos::crypto::ed25519Sign(
    const KeyPairInterface& _keyPair, const HashType& _messageHash, bool _signatureWithPub)
{
    CInputBuffer privateKey{_keyPair.secretKey()->constData(), _keyPair.secretKey()->size()};
    CInputBuffer messagHash{(const char*)_messageHash.data(), HashType::SIZE};
    FixedBytes<ED25519_SIGNATURE_LEN> signatureArray;
    COutputBuffer signatureResult{(char*)signatureArray.data(), ED25519_SIGNATURE_LEN};
    auto retCode = wedpr_ed25519_sign(&privateKey, &messagHash, &signatureResult);
    if (retCode != WEDPR_SUCCESS)
    {
        BOOST_THROW_EXCEPTION(SignException() << errinfo_comment(
                                  "secp256k1Sign exception, messageHash: " + _messageHash.hex()));
    }
    auto signatureData = std::make_shared<bytes>();
    *signatureData = signatureArray.asBytes();
    if (_signatureWithPub)
    {
        signatureData->insert(signatureData->end(), _keyPair.publicKey()->mutableData(),
            _keyPair.publicKey()->mutableData() + _keyPair.publicKey()->size());
    }
    return signatureData;
}

KeyPairInterface::UniquePtr bcos::crypto::ed25519GenerateKeyPair()
{
    auto ed25519KeyPair = std::make_unique<Ed25519KeyPair>();
    COutputBuffer publicKey{
        ed25519KeyPair->publicKey()->mutableData(), ed25519KeyPair->publicKey()->size()};
    COutputBuffer privateKey{
        ed25519KeyPair->secretKey()->mutableData(), ed25519KeyPair->secretKey()->size()};
    if (wedpr_ed25519_gen_key_pair(&publicKey, &privateKey) != WEDPR_SUCCESS)
    {
        BOOST_THROW_EXCEPTION(
            GenerateKeyPairException() << errinfo_comment("ed25519GenerateKeyPair exception"));
    }
    return ed25519KeyPair;
}

bool bcos::crypto::ed25519Verify(
    PublicPtr _pubKey, const HashType& _messageHash, bytesConstRef _signatureData)
{
    if (!_pubKey || _pubKey->size() != ED25519_PUBLIC_LEN ||
        _signatureData.size() < ED25519_SIGNATURE_LEN)
    {
        return false;
    }
    CInputBuffer publicKey{_pubKey->constData(), _pubKey->size()};
    CInputBuffer msgHash{(const char*)_messageHash.data(), HashType::SIZE};

    auto signatureWithoutPub = bytesConstRef(_signatureData.data(), ED25519_SIGNATURE_LEN);
    CInputBuffer signatureData{(const char*)signatureWithoutPub.data(), signatureWithoutPub.size()};
    return wedpr_ed25519_verify(&publicKey, &msgHash, &signatureData) == WEDPR_SUCCESS;
}

PublicPtr bcos::crypto::ed25519Recover(const HashType& _messageHash, bytesConstRef _signatureData)
{
    auto signature = std::make_shared<SignatureDataWithPub>(_signatureData);
    auto ed25519Pub = std::make_shared<KeyImpl>(ED25519_PUBLIC_LEN, signature->pub());
    if (!ed25519Verify(ed25519Pub, _messageHash, _signatureData))
    {
        BOOST_THROW_EXCEPTION(
            InvalidSignature() << errinfo_comment(
                "invalid signature: ed25519 recover failed, msgHash : " + _messageHash.hex() +
                ", signature:" + toHex(_signatureData)));
    }
    return ed25519Pub;
}

std::pair<bool, bytes> bcos::crypto::ed25519Recover(Hash::Ptr _hashImpl, bytesConstRef _input)
{
    struct
    {
        HashType hash;
        h256 pub;
        h256 r;
        h256 s;
    } in;
    memcpy(&in, _input.data(), std::min(_input.size(), sizeof(_input)));
    // verify the signature
    auto signatureData = std::make_shared<SignatureDataWithPub>(in.r, in.s, in.pub.ref());
    try
    {
        auto encodedData = signatureData->encode();
        auto ed25519Pub = std::make_shared<KeyImpl>(ED25519_PUBLIC_LEN, signatureData->pub());
        if (ed25519Verify(
                ed25519Pub, in.hash, bytesConstRef(encodedData->data(), encodedData->size())))
        {
            auto address = calculateAddress(_hashImpl, ed25519Pub);
            return {true, address.asBytes()};
        }
    }
    catch (const std::exception& e)
    {
        CRYPTO_LOG(WARNING) << LOG_DESC("ed25519Recover failed")
                            << LOG_KV("message", boost::diagnostic_information(e));
    }
    return {false, {}};
}


bool Ed25519Crypto::verify(std::shared_ptr<bytes const> _pubKeyBytes, const HashType& _hash,
    bytesConstRef _signatureData) const
{
    return ed25519Verify(
        std::make_shared<KeyImpl>(ED25519_PUBLIC_LEN, _pubKeyBytes), _hash, _signatureData);
}

KeyPairInterface::UniquePtr Ed25519Crypto::createKeyPair(SecretPtr _secretKey) const
{
    return std::make_unique<Ed25519KeyPair>(_secretKey);
}