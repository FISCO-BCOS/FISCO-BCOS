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
 * @file CommitObserver.h
 * @brief Post-commit hook over the block's MPTDeltaLayer — the pathdb pruning seam (spec §4.8)
 */
#pragma once

#include "MPTDeltaLayer.h"
#include <bcos-framework/protocol/ProtocolTypeDef.h>
#include <bcos-framework/storage2/AnyStorage.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-task/Task.h>
#include <bcos-utilities/FixedBytes.h>
#include <functional>
#include <optional>
#include <vector>

namespace bcos::ledger::mpt
{

/// One block's pruning rows, exchanged between the observer and the execution flow. Node upserts
/// carry the original node RLP with its inline count/deadline; deletions remove expired rows;
/// queue upserts/deletions update the persistent deadline index. They are applied to the block's
/// private mutable layer before publication and merge with the block data in one WriteBatch.
struct PruneRowBatch
{
    std::vector<std::pair<bcos::executor_v1::StateKey, bcos::storage::Entry>> upserts;
    std::vector<bcos::executor_v1::StateKey> deletions;
    std::vector<std::pair<bcos::executor_v1::StateKey, bcos::storage::Entry>> queueUpserts;
    std::vector<bcos::executor_v1::StateKey> queueDeletions;
};

using PruneStateView =
    bcos::storage2::AnyStorage<bcos::executor_v1::StateKey, bcos::executor_v1::StateValue>;

/// The seam for the pathdb pruning spec (§4.8): pruning subscribes to every block's node delta
/// without the commit flow knowing pruning exists. MPTPruner is the live implementation.
class CommitObserver
{
public:
    CommitObserver() = default;
    virtual ~CommitObserver() = default;

    /// The stateRoot of block @p n (nullopt when that block's header is unavailable),
    /// shared by the rollback hook below and MPTPruner's startup rebuild.
    using StateRootLookup =
        std::function<bcos::task::Task<std::optional<bcos::h256>>(bcos::protocol::BlockNumber)>;

    /// Timing contract (spec §5.6): the commit flow calls this AFTER the block's WriteBatch
    /// has landed on disk and BEFORE lastCommittedBlockNumber advances, so the delta the
    /// observer sees is exactly the persisted state. Runs on the commit path — implementations
    /// must not throw and must not block on slow work.
    virtual void onCommit(bcos::protocol::BlockNumber blockNumber, MPTDeltaLayer const& delta) = 0;

    /// Execution-time counterpart of onCommit. parentView is the exact parent chain, excluding
    /// the current block's provisional rows. The implementation only reads it and returns
    /// absolute final rows; the caller applies them to the still-private block layer before
    /// publication. No commit-time recalculation or observer-owned staged overlay is required.
    virtual bcos::task::Task<PruneRowBatch> coPreparePruneRows(PruneStateView& /*parentView*/,
        bcos::protocol::BlockNumber /*blockNumber*/, MPTDeltaLayer const& /*delta*/)
    {
        co_return {};
    }

    /// Whether this observer consumes MPTDeltaLayer::refCountDeltas (the pruning reference
    /// tally). The execute path consults this at build time: when false, mergeNodeDelta skips
    /// the per-hash tally entirely and the delta's refCountDeltas arrives empty — so a
    /// non-counting observer must also leave coPreparePruneRows at the default (the empty batch),
    /// because the pruner's set-based fallback reading of an untallied delta would over-count.
    /// NoopCommitObserver keeps the default; MPTPruner overrides it to true.
    virtual bool needsRefCountDeltas() const noexcept { return false; }

    /// EL-mode shallow-reorg hook (EthereumChainRollback.h): called on the commit path AFTER a
    /// rollback to @p newHead has landed (its WriteBatch merged), so the observer can re-sync
    /// whatever in-memory state it derives from the committed chain. @p stateRootAt resolves
    /// post-rollback state roots (every queried block is <= newHead, whose rows the rollback
    /// keeps). The default is a no-op — an observer that keeps no per-chain state (Noop) has
    /// nothing to rebuild. MAY throw: a failed rebuild must surface to the rollback caller and
    /// leave the observer refusing later execution until initialization is restarted explicitly.
    virtual bcos::task::Task<void> coOnRollback(
        bcos::protocol::BlockNumber /*newHead*/, StateRootLookup /*stateRootAt*/)
    {
        co_return;
    }

protected:
    // Protected, not public: derived observers keep their own defaults, but outside code cannot
    // slice a CommitObserver through a base reference (Core Guidelines C.67).
    CommitObserver(CommitObserver const&) = default;
    CommitObserver(CommitObserver&&) = default;
    CommitObserver& operator=(CommitObserver const&) = default;
    CommitObserver& operator=(CommitObserver&&) = default;
};

/// The default observer until the pruning spec lands: receives and ignores every delta.
class NoopCommitObserver : public CommitObserver
{
public:
    void onCommit(
        bcos::protocol::BlockNumber /*blockNumber*/, MPTDeltaLayer const& /*delta*/) override
    {}
};

}  // namespace bcos::ledger::mpt
