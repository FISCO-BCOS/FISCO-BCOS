/*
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
 * @file: TransactionStatus.h
 * @author: xingqiangbai
 * @date: 20200608
 */

#pragma once
#include <iostream>
#include <sstream>

namespace bcos
{
struct Exception;
namespace protocol
{
enum class TransactionStatus : int32_t
{
    None = 0,
    Unknown = 1,
    OutOfGasLimit = 2,  ///< Too little gas to pay for the base transaction cost.
    NotEnoughCash = 7,
    BadInstruction = 10,
    BadJumpDestination = 11,
    OutOfGas = 12,    ///< Ran out of gas executing code of the transaction.
    OutOfStack = 13,  ///< Ran out of stack executing code of the transaction.
    StackUnderflow = 14,
    PrecompiledError = 15,
    RevertInstruction = 16,
    ContractAddressAlreadyUsed = 17,
    PermissionDenied = 18,
    CallAddressError = 19,
    GasOverflow = 20,
    ContractFrozen = 21,
    AccountFrozen = 22,
    AccountAbolished = 23,
    ContractAbolished = 24,
    WASMValidationFailure = 32,
    WASMArgumentOutOfRange = 33,
    WASMUnreachableInstruction = 34,
    WASMTrap = 35,
    NonceCheckFail = 10000,  /// txPool related errors
    BlockLimitCheckFail = 10001,
    TxPoolIsFull = 10002,
    Malformed = 10003,
    AlreadyInTxPool = 10004,
    TxAlreadyInChain = 10005,
    InvalidChainId = 10006,
    InvalidGroupId = 10007,
    InvalidSignature = 10008,
    RequestNotBelongToTheGroup = 10009,
    TransactionPoolTimeout = 10010,
    AlreadyInTxPoolAndAccept = 10011,
    OverFlowValue = 10012,
    MaxInitCodeSizeExceeded = 10013,
    SenderNoEOA = 10014,
    InsufficientFunds = 10015,
    BlobTxNotAllowed = 10016,  ///< blob (EIP-4844) txs parse but are never admitted on L2
    /// Envelope type is deposit(0x7e) or reserved, or the type is not yet enabled by the chain's
    /// EVM revision. Blob envelopes have their own code above; they are refused by the same
    /// classifier but the distinction is worth keeping, since a blob is well-formed and simply
    /// not admitted here.
    TxTypeNotSupported = 10017,
    /// EIP-1559/7702: maxPriorityFeePerGas exceeds maxFeePerGas.
    TipGreaterThanFeeCap = 10018,
    /// EIP-7702: a set-code transaction must have a `to` address.
    CreateSetCodeTx = 10019,
    /// EIP-7702: the authorization list must not be empty.
    EmptyAuthorizationList = 10020,
    /// EIP-2681: the sender account nonce has reached 2^64-1.
    NonceHasMaxValue = 10021,
    /// The transaction's fee cap is below the chain's base fee (tx_gas_price).
    FeeCapLessThanBaseFee = 10022,
    /// gasLimit exceeds the per-transaction cap (tx_gas_limit, or the Osaka constant cap).
    MaxGasLimitExceeded = 10023,
    /// A FISCO-native (tars BCOSTransaction) transaction on a chain that carries EIP-2718
    /// envelopes only (executor_version >= ETHEREUM_EXECUTOR_VERSION). It has no envelope an
    /// OP verifier can re-derive, so one inside a block makes that verifier reject the whole
    /// block.
    BcosTxNotAllowed = 10024,
    /// EIP-4844: a blob (type-0x03) transaction must carry a non-empty blobVersionedHashes list
    /// and a `to` address. The empty-hashes case is also what normalize reports for a blob
    /// envelope that decodes without any hashes.
    BlobTxMissingHashes = 10025,
    /// The sender already holds the pool's per-sender maximum of pooled transactions (a new
    /// (sender, nonce) slot was asked for; replacing a held nonce is not counted).
    SenderTxLimitExceeded = 10026,
    /// Replace-by-fee refused: the (sender, nonce) slot is held and the incoming transaction
    /// does not bump every required fee cap, or changes between blob and non-blob form
    /// (geth's ErrReplaceUnderpriced, "replacement transaction underpriced").
    ReplacementUnderpriced = 10027,
    /// The chain head changed between state validation and the pool's atomic insertion check.
    StaleAdmission = 10028,
};

inline std::ostream& operator<<(std::ostream& _out, bcos::protocol::TransactionStatus const& _er)
{
    switch (_er)
    {
    case bcos::protocol::TransactionStatus::None:
        _out << "None";
        break;
    case bcos::protocol::TransactionStatus::OutOfGasLimit:
        _out << "OutOfGasLimit";
        break;
    case bcos::protocol::TransactionStatus::NotEnoughCash:
        _out << "NotEnoughCash";
        break;
    case bcos::protocol::TransactionStatus::BadInstruction:
        _out << "BadInstruction";
        break;
    case bcos::protocol::TransactionStatus::BadJumpDestination:
        _out << "BadJumpDestination";
        break;
    case bcos::protocol::TransactionStatus::OutOfGas:
        _out << "OutOfGas";
        break;
    case bcos::protocol::TransactionStatus::OutOfStack:
        _out << "OutOfStack";
        break;
    case bcos::protocol::TransactionStatus::StackUnderflow:
        _out << "StackUnderflow";
        break;
    case bcos::protocol::TransactionStatus::NonceCheckFail:
        _out << "NonceCheckFail";
        break;
    case bcos::protocol::TransactionStatus::BlockLimitCheckFail:
        _out << "BlockLimitCheckFail";
        break;
    case bcos::protocol::TransactionStatus::PrecompiledError:
        _out << "PrecompiledError";
        break;
    case bcos::protocol::TransactionStatus::RevertInstruction:
        _out << "RevertInstruction";
        break;
    case bcos::protocol::TransactionStatus::ContractAddressAlreadyUsed:
        _out << "ContractAddressAlreadyUsed";
        break;
    case bcos::protocol::TransactionStatus::PermissionDenied:
        _out << "PermissionDenied";
        break;
    case bcos::protocol::TransactionStatus::CallAddressError:
        _out << "CallAddressError";
        break;
    case bcos::protocol::TransactionStatus::GasOverflow:
        _out << "GasOverflow";
        break;
    case bcos::protocol::TransactionStatus::ContractFrozen:
        _out << "ContractFrozen";
        break;
    case bcos::protocol::TransactionStatus::AccountFrozen:
        _out << "AccountFrozen";
        break;
    case TransactionStatus::AccountAbolished:
        _out << "AccountAbolished";
        break;
    case TransactionStatus::ContractAbolished:
        _out << "ContractAbolished";
        break;
    case TransactionStatus::WASMValidationFailure:
        _out << "WASMValidationFailure";
        break;
    case TransactionStatus::WASMArgumentOutOfRange:
        _out << "WASMArgumentOutOfRange";
        break;
    case TransactionStatus::WASMUnreachableInstruction:
        _out << "WASMUnreachableInstruction";
        break;
    case TransactionStatus::WASMTrap:
        _out << "WASMTrap";
        break;
    case bcos::protocol::TransactionStatus::TxPoolIsFull:
        _out << "TxPoolIsFull";
        break;
    case bcos::protocol::TransactionStatus::Malformed:
        _out << "MalformTx";
        break;
    case bcos::protocol::TransactionStatus::AlreadyInTxPool:
        _out << "AlreadyInTxPool";
        break;
    case bcos::protocol::TransactionStatus::TxAlreadyInChain:
        _out << "TxAlreadyInChain";
        break;
    case bcos::protocol::TransactionStatus::InvalidChainId:
        _out << "InvalidChainId";
        break;
    case bcos::protocol::TransactionStatus::BlobTxNotAllowed:
        _out << "BlobTxNotAllowed";
        break;
    case bcos::protocol::TransactionStatus::InvalidGroupId:
        _out << "InvalidGroupId";
        break;
    case bcos::protocol::TransactionStatus::InvalidSignature:
        _out << "InvalidSignature";
        break;
    case bcos::protocol::TransactionStatus::RequestNotBelongToTheGroup:
        _out << "RequestNotBelongToTheGroup";
        break;
    case TransactionStatus::TransactionPoolTimeout:
        _out << "TransactionPoolTimeout";
        break;
    case TransactionStatus::OverFlowValue:
        _out << "OverFlowValue";
        break;
    case TransactionStatus::MaxInitCodeSizeExceeded:
        _out << "MaxInitCodeSizeExceeded";
        break;
    case TransactionStatus::SenderNoEOA:
        _out << "SenderNoEOA";
        break;
    case TransactionStatus::InsufficientFunds:
        _out << "InsufficientFunds";
        break;
    case TransactionStatus::TxTypeNotSupported:
        _out << "TxTypeNotSupported";
        break;
    case TransactionStatus::TipGreaterThanFeeCap:
        _out << "TipGreaterThanFeeCap";
        break;
    case TransactionStatus::CreateSetCodeTx:
        _out << "CreateSetCodeTx";
        break;
    case TransactionStatus::EmptyAuthorizationList:
        _out << "EmptyAuthorizationList";
        break;
    case TransactionStatus::NonceHasMaxValue:
        _out << "NonceHasMaxValue";
        break;
    case TransactionStatus::FeeCapLessThanBaseFee:
        _out << "FeeCapLessThanBaseFee";
        break;
    case TransactionStatus::MaxGasLimitExceeded:
        _out << "MaxGasLimitExceeded";
        break;
    case TransactionStatus::BcosTxNotAllowed:
        _out << "BcosTxNotAllowed";
        break;
    case TransactionStatus::BlobTxMissingHashes:
        _out << "BlobTxMissingHashes";
        break;
    case TransactionStatus::SenderTxLimitExceeded:
        _out << "SenderTxLimitExceeded";
        break;
    case TransactionStatus::ReplacementUnderpriced:
        _out << "ReplacementUnderpriced";
        break;
    case TransactionStatus::StaleAdmission:
        _out << "StaleAdmission";
        break;
    case TransactionStatus::AlreadyInTxPoolAndAccept:
        _out << "AlreadyInTxPoolAndAccept";
        break;
    case TransactionStatus::Unknown:
    default:
        _out << "Unknown";
        break;
    }
    return _out;
}
inline std::string toString(protocol::TransactionStatus const& _status)
{
    std::stringstream stream;
    stream << _status;
    return stream.str();
}

}  // namespace protocol
}  // namespace bcos
