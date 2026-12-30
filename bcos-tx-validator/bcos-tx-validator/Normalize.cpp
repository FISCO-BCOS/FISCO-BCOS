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
 * @file Normalize.cpp
 * @date 2026/8/25
 */

#include "bcos-tx-validator/Normalize.h"
#include "bcos-framework/engine/RawTransactionDispatch.h"
#include "bcos-framework/protocol/Protocol.h"
#include "bcos-rlp-protocol/Web3Transaction.h"
#include "bcos-tars-protocol/protocol/TransactionImpl.h"
#include "bcos-tars-protocol/protocol/Web3RawTransaction.h"
#include "bcos-utilities/LogStream.h"
#include <algorithm>

using namespace bcos;
using namespace bcos::protocol;

namespace bcos::txvalidator
{
namespace
{
constexpr auto kBcosType = static_cast<uint8_t>(TransactionType::BCOSTransaction);
constexpr auto kWeb3Type = static_cast<uint8_t>(TransactionType::Web3Transaction);
}  // namespace

TransactionStatus normalize(Transaction& tx, BlobPolicy blobPolicy)
{
    // Step 0 -- outer type whitelist. An outer `type` outside the known set is neither a valid
    // BCOS transaction nor something to run Web3 normalization on; letting it through would
    // carry undefined semantics down the whole pipeline.
    auto const outerType = tx.type();
    if (outerType != kBcosType && outerType != kWeb3Type) [[unlikely]]
    {
        return TransactionStatus::Malformed;
    }
    if (outerType == kBcosType)
    {
        // dataHash covers TransactionData (field 1), so the fields the signature protects and
        // the fields execution reads are the same bytes there.
        //
        // It does NOT cover the outer fields. `attribute` (field 5) in particular sits outside
        // it and BlockExecutive reads it to route into the Liquid path and to change DAG
        // scheduling -- the same field this function zeroes for Web3 below. That is a
        // pre-existing exposure for BCOS transactions, not one this module introduces, and it is
        // left alone deliberately: the SDK legitimately sets `attribute` on BCOS transactions,
        // so zeroing it here would break them. Stated rather than papered over.
        return TransactionStatus::None;
    }

    // Step 1 -- classify the SIGNED envelope. Before the decode on purpose: the decoder's
    // magic_enum::enum_cast does not know 0x7e, so a deposit would come back as Malformed rather
    // than TxTypeNotSupported. 0x03 has the opposite problem -- it IS in the enum (EIP4844), so
    // the decoder would happily accept it instead of reporting BlobTxNotAllowed. Neither is
    // fixable by tuning decoder error codes.
    auto const payload = tx.extraTransactionBytes();
    switch (engine::dispatchRawTransaction(payload))
    {
    case engine::RawTransactionKind::Blob:
        // Same classifier and same verdict as the pool-side gate #5520 added, so the same code:
        // on L2 a blob envelope is well-formed and simply never admitted here. On L1 it is
        // admitted, subject to the per-transaction blob bound checked after the decode below.
        if (!blobPolicy.allow)
        {
            return TransactionStatus::BlobTxNotAllowed;
        }
        break;
    case engine::RawTransactionKind::Deposit:
        // Deposits reach a node through the Engine newPayload path, where their trust anchor is
        // sourceHash. One arriving through a transaction pool is forged by construction: it
        // carries no signature and the pool never checks sourceHash.
        //
        // #5520's gate reports this as InvalidChainId, reached through the chainId classifier
        // rather than this one. That is a less accurate answer -- its own comment says deposits
        // have no chainId -- so this reports the type, not a chainId that was never there. The
        // wiring PR that replaces that gate carries the change in observable status.
        return TransactionStatus::TxTypeNotSupported;
    case engine::RawTransactionKind::Unsupported:
        return TransactionStatus::Malformed;
    default:
        break;
    }

    // Step 2 -- require TransactionImpl (non-throwing fail closed).
    //
    // Pointer cast, not a reference cast: normalize() is reachable from admit(), whose contract
    // is "return a status; throw only when the data needed to decide is unavailable". A
    // reference cast against a Transaction that is not the tars implementation (another
    // implementation, a test double) throws std::bad_cast, and neither admit() nor
    // TransactionSync::importDownloadedTxs catches it -- a type mismatch would terminate the
    // process instead of rejecting one transaction. The same pointer is reused for the commit
    // below, so the cast happens once.
    auto* impl = dynamic_cast<bcostars::protocol::TransactionImpl*>(&tx);
    if (impl == nullptr) [[unlikely]]
    {
        // Web3 normalization needs the tars mirror; without it there is nothing to reconcile
        // the signed envelope against, so fail closed rather than admit an unchecked mirror.
        //
        // The only branch here that logs, and the only one that is not about the input: every
        // other rejection returns a distinct status the caller reports. This one means some
        // caller is passing a Transaction implementation this module cannot read, which would
        // otherwise present as every transaction failing as Malformed with nothing to debug.
        BCOS_LOG(WARNING) << LOG_BADGE("TXVALIDATOR")
                          << LOG_DESC("normalize() got a non-tars Transaction; wiring error");
        return TransactionStatus::Malformed;
    }

    // Step 3 -- shared decode from a copy of the signed envelope.
    rpc::Web3Transaction decoded;
    if (!bcostars::protocol::decodeWeb3TransactionPayload(payload, decoded)) [[unlikely]]
    {
        return TransactionStatus::Malformed;
    }

    // Admission-specific L1 blob validation (step 1 let the envelope through): the decoded blob
    // list is the authoritative shape — EIP-4844 requires at least one blob, the per-transaction
    // bound (the blob schedule's max) caps them, and every versioned hash must carry the 0x01
    // (KZG) version byte, the rule evmone reports as INVALID_BLOB_HASH_VERSION. All three run
    // here, at decode time, because the admission chain view has no blob base fee to offer the
    // remaining evmone blob rules — those stay execution-enforced.
    if (decoded.type == rpc::TransactionType::EIP4844)
    {
        if (decoded.blobVersionedHashes.empty())
        {
            // evmone's EMPTY_BLOB_HASHES_LIST, surfaced at admission.
            return TransactionStatus::BlobTxMissingHashes;
        }
        if (decoded.blobVersionedHashes.size() > blobPolicy.maxBlobsPerTransaction)
        {
            return TransactionStatus::Malformed;
        }
        if (std::ranges::any_of(
                decoded.blobVersionedHashes, [](auto const& hash) { return hash[0] != 0x01; }))
        {
            return TransactionStatus::Malformed;
        }
    }

    // Step 4 -- shared canonical hash recompute and wire-hash check. Still no mutation.
    crypto::HashType recomputed;
    if (bcostars::protocol::computeAndVerifySignedWeb3Hash(*impl, recomputed,
            /*rejectWireHashMismatch=*/true) != bcostars::protocol::Web3CanonicalHashStatus::Ok)
        [[unlikely]]
    {
        return TransactionStatus::InvalidSignature;
    }

    // Step 5 -- shared Tars mirror projection.
    bcostars::protocol::applySignedWeb3Projection(*impl, std::move(decoded), recomputed);
    return TransactionStatus::None;
}

}  // namespace bcos::txvalidator
