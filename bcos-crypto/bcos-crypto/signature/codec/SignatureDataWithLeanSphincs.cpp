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
 * @file SignatureDataWithLeanSphincs.cpp
 */

#include "SignatureDataWithLeanSphincs.h"
#include <cstring>

namespace bcos::crypto
{
namespace
{
constexpr size_t kNodeLen = leansphincs::NODE_LEN;
constexpr size_t kForsSigLen = leansphincs::FORS_SIGNATURE_LEN;
constexpr size_t kWotsSigLen = leansphincs::WOTS_SIGNATURE_LEN;
}  // namespace

LeanSphincsSignatureData::LeanSphincsSignatureData(
    Node const& _R, bytes _fors, std::array<Layer, 3> _layers)
  : m_R(_R), m_fors(std::move(_fors)), m_layers(std::move(_layers))
{}

bytesPointer LeanSphincsSignatureData::encode() const
{
    if (m_fors.size() != kForsSigLen)
    {
        BOOST_THROW_EXCEPTION(InvalidSignatureData() << errinfo_comment(
                                  "LeanSphincsSignatureData::encode: bad FORS size"));
    }
    auto out = std::make_shared<bytes>();
    out->reserve(leansphincs::SIGNATURE_LEN);
    out->insert(out->end(), m_R.begin(), m_R.end());
    out->insert(out->end(), m_fors.begin(), m_fors.end());
    for (size_t layer = 0; layer < leansphincs::HYPERTREE_LAYERS; ++layer)
    {
        auto const& l = m_layers[layer];
        if (l.signature.size() != kWotsSigLen || l.path.size() != leansphincs::layerPathLen(layer))
        {
            BOOST_THROW_EXCEPTION(InvalidSignatureData() << errinfo_comment(
                                      "LeanSphincsSignatureData::encode: bad layer " +
                                      std::to_string(layer) + " size"));
        }
        out->insert(out->end(), l.signature.begin(), l.signature.end());
        out->insert(out->end(), l.path.begin(), l.path.end());
    }
    return out;
}

void LeanSphincsSignatureData::decode(bytesConstRef _signatureData)
{
    if (_signatureData.size() != leansphincs::SIGNATURE_LEN)
    {
        BOOST_THROW_EXCEPTION(InvalidSignatureData() << errinfo_comment(
                                  "LeanSphincsSignatureData::decode: signature size must be " +
                                  std::to_string(leansphincs::SIGNATURE_LEN) + ", got " +
                                  std::to_string(_signatureData.size())));
    }

    size_t offset = 0;
    for (size_t i = 0; i < kNodeLen; ++i)
    {
        m_R[i] = _signatureData[offset + i];
    }
    offset += kNodeLen;

    m_fors.assign(_signatureData.data() + offset, _signatureData.data() + offset + kForsSigLen);
    offset += kForsSigLen;

    for (size_t layer = 0; layer < leansphincs::HYPERTREE_LAYERS; ++layer)
    {
        auto const pathLen = leansphincs::layerPathLen(layer);
        auto& l = m_layers[layer];
        l.signature.assign(
            _signatureData.data() + offset, _signatureData.data() + offset + kWotsSigLen);
        offset += kWotsSigLen;
        l.path.assign(_signatureData.data() + offset, _signatureData.data() + offset + pathLen);
        offset += pathLen;
    }
}

bytesPointer LeanSphincsSignatureData::encodeWithPub(bytesConstRef _pub) const
{
    if (_pub.size() != leansphincs::PUBLIC_KEY_LEN)
    {
        BOOST_THROW_EXCEPTION(InvalidSignatureData() << errinfo_comment(
                                  "LeanSphincsSignatureData::encodeWithPub: public key must be " +
                                  std::to_string(leansphincs::PUBLIC_KEY_LEN) + " bytes"));
    }
    auto out = encode();
    out->insert(out->end(), _pub.data(), _pub.data() + _pub.size());
    return out;
}

std::pair<LeanSphincsSignatureData, bytes> LeanSphincsSignatureData::decodeWithPub(
    bytesConstRef _dataWithPub)
{
    if (_dataWithPub.size() != leansphincs::SIGNATURE_WITH_PUB_LEN)
    {
        BOOST_THROW_EXCEPTION(InvalidSignatureData() << errinfo_comment(
                                  "LeanSphincsSignatureData::decodeWithPub: data size must be " +
                                  std::to_string(leansphincs::SIGNATURE_WITH_PUB_LEN) + ", got " +
                                  std::to_string(_dataWithPub.size())));
    }
    auto const sigData = _dataWithPub.getCroppedData(0, leansphincs::SIGNATURE_LEN);
    auto const pubData =
        _dataWithPub.getCroppedData(leansphincs::SIGNATURE_LEN, leansphincs::PUBLIC_KEY_LEN);
    LeanSphincsSignatureData data(sigData);
    bytes pub(pubData.data(), pubData.data() + pubData.size());
    return {std::move(data), std::move(pub)};
}
}  // namespace bcos::crypto
