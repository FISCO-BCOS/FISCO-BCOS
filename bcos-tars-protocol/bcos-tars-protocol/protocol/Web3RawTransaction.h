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
 * @file Web3RawTransaction.h
 * @brief Reassembly of full signed raw Ethereum transaction bytes
 */

#pragma once

#include <bcos-crypto/interfaces/crypto/CommonType.h>
#include <bcos-utilities/Common.h>
#include <cstdint>

namespace bcos::protocol
{
class Transaction;
}

namespace bcos::rpc
{
class Web3Transaction;
}

namespace bcostars::protocol
{
class TransactionImpl;

/// Result of recomputing and verifying a signed Web3 transaction's canonical hash.
enum class Web3CanonicalHashStatus : uint8_t
{
    Ok = 0,
    InvalidSignatureOrEnvelope,
    WireHashMismatch,
};

/// Reassemble the full signed raw transaction bytes (EIP-2718 typed envelope or legacy
/// RLP list) from the signing payload (Transaction::extraTransactionBytes()) and the
/// 65-byte r||s||yParity signature (Transaction::signatureData()).
///
/// This is the byte-splice introduced for the canonical Web3 txHash recompute (FIB-New1);
/// keccak256 of the returned bytes is that canonical hash. The Engine API getPayload path
/// uses the returned bytes directly as the transaction wire form.
///
/// Throws std::invalid_argument when the payload is not a decodable Web3 signing payload
/// or the signature is not 65 bytes.
bcos::bytes reassembleWeb3RawTransaction(
    bcos::bytesConstRef payload, bcos::bytesConstRef signature);

/// Decode a Web3 transaction payload (signing preimage or sealed envelope) into @p out
/// from a local copy so the caller's signed buffer is never mutated.
bool decodeWeb3TransactionPayload(bcos::bytesConstRef payload, bcos::rpc::Web3Transaction& out);

/// Recompute keccak256(reassembleWeb3RawTransaction(payload, signature)) for a signed Web3
/// transaction and, when @p rejectWireHashMismatch is true, verify that any non-empty wire
/// `extraTransactionHash` matches @p outHash. Does not mutate @p impl.
Web3CanonicalHashStatus computeAndVerifySignedWeb3Hash(TransactionImpl const& impl,
    bcos::crypto::HashType& outHash, bool rejectWireHashMismatch = true);

/// Project a decoded signed Web3 transaction and its verified canonical hash onto all
/// unauthenticated Tars mirror fields of @p impl (`data`, `web3TypedTxKind`,
/// `extraTransactionHash`, and clearing `attribute`, `extraData`, `dataHash`, `sourceHash`,
/// `mint`, `isSystemTransaction`) while preserving `signature`, `importTime`, `sender`,
/// `type`, and `extraTransactionBytes`.
void applySignedWeb3Projection(TransactionImpl& impl, bcos::rpc::Web3Transaction&& decoded,
    bcos::crypto::HashType const& canonicalHash);

/// Rebuild a Web3 transaction's unauthenticated tars mirror fields from its authoritative
/// RLP envelope (`extraTransactionBytes`) before execution or verification.
///
/// - BCOSTransaction (type 0): no-op.
/// - Unknown outer type: throws std::invalid_argument.
/// - Web3Transaction (type 1): decodes `extraTransactionBytes` (signing preimage, sealed
///   EIP-2718/legacy wire envelope, or OP-Stack 0x7e deposit envelope), validates canonical
///   txHash consistency against any non-empty wire `extraTransactionHash` when
///   `rejectWireHashMismatch` is true, and overwrites all unauthenticated tars mirror fields
///   (`data`, `web3TypedTxKind`, `extraTransactionHash`, `attribute`, `extraData`, `dataHash`,
///   and deposit metadata) from the decoded envelope while preserving `signature`, `importTime`,
///   `type`, `extraTransactionBytes`, and (for signed Web3 transactions) `sender`.
///
/// On error, throws std::invalid_argument without mutating `tx`.
void normalizeWeb3TransactionForExecution(
    bcos::protocol::Transaction& tx, bool rejectWireHashMismatch = true);

}  // namespace bcostars::protocol
