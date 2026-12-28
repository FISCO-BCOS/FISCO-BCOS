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
 * @file SignatureDataWithLeanSphincs.h
 * @brief Signature codec for leanSPHINCS: 6772-byte fixed layout
 *        R(20) || FORS(3740) || layer0(804+100) || layer1(804+100) || layer2(804+400),
 *        plus the 6812-byte sig||pub form used by the recoverable interface.
 *
 * Note: the inherited SignatureData r/s fields are unused for leanSPHINCS.
 */

#pragma once

#include <bcos-crypto/signature/codec/SignatureData.h>
#include <bcos-crypto/signature/leansphincs/LeanSphincsParams.h>
#include <array>
#include <utility>

namespace bcos::crypto
{
class LeanSphincsSignatureData : public SignatureData
{
public:
    using Ptr = std::shared_ptr<LeanSphincsSignatureData>;
    using Node = leansphincs::Node;

    struct Layer
    {
        bytes signature;  // counter(4) || chains(40*20) = 804 bytes
        bytes path;       // LAYER_HEIGHTS[i] * 20 bytes
    };

    LeanSphincsSignatureData() = default;
    explicit LeanSphincsSignatureData(bytesConstRef _data) { decode(_data); }
    LeanSphincsSignatureData(Node const& _R, bytes _fors, std::array<Layer, 3> _layers);

    bytesPointer encode() const override;
    void decode(bytesConstRef _signatureData) override;

    Node const& R() const { return m_R; }
    bytes const& forsSignature() const { return m_fors; }
    bytes const& layerSignature(size_t _layer) const { return m_layers.at(_layer).signature; }
    bytes const& layerPath(size_t _layer) const { return m_layers.at(_layer).path; }

    /// Encode: 6772-byte signature || 40-byte public key.
    bytesPointer encodeWithPub(bytesConstRef _pub) const;
    /// Decode the 6812-byte sig||pub form; throws InvalidSignatureData on wrong length.
    static std::pair<LeanSphincsSignatureData, bytes> decodeWithPub(bytesConstRef _dataWithPub);

private:
    Node m_R{};
    bytes m_fors;
    std::array<Layer, 3> m_layers;
};
}  // namespace bcos::crypto
