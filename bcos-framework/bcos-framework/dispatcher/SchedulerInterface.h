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
 * @brief interface of Scheduler
 * @file SchedulerInterface.h
 * @author: ancelmo
 * @date: 2021-07-27
 */

#pragma once
#include "../ledger/LedgerConfig.h"
#include "../protocol/Block.h"
#include "../transaction-executor/StateKey.h"
#include "SchedulerTypeDef.h"
#include "TransactionTrace.h"
#include "bcos-task/Task.h"
#include <bcos-crypto/interfaces/crypto/CommonType.h>
#include <bcos-utilities/Error.h>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace bcos::storage2
{
template <class Key, class Value>
class AnyStorage;
}

namespace bcos::scheduler
{
class SchedulerInterface
{
public:
    using Ptr = std::shared_ptr<SchedulerInterface>;
    SchedulerInterface() = default;
    virtual ~SchedulerInterface() noexcept = default;

    // by pbft & sync
    virtual void executeBlock(bcos::protocol::Block::Ptr block, bool verify,
        std::function<void(bcos::Error::Ptr, bcos::protocol::BlockHeader::Ptr, bool _sysBlock)>
            callback) = 0;

    // by pbft & sync
    virtual void commitBlock(bcos::protocol::BlockHeader::Ptr header,
        std::function<void(bcos::Error::Ptr, bcos::ledger::LedgerConfig::Ptr)> callback) = 0;

    // by console, query committed committing executing
    virtual void status(
        std::function<void(Error::Ptr, bcos::protocol::Session::ConstPtr)> callback) = 0;

    // by rpc
    virtual void call(protocol::Transaction::Ptr tx,
        std::function<void(Error::Ptr, protocol::TransactionReceipt::Ptr)>) = 0;

    // by rpc: eth_call pinned at a block height (M13.2). The default implementation ignores
    // the height and serves the latest state — byte-for-byte the pre-existing behaviour of
    // every implementation with no historical state to offer (tars SchedulerService, fakes),
    // which is why this is a defaulted method and not a pure one (same pattern as
    // FrontInterface::broadcastMessageByOwnedPayload). BaselineScheduler overrides it
    // with a real execution against the MPT state committed at that block. A distinct name
    // rather than a call() overload: -Woverloaded-virtual (in -Wall, promoted by -Werror)
    // would otherwise fire in every subclass that overrides only the latest-state call().
    virtual void callAtBlock(protocol::Transaction::Ptr tx,
        bcos::protocol::BlockNumber /*blockNumber*/,
        std::function<void(Error::Ptr, protocol::TransactionReceipt::Ptr)> callback)
    {
        call(std::move(tx), std::move(callback));
    }

    using CallStateStorage = storage2::AnyStorage<executor_v1::StateKey, executor_v1::StateValue>;
    using SelectedCall =
        std::function<task::Task<protocol::TransactionReceipt::Ptr>(protocol::Transaction::Ptr)>;

    /// Prepare a dry run against an exact header and retain its state between invocations.
    /// On OP the caller passes the selected branch view; elsewhere the scheduler captures
    /// its committed view. Each invocation starts with a fresh writable overlay.
    virtual task::Task<SelectedCall> prepareCallAtState(
        protocol::BlockHeader::Ptr, std::shared_ptr<CallStateStorage>)
    {
        BOOST_THROW_EXCEPTION(BCOS_ERROR(SchedulerError::InvalidStatus,
            "Selected block state is unavailable for this scheduler"));
        co_return SelectedCall{};
    }

    virtual void traceTransaction(crypto::HashType const&, TraceOptions,
        std::function<void(Error::Ptr, std::shared_ptr<CallTrace>)> callback)
    {
        callback(BCOS_ERROR_PTR(SchedulerError::InvalidStatus,
                     "transaction tracing is unavailable for this scheduler"),
            nullptr);
    }

    // Adopt a verify=false probe as the pending block without re-executing.
    // Default re-runs executeBlock(verify=true); OpScheduler overrides this.
    virtual void adoptProbeAsPending(bcos::protocol::Block::Ptr block,
        std::function<void(bcos::Error::Ptr, bcos::protocol::BlockHeader::Ptr, bool _sysBlock)>
            callback)
    {
        executeBlock(std::move(block), true, std::move(callback));
    }

    // clear all status
    virtual void reset(std::function<void(Error::Ptr)> callback) = 0;
    virtual void getCode(
        std::string_view contract, std::function<void(Error::Ptr, bcos::bytes)> callback) = 0;

    virtual void getABI(
        std::string_view contract, std::function<void(Error::Ptr, std::string)> callback) = 0;

    // One key from the uncommitted pending plane (sealed, not yet commitBlock'd).
    // `number` is the ledger-config / feature-flag height for implementations that
    // need one (BaselineScheduler). The pending rows themselves have no historical
    // block context: OpScheduler discards `number` and reads the committed tip's
    // flags. EthEndpoint currently passes 0.
    virtual task::Task<std::optional<bcos::storage::Entry>> getPendingStorageAt(
        std::string_view address, std::string_view key, bcos::protocol::BlockNumber number) = 0;

    // ---- Unfinalized window (OP Engine lane, D1 方案 A) ----
    // On the OP lane commitBlock ADMITS an executed block into an in-memory window rooted at
    // the finalized (backend) tip; nothing reaches the backend until finalizeUpTo. Same-height
    // siblings coexist; the Engine tracker decides which one is canonical. Schedulers with
    // no window report an unknown block on lookup and reject finalization.

    /// One block of the unfinalized window, as the engine needs it for parent resolution.
    struct UnfinalizedBlock
    {
        bcos::protocol::BlockNumber number = 0;
        bcos::crypto::HashType hash;              // CL-announced hash
        bcos::crypto::HashType parentHash;        // window block or the finalized tip
        bcos::protocol::BlockHeader::Ptr header;  // execution-stamped header
    };

    /// The window entry for @p blockHash, or nullopt when the block is not in the window
    /// (finalized blocks live in the ledger; unknown blocks nowhere).
    virtual std::optional<UnfinalizedBlock> unfinalizedBlock(
        bcos::crypto::HashType const& /*blockHash*/) const
    {
        return std::nullopt;
    }

    /// Merge the window chain from the finalized tip up to @p blockHash (oldest first) into
    /// the backend, then drop every window block that does not descend from it. Callback
    /// error: the target is not in the window / does not descend from the tip, or a merge
    /// failed (blocks merged before the failure stay merged; the window stays consistent).
    virtual void finalizeUpTo(
        bcos::crypto::HashType const& /*blockHash*/, std::function<void(Error::Ptr)> callback)
    {
        callback(BCOS_ERROR_PTR(
            SchedulerError::InvalidStatus, "unfinalized window is unavailable for this scheduler"));
    }

    // for performance, do the things before executing block in executor.
    virtual void preExecuteBlock(bcos::protocol::Block::Ptr block, bool verify,
        std::function<void(Error::Ptr)> callback) = 0;

    virtual void stop() {};
    virtual void setVersion(int version, ledger::LedgerConfig::Ptr ledgerConfig) {};
};
}  // namespace bcos::scheduler
