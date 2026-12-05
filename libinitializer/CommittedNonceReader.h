// FISCO BCOS
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <bcos-framework/ledger/EVMAccount.h>
#include <bcos-framework/ledger/LedgerConfig.h>
#include <bcos-framework/ledger/LedgerTypeDef.h>
#include <bcos-framework/storage2/Storage.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-task/Task.h>
#include <bcos-tx-validator/Web3NonceChecker.h>
#include <bcos-utilities/Common.h>
#include <bcos-utilities/DataConvertUtility.h>
#include <bcos-utilities/FixedBytes.h>
#include <boost/lexical_cast.hpp>
#include <boost/throw_exception.hpp>
#include <algorithm>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace bcos::initializer
{
/// Read the committed NONCE row directly from GlobalStateStorage::fork(false, false) (concurrent
/// LRU cache over the committed RocksDB backend, excluding in-flight pending layers). Used by
/// non-OP mempool admission paths that lack txpool's updateNonceCache() commit hook and may advance
/// or roll back nonces.
template <class StorageOwner>
txvalidator::Web3NonceChecker::CommittedNonceReader makeCommittedNonceReader(
    std::shared_ptr<StorageOwner> storageOwner, int executorVersion)
{
    if (!storageOwner)
    {
        throw std::invalid_argument("CommittedNonceReader requires a storage owner");
    }
    const bool ethLane = executorVersion >= ledger::ETHEREUM_EXECUTOR_VERSION;
    // Parameter-form inner coroutine: keeps storageOwner and the copied sender alive in the
    // coroutine frame across co_await even if the caller invokes a temporary function object.
    return [storageOwner = std::move(storageOwner), ethLane](
               std::string_view sender) -> task::Task<std::optional<u256>> {
        return [](std::shared_ptr<StorageOwner> storageOwner, bool ethLane,
                   std::string senderCopy) -> task::Task<std::optional<u256>> {
            auto const table =
                ethLane ? ledger::account::ethLaneAccountTableName(
                              Address{senderCopy, Address::FromBinary, Address::AcquireEqual}) :
                          ledger::account::accountTableName(toHex(senderCopy));
            auto view = storageOwner->storage().fork(false, false);
            auto const entry = co_await storage2::readOne(
                view, executor_v1::StateKeyView{table, ledger::ACCOUNT_TABLE_FIELDS::NONCE});
            if (!entry)
            {
                co_return std::nullopt;
            }
            auto const raw = entry->get();
            if (raw.empty() || !std::all_of(raw.begin(), raw.end(), [](unsigned char c) {
                    return c >= '0' && c <= '9';
                })) [[unlikely]]
            {
                BOOST_THROW_EXCEPTION(
                    std::runtime_error("committed nonce is not a valid non-negative integer: '" +
                                       std::string(raw) + "'"));
            }
            try
            {
                co_return boost::lexical_cast<u256>(raw);
            }
            catch (boost::bad_lexical_cast const&)
            {
                BOOST_THROW_EXCEPTION(
                    std::runtime_error("committed nonce is not a valid non-negative integer: '" +
                                       std::string(raw) + "'"));
            }
        }(storageOwner, ethLane, std::string(sender));
    };
}
}  // namespace bcos::initializer
