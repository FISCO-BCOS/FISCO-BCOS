/**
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
 * @file Web3TarsBridge.cpp
 * @brief Web3Transaction -> bcostars::Transaction projection.
 * @date 2026/8/25
 */

// Web3Transaction lives in bcos-rlp-protocol, which must stay free of tars so that modules below
// bcos-rpc can decode a signed Web3 envelope. takeToTarsTransaction() is its one member that
// touches tars, so the declaration stays with the class (over a forward-declared
// bcostars::Transaction) and the definition lives here, in the module that owns the tars types.
// protocol-tars already links rlp-protocol, and every caller of this function necessarily links
// protocol-tars -- it is what gives them a bcostars::Transaction to receive.
//
// Body moved verbatim from bcos-rpc/bcos-rpc/web3jsonrpc/model/Web3Transaction.cpp.

#include "bcos-framework/protocol/Transaction.h"  // bcos::protocol::TransactionType
#include "bcos-rlp-protocol/Web3Transaction.h"
#include "bcos-tars-protocol/protocol/TransactionImpl.h"
#include "bcos-tars-protocol/protocol/Web3RawTransaction.h"
#include "bcos-tars-protocol/tars/Transaction.h"
#include "bcos-utilities/BoostLog.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/DataConvertUtility.h"
#include "bcos-utilities/LogStream.h"
#include <bcos-codec/rlp/Exceptions.h>
#include <bcos-crypto/hash/Keccak256.h>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/throw_exception.hpp>
#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>
#include <stdexcept>

namespace
{
void populateSignedTarsFields(bcos::rpc::Web3Transaction& tx, bcostars::Transaction& tarsTx)
{
    tarsTx.data.to = (tx.to.has_value()) ? tx.to.value().hexPrefixed() : "";
    auto const* inputRaw = reinterpret_cast<tars::Char const*>(tx.data.data());
    tarsTx.data.input.assign(inputRaw, inputRaw + tx.data.size());

    tarsTx.data.value = "0x" + tx.value.str(0, std::ios_base::hex);
    tarsTx.data.gasLimit = tx.gasLimit;
    // Use explicit range check rather than `>=` so that Deposit (0x7e) is excluded;
    // EIP7702 is fee-market (maxFeePerGas/maxPriorityFeePerGas) so it is included
    if (static_cast<uint8_t>(tx.type) >=
            static_cast<uint8_t>(bcos::rpc::TransactionType::EIP1559) &&
        static_cast<uint8_t>(tx.type) <= static_cast<uint8_t>(bcos::rpc::TransactionType::EIP7702))
    {
        tarsTx.data.maxFeePerGas = "0x" + tx.maxFeePerGas.str(0, std::ios_base::hex);
        tarsTx.data.maxPriorityFeePerGas =
            "0x" + tx.maxPriorityFeePerGas.str(0, std::ios_base::hex);
    }
    else
    {
        tarsTx.data.gasPrice = "0x" + tx.maxPriorityFeePerGas.str(0, std::ios_base::hex);
    }
    tarsTx.type = static_cast<tars::Char>(bcos::protocol::TransactionType::Web3Transaction);
    tarsTx.web3TypedTxKind = static_cast<tars::Char>(static_cast<uint8_t>(tx.type));
    if (!tx.accessList.empty())
    {
        tarsTx.data.accessList.reserve(tx.accessList.size());
        for (auto const& entry : tx.accessList)
        {
            bcostars::Web3AccessListEntry tarsEntry;
            tarsEntry.account = entry.account.hex();
            for (auto const& key : entry.storageKeys)
            {
                tarsEntry.storageKeys.emplace_back(key.begin(), key.end());
            }
            tarsTx.data.accessList.emplace_back(std::move(tarsEntry));
        }
    }

    // EIP-4844 blob fields: without these the executor sees a type-3 tx with 0
    // blobs, so no blob gas is charged (EEST test_blob_gas_subtraction fails).
    if (tx.maxFeePerBlobGas > 0)
    {
        tarsTx.data.maxFeePerBlobGas = "0x" + tx.maxFeePerBlobGas.str(0, std::ios_base::hex);
    }
    for (auto const& h : tx.blobVersionedHashes)
    {
        tarsTx.data.blobVersionedHashes.emplace_back(h.begin(), h.end());
    }

    // EIP-7702 authorization list (set_code tx, Prague+). The executor
    // (bcosTransactionToEvmone) reads tx.authorizationList() from these entries.
    if (!tx.authorizationList.empty())
    {
        tarsTx.data.authorizationList.reserve(tx.authorizationList.size());
        for (auto const& entry : tx.authorizationList)
        {
            bcostars::AuthorizationEntry tarsEntry;
            // EIP-7702 chain_id is a 256-bit value (see Web3Transaction.h — it is part of
            // the signed payload and must not be narrowed for the signing hash), but the
            // protocol::Authorization / tars field can only carry 64 bits. No chain id above
            // 64 bits can be this chain, so map EVERY such chain_id to UINT64_MAX — a value
            // that is neither a real chain id nor the 0 = "any chain" wildcard — and let
            // evmone skip the authorization on chain-id mismatch. (Mapping the low 64 bits
            // instead would be unsafe: 2**64 + 1 truncates to 1 = Ethereum mainnet.) The
            // entry must still be KEPT in the list: a set_code transaction with an empty
            // authorization list is rejected by the executor, and dropping it would change
            // the signing hash.
            tarsEntry.chainID =
                static_cast<int64_t>(entry.chainId > std::numeric_limits<uint64_t>::max() ?
                                         UINT64_MAX :
                                         static_cast<uint64_t>(entry.chainId));
            tarsEntry.address = entry.address.hex();  // 40-char hex, no 0x prefix
            tarsEntry.nonce = static_cast<int64_t>(entry.nonce);
            tarsEntry.v = static_cast<tars::Char>(entry.yParity);
            tarsEntry.r = "0x" + entry.r.str(0, std::ios_base::hex);
            tarsEntry.s = "0x" + entry.s.str(0, std::ios_base::hex);
            tarsTx.data.authorizationList.emplace_back(std::move(tarsEntry));
        }
    }

    tarsTx.data.nonce = bcos::toQuantity(tx.nonce);
    tarsTx.data.chainID = std::to_string(tx.chainId.value_or(0));
}
}  // namespace

namespace bcos::rpc
{
bcostars::Transaction Web3Transaction::takeToTarsTransaction()
{
    if (type == TransactionType::Deposit)
    {
        bcostars::Transaction tarsTx{};
        tarsTx.type = static_cast<tars::Char>(bcos::protocol::TransactionType::Web3Transaction);
        tarsTx.web3TypedTxKind =
            static_cast<tars::Char>(static_cast<uint8_t>(TransactionType::Deposit));
        tarsTx.sourceHash = sourceHash.hex();
        tarsTx.sender.assign(from.begin(), from.end());
        // 0x-prefixed, matching the read side u256(...) (parsed in TransactionImpl.cpp mint())
        tarsTx.mint = bcos::toQuantity(mint);
        tarsTx.isSystemTransaction = isSystemTx ? 1 : 0;
        // Full 0x7E envelope (encode()); extraTransactionHash = keccak of it verbatim so
        // deposits are indexable by hash (eth_getTransactionByHash/Receipt) like any other tx.
        auto encoded = encode();
        tarsTx.extraTransactionBytes.reserve(encoded.size());
        std::ranges::move(encoded, std::back_inserter(tarsTx.extraTransactionBytes));
        auto const hash = bcos::crypto::keccak256Hash(bcos::ref(encoded));
        tarsTx.extraTransactionHash.assign(hash.begin(), hash.end());
        // Generic fields (so consumers on the tars generic read path don't see empty values)
        tarsTx.data.to = to.has_value() ? to->hexPrefixed() : "";
        auto const* depositInputRaw = reinterpret_cast<tars::Char const*>(data.data());
        tarsTx.data.input.assign(depositInputRaw, depositInputRaw + data.size());
        tarsTx.data.value = bcos::toQuantity(value);
        tarsTx.data.gasLimit = gasLimit;
        tarsTx.data.nonce = "0x0";  // deposit nonce is always 0
        tarsTx.data.chainID = "0";
        return tarsTx;
    }
    bcostars::Transaction tarsTx{};
    populateSignedTarsFields(*this, tarsTx);

    // Only call encodeForSign() once, store in extraTransactionBytes for TxValidator::verify()
    auto encodedForSign = this->encodeForSign();
    auto const* encodedRaw = reinterpret_cast<tars::Char const*>(encodedForSign.data());
    tarsTx.extraTransactionBytes.assign(encodedRaw, encodedRaw + encodedForSign.size());

    // FISCO BCOS signature is r||s||v
    tarsTx.signature.reserve(crypto::SECP256K1_SIGNATURE_LEN);
    std::ranges::move(this->signatureR, std::back_inserter(tarsTx.signature));
    std::ranges::move(this->signatureS, std::back_inserter(tarsTx.signature));
    tarsTx.signature.push_back(static_cast<tars::Char>(this->signatureV));

    // dataHash and sender left empty — TxValidator::verify() computes them
    return tarsTx;
}

std::shared_ptr<bcostars::protocol::TransactionImpl> decodeWeb3RawTransaction(
    bcos::bytesConstRef raw, const bcos::crypto::Hash& hashImpl)
{
    Web3Transaction web3Tx;
    bcos::bytesRef input(const_cast<byte*>(raw.data()), raw.size());
    try
    {
        codec::rlp::decode(input, web3Tx);
    }
    catch (codec::rlp::RlpDecodeException const& e)
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument(
            "decodeWeb3RawTransaction: " + codec::rlp::rlpErrorMessage(e, "malformed RLP")));
    }
    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>(
        [m_tx = web3Tx.takeToTarsTransaction()]() mutable { return &m_tx; });

    // Canonical tx hash (keccak of the full signed encoding), stored for the ledger /
    // receipt paths exactly as eth_sendRawTransaction does.
    auto txHash = web3Tx.txHash();
    tx->mutableInner().extraTransactionHash.assign(txHash.begin(), txHash.end());

    // Restore the sender from the signature so the executor can validate the nonce /
    // balance without a separate recovery pass.
    auto senderHex = web3Tx.sender();
    bcos::bytes senderBytes =
        bcos::fromHex(senderHex.rfind("0x", 0) == 0 ? senderHex.substr(2) : senderHex);
    tx->forceSender(senderBytes);
    tx->calculateHash(hashImpl);
    return tx;
}
}  // namespace bcos::rpc

namespace bcostars::protocol
{
bool decodeWeb3TransactionPayload(bcos::bytesConstRef payload, bcos::rpc::Web3Transaction& out)
{
    if (payload.empty()) [[unlikely]]
    {
        return false;
    }
    // tryDecodeFromPayload only reads through the bytesRef view and advances its slice pointers.
    bcos::bytesRef payloadRef(const_cast<bcos::byte*>(payload.data()), payload.size());
    return bcos::codec::rlp::tryDecodeFromPayload(payloadRef, out).has_value();
}

Web3CanonicalHashStatus computeAndVerifySignedWeb3Hash(
    TransactionImpl const& impl, bcos::crypto::HashType& outHash, bool rejectWireHashMismatch)
{
    try
    {
        auto const fullRaw =
            reassembleWeb3RawTransaction(impl.extraTransactionBytes(), impl.signatureData());
        outHash = bcos::crypto::keccak256Hash(bcos::ref(fullRaw));
    }
    catch (std::exception const& e)
    {
        BCOS_LOG(DEBUG) << LOG_BADGE("WEB3_TARS_BRIDGE")
                        << LOG_DESC("canonical hash recompute failed")
                        << LOG_KV("reason", boost::diagnostic_information(e));
        return Web3CanonicalHashStatus::InvalidSignatureOrEnvelope;
    }

    auto const& wireHash = impl.inner().extraTransactionHash;
    // memcmp, not std::equal: the tars field is vector<tars::Char> (signed char) while outHash
    // is unsigned bytes; comparing elements directly would sign-extend bytes >= 0x80.
    if (rejectWireHashMismatch && !wireHash.empty() &&
        (wireHash.size() != outHash.size() ||
            std::memcmp(wireHash.data(), outHash.data(), wireHash.size()) != 0)) [[unlikely]]
    {
        return Web3CanonicalHashStatus::WireHashMismatch;
    }
    return Web3CanonicalHashStatus::Ok;
}

void applySignedWeb3Projection(TransactionImpl& impl, bcos::rpc::Web3Transaction&& decoded,
    bcos::crypto::HashType const& canonicalHash)
{
    // Replace the entire `data` sub-struct wholesale so authoritative fields receive the signed
    // values and non-Web3 fields (abi, extension, groupID, blockLimit, version) reset to defaults.
    // Every outer field of bcostars::Transaction is explicitly accounted for:
    //   rebuilt:   data (1), extraTransactionHash (11), web3TypedTxKind (12)
    //   reset:     attribute (5), extraData (8), dataHash (2), sourceHash (13), mint (14),
    //              isSystemTransaction (15)
    //   preserved: signature (3), importTime (4), sender (7), type (9), extraTransactionBytes (10)
    // Project directly into a fresh Transaction without re-encoding extraTransactionBytes or
    // copying signature fields (both are preserved verbatim on impl).
    bcostars::Transaction rebuilt{};
    populateSignedTarsFields(decoded, rebuilt);
    auto& mutableInner = impl.mutableInner();
    mutableInner.data = std::move(rebuilt.data);
    mutableInner.web3TypedTxKind = rebuilt.web3TypedTxKind;
    mutableInner.attribute = 0;
    mutableInner.extraData.clear();
    mutableInner.sourceHash.clear();
    mutableInner.mint.clear();
    mutableInner.isSystemTransaction = 0;
    mutableInner.extraTransactionHash.assign(canonicalHash.begin(), canonicalHash.end());
    mutableInner.dataHash.clear();
}

void normalizeWeb3TransactionForExecution(
    bcos::protocol::Transaction& tx, bool rejectWireHashMismatch)
{
    auto const outerType = tx.type();
    if (outerType == static_cast<uint8_t>(bcos::protocol::TransactionType::BCOSTransaction))
    {
        return;
    }
    if (outerType != static_cast<uint8_t>(bcos::protocol::TransactionType::Web3Transaction))
        [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument(
            "Unsupported outer transaction type: " + std::to_string(outerType)));
    }

    auto* impl = dynamic_cast<TransactionImpl*>(&tx);
    if (impl == nullptr) [[unlikely]]
    {
        throw std::invalid_argument("Web3 transaction normalization requires TransactionImpl");
    }

    auto const payload = impl->extraTransactionBytes();
    if (payload.empty()) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(
            std::invalid_argument("Web3 transaction missing extraTransactionBytes"));
    }

    bcos::rpc::Web3Transaction decoded;
    if (!decodeWeb3TransactionPayload(payload, decoded)) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument("Malformed Web3 transaction envelope"));
    }

    if (payload[0] == static_cast<bcos::byte>(bcos::rpc::TransactionType::Deposit))
    {
        if (decoded.type != bcos::rpc::TransactionType::Deposit) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(
                std::invalid_argument("Malformed Web3 deposit transaction envelope"));
        }
        auto const& wireHash = impl->inner().extraTransactionHash;
        auto const depositHash = bcos::crypto::keccak256Hash(payload);
        if (rejectWireHashMismatch && !wireHash.empty() &&
            (wireHash.size() != depositHash.size() ||
                std::memcmp(wireHash.data(), depositHash.data(), wireHash.size()) != 0))
            [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::invalid_argument("Web3 deposit transaction hash mismatch"));
        }

        auto rebuilt = decoded.takeToTarsTransaction();
        auto& mutableInner = impl->mutableInner();
        mutableInner.data = std::move(rebuilt.data);
        mutableInner.web3TypedTxKind = rebuilt.web3TypedTxKind;
        mutableInner.sourceHash = std::move(rebuilt.sourceHash);
        mutableInner.sender = std::move(rebuilt.sender);
        mutableInner.mint = std::move(rebuilt.mint);
        mutableInner.isSystemTransaction = rebuilt.isSystemTransaction;
        mutableInner.extraTransactionHash.assign(depositHash.begin(), depositHash.end());
        mutableInner.attribute = 0;
        mutableInner.extraData.clear();
        mutableInner.dataHash.clear();
        mutableInner.signature.clear();
        return;
    }

    if (decoded.type == bcos::rpc::TransactionType::Deposit) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument("Unexpected deposit transaction type"));
    }

    bcos::crypto::HashType recomputed;
    auto const hashStatus =
        computeAndVerifySignedWeb3Hash(*impl, recomputed, rejectWireHashMismatch);
    if (hashStatus == Web3CanonicalHashStatus::InvalidSignatureOrEnvelope) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(
            std::invalid_argument("Invalid Web3 transaction envelope or signature"));
    }
    if (hashStatus == Web3CanonicalHashStatus::WireHashMismatch) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(std::invalid_argument("Web3 transaction hash mismatch"));
    }

    applySignedWeb3Projection(*impl, std::move(decoded), recomputed);
}
}  // namespace bcostars::protocol
