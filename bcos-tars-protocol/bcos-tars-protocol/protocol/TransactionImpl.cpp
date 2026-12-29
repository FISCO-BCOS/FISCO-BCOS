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
 * @brief tars implementation for Transaction
 * @file TransactionImpl.cpp
 * @author: ancelmo
 * @date 2021-04-20
 */

#include "TransactionImpl.h"
#include "../impl/TarsHashable.h"
#include "../impl/TarsSerializable.h"
#include <bcos-codec/rlp/Common.h>
#include <bcos-codec/rlp/RLPDecode.h>
#include <bcos-codec/rlp/RLPEncode.h>
#include <bcos-concepts/Hash.h>
#include <bcos-concepts/Serialize.h>
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-utilities/BoostLog.h>
#include <bcos-utilities/DataConvertUtility.h>
#include <bcos-utilities/FixedBytes.h>
#include <boost/endian/conversion.hpp>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/throw_exception.hpp>
#include <range/v3/view/any_view.hpp>
#include <cctype>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>

DERIVE_BCOS_EXCEPTION(EmptyTransactionHash);

bcostars::protocol::TransactionImpl::TransactionImpl(std::function<bcostars::Transaction*()> inner)
  : m_inner(std::move(inner))
{}
bcostars::protocol::TransactionImpl::TransactionImpl()
  : m_inner([m_transaction = bcostars::Transaction()]() mutable {
        return std::addressof(m_transaction);
    })
{}

bool bcostars::protocol::TransactionImpl::operator==(const Transaction& rhs) const
{
    return this->hash() == rhs.hash();
}

void bcostars::protocol::TransactionImpl::decode(bcos::bytesConstRef _txData)
{
    bcos::concepts::serialize::decode(_txData, *m_inner());
}

void bcostars::protocol::TransactionImpl::encode(bcos::bytes& txData) const
{
    bcos::concepts::serialize::encode(*m_inner(), txData);
}

bcos::crypto::HashType bcostars::protocol::TransactionImpl::hash() const
{
    if (m_inner()->dataHash.empty() && m_inner()->extraTransactionHash.empty())
    {
        throwTrace(EmptyTransactionHash{});
    }

    if (type() == static_cast<uint8_t>(bcos::protocol::TransactionType::Web3Transaction))
    {
        bcos::crypto::HashType hashResult((bcos::byte*)m_inner()->extraTransactionHash.data(),
            m_inner()->extraTransactionHash.size());
        return hashResult;
    }
    bcos::crypto::HashType hashResult(
        (bcos::byte*)m_inner()->dataHash.data(), m_inner()->dataHash.size());

    return hashResult;
}

void bcostars::protocol::TransactionImpl::calculateHash(const bcos::crypto::Hash& hashImpl)
{
    // Web3: the hash is the canonical txHash = keccak256(rlp(signed tx)), stored in
    // extraTransactionHash (which hash() returns). Recompute it from the signed payload
    // unconditionally -- a wire-supplied value is never believed, even when a caller reaches
    // verify() without clearing it first (e.g. TransactionFactoryImpl::createTransaction skips
    // the hash-match check for non-BCOS types), so no caller discipline is required (FIB-New1).
    // The recompute is a byte splice plus one keccak, cheap enough to always run.
    if (type() == static_cast<uint8_t>(bcos::protocol::TransactionType::Web3Transaction))
    {
        auto const canonicalTxHash = validateAndHashWeb3Transaction(*m_inner());
        m_inner()->extraTransactionHash.assign(canonicalTxHash.begin(), canonicalTxHash.end());
        return;
    }
    bcos::concepts::hash::calculate(*m_inner(), hashImpl.hasher(), m_inner()->dataHash);
}

std::string_view bcostars::protocol::TransactionImpl::nonce() const
{
    return m_inner()->data.nonce;
}

bcos::bytesConstRef bcostars::protocol::TransactionImpl::input() const
{
    return {reinterpret_cast<const bcos::byte*>(m_inner()->data.input.data()),
        m_inner()->data.input.size()};
}
int32_t bcostars::protocol::TransactionImpl::version() const
{
    return m_inner()->data.version;
}
std::string_view bcostars::protocol::TransactionImpl::chainId() const
{
    return m_inner()->data.chainID;
}
std::string_view bcostars::protocol::TransactionImpl::groupId() const
{
    return m_inner()->data.groupID;
}
int64_t bcostars::protocol::TransactionImpl::blockLimit() const
{
    return m_inner()->data.blockLimit;
}
void bcostars::protocol::TransactionImpl::setNonce(std::string nonce)
{
    m_inner()->data.nonce = std::move(nonce);
}
std::string_view bcostars::protocol::TransactionImpl::to() const
{
    return m_inner()->data.to;
}
std::string_view bcostars::protocol::TransactionImpl::abi() const
{
    return m_inner()->data.abi;
}

std::string_view bcostars::protocol::TransactionImpl::value() const
{
    return m_inner()->data.value;
}

std::string_view bcostars::protocol::TransactionImpl::gasPrice() const
{
    return m_inner()->data.gasPrice;
}

int64_t bcostars::protocol::TransactionImpl::gasLimit() const
{
    return m_inner()->data.gasLimit;
}

std::string_view bcostars::protocol::TransactionImpl::maxFeePerGas() const
{
    return m_inner()->data.maxFeePerGas;
}

std::string_view bcostars::protocol::TransactionImpl::maxPriorityFeePerGas() const
{
    return m_inner()->data.maxPriorityFeePerGas;
}

bcos::bytesConstRef bcostars::protocol::TransactionImpl::extension() const
{
    return {reinterpret_cast<const bcos::byte*>(m_inner()->data.extension.data()),
        m_inner()->data.extension.size()};
}

int64_t bcostars::protocol::TransactionImpl::importTime() const
{
    return m_inner()->importTime;
}
void bcostars::protocol::TransactionImpl::setImportTime(int64_t _importTime)
{
    m_inner()->importTime = _importTime;
}
bcos::bytesConstRef bcostars::protocol::TransactionImpl::signatureData() const
{
    return {reinterpret_cast<const bcos::byte*>(m_inner()->signature.data()),
        m_inner()->signature.size()};
}
std::string_view bcostars::protocol::TransactionImpl::sender() const
{
    return {m_inner()->sender.data(), m_inner()->sender.size()};
}
void bcostars::protocol::TransactionImpl::forceSender(const bcos::bytes& _sender)
{
    if (!tainted())
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument("sender of clean transaction is immutable"));
    }
    m_inner()->sender.assign(_sender.begin(), _sender.end());
}
void bcostars::protocol::TransactionImpl::clearSenderAndHash()
{
    m_inner()->sender.clear();
    m_inner()->dataHash.clear();
    // FIB-New1: also drop the wire-supplied canonical Web3 txHash (extraTransactionHash) so
    // verify() recomputes it from the signed payload. Both re-verification call sites are
    // untrusted enough to warrant this: the P2P import path (TransactionSync) receives it from an
    // untrusted peer, and the RPC submit path (TxValidator::verify) only pre-wrote a value it can
    // cheaply recompute anyway. Harmless for BCOS transactions (the field is never populated).
    m_inner()->extraTransactionHash.clear();
    setTainted(true);
}

namespace
{
bool parseStrictHexU256(std::string_view sv, bcos::u256& out)
{
    if (sv.size() < 3 || sv.size() > 66 || (sv[0] != '0' || (sv[1] != 'x' && sv[1] != 'X')))
    {
        return false;
    }
    sv.remove_prefix(2);
    bcos::u256 result = 0;
    for (char ch : sv)
    {
        unsigned int digit = 0;
        if (ch >= '0' && ch <= '9')
        {
            digit = static_cast<unsigned int>(ch - '0');
        }
        else if (ch >= 'a' && ch <= 'f')
        {
            digit = static_cast<unsigned int>(ch - 'a' + 10);
        }
        else if (ch >= 'A' && ch <= 'F')
        {
            digit = static_cast<unsigned int>(ch - 'A' + 10);
        }
        else
        {
            return false;
        }
        result <<= 4;
        result |= digit;
    }
    out = result;
    return true;
}

bool matchesStrictAddressHex(std::string_view sv, const bcos::Address& expected)
{
    if (sv.size() != 42 || sv[0] != '0' || (sv[1] != 'x' && sv[1] != 'X'))
    {
        return false;
    }
    sv.remove_prefix(2);
    auto hexVal = [](char c) -> int {
        if (c >= '0' && c <= '9')
        {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f')
        {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F')
        {
            return c - 'A' + 10;
        }
        return -1;
    };
    for (size_t i = 0; i < bcos::Address::SIZE; ++i)
    {
        int hi = hexVal(sv[2 * i]);
        int lo = hexVal(sv[2 * i + 1]);
        if (hi < 0 || lo < 0)
        {
            return false;
        }
        if (static_cast<bcos::byte>((hi << 4) | lo) != expected[i])
        {
            return false;
        }
    }
    return true;
}

bool decodeStrictUint64(bcos::bytesRef& cursor, uint64_t& out)
{
    auto [error, header] = bcos::codec::rlp::decodeHeader(cursor);
    if (error || header.isList || header.payloadLength > sizeof(uint64_t) ||
        header.payloadLength > cursor.size())
    {
        return false;
    }
    auto slice = cursor.getCroppedData(0, header.payloadLength);
    if (slice.size() > 0 && slice[0] == 0)
    {
        return false;
    }
    uint64_t value = 0;
    for (size_t i = 0; i < slice.size(); ++i)
    {
        value = (value << 8) | static_cast<uint64_t>(slice[i]);
    }
    cursor = cursor.getCroppedData(header.payloadLength);
    out = value;
    return true;
}

bool decodeStrictU256(bcos::bytesRef& cursor, bcos::u256& out)
{
    auto [error, header] = bcos::codec::rlp::decodeHeader(cursor);
    if (error || header.isList || header.payloadLength > 32 || header.payloadLength > cursor.size())
    {
        return false;
    }
    auto slice = cursor.getCroppedData(0, header.payloadLength);
    if (slice.size() > 0 && slice[0] == 0)
    {
        return false;
    }
    bcos::u256 value = 0;
    for (size_t i = 0; i < slice.size(); ++i)
    {
        value <<= 8;
        value |= static_cast<unsigned int>(slice[i]);
    }
    cursor = cursor.getCroppedData(header.payloadLength);
    out = value;
    return true;
}

bool decodeStrictTo(bcos::bytesRef& cursor, std::optional<bcos::Address>& out)
{
    auto [error, header] = bcos::codec::rlp::decodeHeader(cursor);
    if (error || header.isList || header.payloadLength > cursor.size())
    {
        return false;
    }
    if (header.payloadLength == 0)
    {
        out = std::nullopt;
    }
    else if (header.payloadLength == bcos::Address::SIZE)
    {
        out.emplace(bcos::Address(cursor.data(), bcos::Address::SIZE));
    }
    else
    {
        return false;
    }
    cursor = cursor.getCroppedData(header.payloadLength);
    return true;
}

bool decodeStrictBytes(bcos::bytesRef& cursor, bcos::bytesConstRef& out)
{
    auto [error, header] = bcos::codec::rlp::decodeHeader(cursor);
    if (error || header.isList || header.payloadLength > cursor.size())
    {
        return false;
    }
    out = bcos::bytesConstRef(cursor.data(), header.payloadLength);
    cursor = cursor.getCroppedData(header.payloadLength);
    return true;
}

bool skipStrictAccessList(bcos::bytesRef& cursor)
{
    auto [error, listHeader] = bcos::codec::rlp::decodeHeader(cursor);
    if (error || !listHeader.isList || listHeader.payloadLength > cursor.size())
    {
        return false;
    }
    bcos::bytesRef listCursor(cursor.data(), listHeader.payloadLength);
    cursor = cursor.getCroppedData(listHeader.payloadLength);
    while (!listCursor.empty())
    {
        auto [entryErr, entryHeader] = bcos::codec::rlp::decodeHeader(listCursor);
        if (entryErr || !entryHeader.isList || entryHeader.payloadLength > listCursor.size())
        {
            return false;
        }
        bcos::bytesRef entryCursor(listCursor.data(), entryHeader.payloadLength);
        listCursor = listCursor.getCroppedData(entryHeader.payloadLength);

        auto [addrErr, addrHeader] = bcos::codec::rlp::decodeHeader(entryCursor);
        if (addrErr || addrHeader.isList || addrHeader.payloadLength != bcos::Address::SIZE ||
            addrHeader.payloadLength > entryCursor.size())
        {
            return false;
        }
        entryCursor = entryCursor.getCroppedData(addrHeader.payloadLength);

        auto [keysErr, keysHeader] = bcos::codec::rlp::decodeHeader(entryCursor);
        if (keysErr || !keysHeader.isList || keysHeader.payloadLength != entryCursor.size())
        {
            return false;
        }
        bcos::bytesRef keysCursor(entryCursor.data(), keysHeader.payloadLength);
        while (!keysCursor.empty())
        {
            auto [kErr, kHeader] = bcos::codec::rlp::decodeHeader(keysCursor);
            if (kErr || kHeader.isList || kHeader.payloadLength != 32 ||
                kHeader.payloadLength > keysCursor.size())
            {
                return false;
            }
            keysCursor = keysCursor.getCroppedData(kHeader.payloadLength);
        }
    }
    return true;
}

bool skipStrictBlobHashes(bcos::bytesRef& cursor)
{
    auto [error, listHeader] = bcos::codec::rlp::decodeHeader(cursor);
    if (error || !listHeader.isList || listHeader.payloadLength > cursor.size())
    {
        return false;
    }
    bcos::bytesRef listCursor(cursor.data(), listHeader.payloadLength);
    cursor = cursor.getCroppedData(listHeader.payloadLength);
    while (!listCursor.empty())
    {
        auto [hErr, hHeader] = bcos::codec::rlp::decodeHeader(listCursor);
        if (hErr || hHeader.isList || hHeader.payloadLength != 32 ||
            hHeader.payloadLength > listCursor.size())
        {
            return false;
        }
        listCursor = listCursor.getCroppedData(hHeader.payloadLength);
    }
    return true;
}
}  // namespace

bcos::crypto::HashType bcostars::protocol::TransactionImpl::validateAndHashWeb3Transaction(
    const bcostars::Transaction& tx)
{
    // The byte-splice and field-binding logic mirrors Web3Transaction::encode() /
    // takeToTarsTransaction() in bcos-rpc/bcos-rpc/web3jsonrpc/model/Web3Transaction.cpp.
    // Every execution-affecting field in tx.data (and tx.attribute) is checked against the
    // signed RLP preimage in tx.extraTransactionBytes so an untrusted RPC/P2P caller cannot
    // replay a victim's Web3 signature with tampered execution fields.

    bcos::bytesConstRef payload(
        reinterpret_cast<const bcos::byte*>(tx.extraTransactionBytes.data()),
        tx.extraTransactionBytes.size());
    bcos::bytesConstRef signature(
        reinterpret_cast<const bcos::byte*>(tx.signature.data()), tx.signature.size());

    // Signature wire format (tars): r(32) || s(32) || yParity(1).
    if (signature.size() != 65) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument(
            "invalid Web3 signature length, expect 65, got " + std::to_string(signature.size())));
    }
    auto const yParity = static_cast<uint64_t>(signature[64]);
    if (yParity > 1) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument(
            "invalid Web3 signature yParity, expect 0 or 1, got " + std::to_string(yParity)));
    }
    // RLP encodes integers with no leading zeros, so trim r/s before re-emitting them.
    auto trimLeadingZeros = [](bcos::bytesConstRef in) {
        size_t offset = 0;
        while (offset < in.size() && in[offset] == 0)
        {
            ++offset;
        }
        return in.getCroppedData(offset);
    };
    auto const r = trimLeadingZeros(signature.getCroppedData(0, 32));
    auto const s = trimLeadingZeros(signature.getCroppedData(32, 32));

    auto throwDecode = [](std::string_view stage) {
        BCOS_LOG(INFO) << LOG_DESC("validate Web3 transaction failed") << LOG_KV("stage", stage);
        BOOST_THROW_EXCEPTION(std::invalid_argument(
            std::string("validate Web3 transaction failed at ").append(stage)));
    };
    if (payload.empty()) [[unlikely]]
    {
        throwDecode("empty payload");
    }

    // Decoded fields extracted from the signed RLP preimage.
    uint64_t signedChainId = 0;
    uint64_t signedNonce = 0;
    uint64_t signedGasLimit = 0;
    bcos::u256 signedGasPrice = 0;
    bcos::u256 signedMaxFeePerGas = 0;
    bcos::u256 signedMaxPriorityFeePerGas = 0;
    std::optional<bcos::Address> signedTo;
    bcos::u256 signedValue = 0;
    bcos::bytesConstRef signedData;
    bool isEip1559Style = false;

    bcos::bytes buffer(payload.begin(), payload.end());
    bcos::bytesRef cursor(buffer.data(), buffer.size());

    bcos::bytes full;
    auto const firstByte = buffer[0];
    if (firstByte > 0 && firstByte < bcos::codec::rlp::BYTES_HEAD_BASE)
    {
        // Typed transaction (EIP-2718: 0x01 EIP-2930, 0x02 EIP-1559, 0x03 EIP-4844).
        if (firstByte != 0x01 && firstByte != 0x02 && firstByte != 0x03) [[unlikely]]
        {
            throwDecode("unsupported EIP-2718 transaction type");
        }
        auto const txType = firstByte;
        cursor = cursor.getCroppedData(1);
        auto [error, header] = bcos::codec::rlp::decodeHeader(cursor);
        if (error || !header.isList || header.payloadLength != cursor.size()) [[unlikely]]
        {
            throwDecode("typed body");
        }
        bcos::bytesConstRef fields(cursor.data(), header.payloadLength);
        bcos::bytesRef walker(cursor.data(), header.payloadLength);

        if (!decodeStrictUint64(walker, signedChainId) || !decodeStrictUint64(walker, signedNonce))
            [[unlikely]]
        {
            throwDecode("typed chainId/nonce");
        }
        if (txType == 0x01)
        {
            isEip1559Style = false;
            if (!decodeStrictU256(walker, signedGasPrice)) [[unlikely]]
            {
                throwDecode("eip2930 gasPrice");
            }
        }
        else
        {
            isEip1559Style = true;
            if (!decodeStrictU256(walker, signedMaxPriorityFeePerGas) ||
                !decodeStrictU256(walker, signedMaxFeePerGas)) [[unlikely]]
            {
                throwDecode("eip1559 fee fields");
            }
        }
        if (!decodeStrictUint64(walker, signedGasLimit) || !decodeStrictTo(walker, signedTo) ||
            !decodeStrictU256(walker, signedValue) || !decodeStrictBytes(walker, signedData) ||
            !skipStrictAccessList(walker)) [[unlikely]]
        {
            throwDecode("typed execution fields");
        }
        if (txType == 0x03)
        {
            bcos::u256 maxFeePerBlobGas = 0;
            if (!decodeStrictU256(walker, maxFeePerBlobGas) || !skipStrictBlobHashes(walker))
                [[unlikely]]
            {
                throwDecode("eip4844 blob fields");
            }
        }
        if (!walker.empty()) [[unlikely]]
        {
            throwDecode("typed trailing garbage");
        }

        bcos::bytes sig;
        bcos::codec::rlp::encode(sig, yParity);
        bcos::codec::rlp::encode(sig, r);
        bcos::codec::rlp::encode(sig, s);

        full.push_back(txType);
        bcos::codec::rlp::encodeHeader(full,
            bcos::codec::rlp::Header{.isList = true, .payloadLength = fields.size() + sig.size()});
        full.insert(full.end(), fields.begin(), fields.end());
        full.insert(full.end(), sig.begin(), sig.end());
    }
    else
    {
        // Legacy transaction:
        //   pre-EIP-155: rlp([nonce,gasPrice,gasLimit,to,value,data])
        //   EIP-155:     rlp([nonce,gasPrice,gasLimit,to,value,data,chainId,0,0])
        isEip1559Style = false;
        auto [error, header] = bcos::codec::rlp::decodeHeader(cursor);
        if (error || !header.isList || header.payloadLength != cursor.size()) [[unlikely]]
        {
            throwDecode("legacy header");
        }
        auto const* fieldsStart = cursor.data();
        bcos::bytesRef walker(cursor.data(), header.payloadLength);

        if (!decodeStrictUint64(walker, signedNonce) || !decodeStrictU256(walker, signedGasPrice) ||
            !decodeStrictUint64(walker, signedGasLimit) || !decodeStrictTo(walker, signedTo) ||
            !decodeStrictU256(walker, signedValue) || !decodeStrictBytes(walker, signedData))
            [[unlikely]]
        {
            throwDecode("legacy fields");
        }
        auto const fieldsLength = static_cast<size_t>(walker.data() - fieldsStart);
        bcos::bytesConstRef fields(fieldsStart, fieldsLength);

        uint64_t v = 0;
        if (walker.empty())
        {
            signedChainId = 0;
            v = yParity + 27;
        }
        else
        {
            if (!decodeStrictUint64(walker, signedChainId)) [[unlikely]]
            {
                throwDecode("legacy chainId");
            }
            if (signedChainId > (std::numeric_limits<uint64_t>::max() - 36) / 2) [[unlikely]]
            {
                throwDecode("legacy chainId overflow");
            }
            for (int i = 0; i < 2; ++i)
            {
                uint64_t zero = 0;
                if (!decodeStrictUint64(walker, zero) || zero != 0) [[unlikely]]
                {
                    throwDecode("legacy trailing zeros");
                }
            }
            if (!walker.empty()) [[unlikely]]
            {
                throwDecode("legacy trailing garbage");
            }
            v = signedChainId * 2 + 35 + yParity;
        }

        bcos::bytes sig;
        bcos::codec::rlp::encode(sig, v);
        bcos::codec::rlp::encode(sig, r);
        bcos::codec::rlp::encode(sig, s);

        bcos::codec::rlp::encodeHeader(full,
            bcos::codec::rlp::Header{.isList = true, .payloadLength = fields.size() + sig.size()});
        full.insert(full.end(), fields.begin(), fields.end());
        full.insert(full.end(), sig.begin(), sig.end());
    }

    // Bind every execution-affecting Tars field to the signed RLP payload.
    if (signedGasLimit > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        tx.data.gasLimit != static_cast<int64_t>(signedGasLimit)) [[unlikely]]
    {
        throwDecode("data.gasLimit mismatch");
    }
    bcos::u256 dataNonce = 0;
    if (!parseStrictHexU256(tx.data.nonce, dataNonce) || dataNonce != bcos::u256(signedNonce))
        [[unlikely]]
    {
        throwDecode("data.nonce mismatch");
    }
    bcos::u256 dataValue = 0;
    if (!parseStrictHexU256(tx.data.value, dataValue) || dataValue != signedValue) [[unlikely]]
    {
        throwDecode("data.value mismatch");
    }
    if (!signedTo.has_value())
    {
        if (!tx.data.to.empty()) [[unlikely]]
        {
            throwDecode("data.to mismatch (expected empty for contract creation)");
        }
    }
    else if (!matchesStrictAddressHex(tx.data.to, *signedTo)) [[unlikely]]
    {
        throwDecode("data.to mismatch");
    }
    if (tx.data.input.size() != signedData.size() ||
        (signedData.size() > 0 &&
            std::memcmp(tx.data.input.data(), signedData.data(), signedData.size()) != 0))
        [[unlikely]]
    {
        throwDecode("data.input mismatch");
    }
    if (tx.data.chainID != std::to_string(signedChainId)) [[unlikely]]
    {
        throwDecode("data.chainID mismatch");
    }
    if (isEip1559Style)
    {
        bcos::u256 dataMaxFee = 0;
        bcos::u256 dataMaxPriority = 0;
        if (!tx.data.gasPrice.empty() || !parseStrictHexU256(tx.data.maxFeePerGas, dataMaxFee) ||
            dataMaxFee != signedMaxFeePerGas ||
            !parseStrictHexU256(tx.data.maxPriorityFeePerGas, dataMaxPriority) ||
            dataMaxPriority != signedMaxPriorityFeePerGas) [[unlikely]]
        {
            throwDecode("data EIP-1559 fee fields mismatch");
        }
    }
    else
    {
        bcos::u256 dataGasPrice = 0;
        if (!tx.data.maxFeePerGas.empty() || !tx.data.maxPriorityFeePerGas.empty() ||
            !parseStrictHexU256(tx.data.gasPrice, dataGasPrice) || dataGasPrice != signedGasPrice)
            [[unlikely]]
        {
            throwDecode("data gasPrice mismatch");
        }
    }
    // Uncommitted BCOS-only fields must remain empty/default on Web3 transactions.
    if (!tx.data.abi.empty() || !tx.data.extension.empty() || !tx.data.groupID.empty() ||
        tx.data.blockLimit != 0 || tx.data.version != 0 || tx.attribute != 0) [[unlikely]]
    {
        throwDecode("uncommitted BCOS fields set on Web3 transaction");
    }

    return bcos::crypto::keccak256Hash(bcos::ref(full));
}

void bcostars::protocol::TransactionImpl::setSignatureData(bcos::bytes& signature)
{
    m_inner()->signature.assign(signature.begin(), signature.end());
}
int32_t bcostars::protocol::TransactionImpl::attribute() const
{
    return m_inner()->attribute;
}
void bcostars::protocol::TransactionImpl::setAttribute(int32_t attribute)
{
    m_inner()->attribute |= attribute;
}
std::string_view bcostars::protocol::TransactionImpl::extraData() const
{
    return m_inner()->extraData;
}
uint8_t bcostars::protocol::TransactionImpl::type() const
{
    return static_cast<uint8_t>(m_inner()->type);
}
bcos::bytesConstRef bcostars::protocol::TransactionImpl::extraTransactionBytes() const
{
    return {reinterpret_cast<const bcos::byte*>(m_inner()->extraTransactionBytes.data()),
        m_inner()->extraTransactionBytes.size()};
}

const bcostars::Transaction& bcostars::protocol::TransactionImpl::inner() const
{
    return *m_inner();
}
bcostars::Transaction& bcostars::protocol::TransactionImpl::mutableInner()
{
    return *m_inner();
}
void bcostars::protocol::TransactionImpl::setInner(bcostars::Transaction inner)
{
    *m_inner() = std::move(inner);
}

size_t bcostars::protocol::TransactionImpl::size() const
{
    size_t size = 0;
    size += m_inner()->data.nonce.size();
    size += m_inner()->data.to.size();
    size += m_inner()->data.input.size();
    size += m_inner()->data.abi.size();
    size += m_inner()->data.value.size();
    size += m_inner()->data.gasPrice.size();
    size += m_inner()->data.maxFeePerGas.size();
    size += m_inner()->data.maxPriorityFeePerGas.size();
    size += m_inner()->data.extension.size();
    size += m_inner()->signature.size();
    size += m_inner()->sender.size();
    size += m_inner()->extraData.size();
    size += m_inner()->extraTransactionBytes.size();
    size += m_inner()->extraTransactionHash.size();
    return size;
}
