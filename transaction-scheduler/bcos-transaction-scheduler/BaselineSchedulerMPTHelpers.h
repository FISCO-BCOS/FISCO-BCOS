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
 * @file BaselineSchedulerMPTHelpers.h
 * @brief MPT helpers shared by the PBFT baseline scheduler and the engine services.
 *        The feature gates and the XOR fold themselves live in bcos-ledger
 *        (mpt/MPTFeatureGates.h, mpt/StateRoots.h — namespace bcos::ledger::mpt) so every
 *        state-root producer applies the SAME transition rule; this header aliases the
 *        gates into scheduler_v1, forwards the XOR fold, and defines the shared
 *        build/publish/prune helpers (buildMPTStateRootForView,
 *        publishPendingBlockHeaderForMPT, prepareMPTPruneRows).
 */
#pragma once

#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/protocol/BlockFactory.h"
#include "bcos-framework/protocol/BlockHeader.h"
#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-framework/storage/Entry.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include <bcos-ledger/mpt/CommitObserver.h>
#include <bcos-ledger/mpt/MPTDeltaLayer.h>
#include <bcos-ledger/mpt/MPTFeatureGates.h>
#include <bcos-ledger/mpt/StateRoots.h>
#include <bcos-storage/KeyPrefixes.h>
#include <bcos-task/Task.h>
#include <boost/lexical_cast.hpp>

namespace bcos::scheduler_v1
{
using ledger::mpt::shouldBuildMPT;

DERIVE_BCOS_EXCEPTION(InvalidExecutorVersionGenesis);

/// Every lane at or above the Ethereum boundary (executor_version >= ETHEREUM_EXECUTOR_VERSION)
/// is a genesis-only property: it is decided when the chain is created and cannot change
/// afterwards — executor_version must be genesis-bound (activation block 0), and the
/// SystemConfigPrecompiled refuses governance writes crossing the Ethereum lane boundary
/// (>= ETHEREUM_EXECUTOR_VERSION) in both directions. The activation check must start at the
/// Ethereum lane, not at OP: MPTFeatureGates.h, StateRoots.h and MPTPruner.h all treat >=
/// ETHEREUM as "MPT from genesis", so a historical (2, activation != 0) row — writable before
/// compat 3.18 bounded the key — would otherwise boot into MPT-from-genesis over a chain whose
/// history is XOR. A value above the newest declared lane is not a lane of its own:
/// MultiVersionScheduler::setVersion saturates it onto the newest WIRED slot, so boot does not
/// refuse it (and must not, or a chain that wrote such a row before 3.18 could not start to
/// fix it) — what remains here is the lane's own preconditions, which apply to every value at
/// or above ETHEREUM.
inline void validateOpModeGenesisOnly(
    int executorVersion, bcos::protocol::BlockNumber executorVersionActivation)
{
    bool const ethLane = (executorVersion >= bcos::ledger::ETHEREUM_EXECUTOR_VERSION);
    if (ethLane && executorVersionActivation != 0)
    {
        BOOST_THROW_EXCEPTION(
            InvalidExecutorVersionGenesis{} << bcos::errinfo_comment(
                "executor_version is genesis-only at or above the Ethereum lane (activation "
                "block " +
                std::to_string(executorVersionActivation) +
                " != 0); every MPT gate reads executor_version >= 2 as MPT-from-genesis, so "
                "this row would fold a chain with XOR history into an MPT. The row could only "
                "have been written by governance before compatibility_version 3.18. Recovery: "
                "start the previous binary and set executor_version back to the legacy value "
                "the chain ran with (0 or 1) — writes below the Ethereum lane stay legal at "
                "every compatibility version — then upgrade again. If no binary can land that "
                "write, restore from a backup taken before the row was written"));
    }
}

/// XOR fold over flat storage — the legacy (non-MPT) state-root path, shared by the PBFT
/// scheduler and the engine service. The implementation lives in bcos-ledger
/// (ledger::mpt::computeLegacyStateRoot, StateRoots.h) so every producer folds the same way
/// (BOTH callers must pass @p features to Entry::hash: the v3.17 bugfix flag
/// bugfix_statestorage_hash_v3_17 changes the digest); this alias keeps the scheduler_v1
/// spelling the engine services use.
template <class StorageType>
task::Task<h256> xorStateRoot(StorageType& storage, uint32_t blockVersion,
    crypto::Hash const& hashImpl, ledger::Features const& features)
{
    co_return co_await ledger::mpt::computeLegacyStateRoot(
        storage, blockVersion, hashImpl, features);
}

/// Backwards-compatible name for xorStateRoot, kept for the FIB-99/FIB-105 state-root tests.
template <class StorageType>
task::Task<h256> calculateStateRoot(StorageType& storage, uint32_t blockVersion,
    crypto::Hash const& hashImpl, ledger::Features const& features)
{
    co_return co_await xorStateRoot(storage, blockVersion, hashImpl, features);
}

/// Build an Ethereum MPT state root over @p view. The parent-root rule is single-sourced in
/// bcos-ledger (ledger::mpt::parentStateRootFor, StateRoots.h): the parent's committed state
/// root is read only when the parent itself built an MPT, so an activation-boundary parent
/// (XOR root) starts the build from the empty trie.
///
/// @param trackRefCounts  forwarded to buildAndCollect: false skips the per-hash
///                        refCountDeltas tally for callers whose commit path never reads it.
///                        Pass the commit observer's needsRefCountDeltas() (the PBFT scheduler
///                        and the engine services both do). Defaults to false so a producer
///                        that forgets to wire its observer through fails LOUD — the pruner's
///                        empty-refCountDeltas check (MPTPruner::coPreparePruneRows) throws on
///                        the first pruned block — instead of silently tallying with no
///                        consumer.
template <class ViewType>
task::Task<ledger::mpt::MPTDeltaLayer> buildMPTStateRootForView(ViewType& view,
    protocol::BlockHeader const& blockHeader, ledger::LedgerConfig const& ledgerConfig,
    protocol::BlockFactory& blockFactory, bool trackRefCounts = false)
{
    h256 parentStateRoot =
        co_await ledger::mpt::parentStateRootFor(view, ledgerConfig.executorVersion(),
            ledgerConfig.features(), blockHeader.number(), blockFactory);
    co_return co_await ledger::mpt::computeMptStateDelta(
        view, parentStateRoot, ledgerConfig, trackRefCounts);
}

/// Publish the header under SYS_NUMBER_2_BLOCK_HEADER so the next block's MPT build can read
/// the parent's committed state root through the view.
///
/// NOT byte-equivalent to a fully signed header when called at execute time: the engine calls
/// it before receiptsRoot / txsRoot / gasUsed are set and before the hash is computed, so the
/// row carries defaults for those fields. Two facts make that safe, and any new reader must
/// re-check them: (1) the only reader before the commit overwrites the row is the next
/// block's parent-stateRoot lookup, which needs only stateRoot; (2) the commit's prewrite
/// layer merges after the block layer, so the signed header wins in the backend.
template <class ViewType>
task::Task<void> publishPendingBlockHeaderForMPT(
    ViewType& view, protocol::BlockHeader const& header)
{
    if (header.number() == 0)
    {
        co_return;
    }
    auto blockNumberStr = boost::lexical_cast<std::string>(header.number());
    bytes headerBuffer;
    header.encode(headerBuffer);
    storage::Entry headerEntry;
    headerEntry.set(std::move(headerBuffer));
    co_await storage2::writeOne(view,
        executor_v1::StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, blockNumberStr},
        std::move(headerEntry));
}

/// The pre-commit pruning hook, shared by every producer that lands an MPT delta (the PBFT
/// BaselineScheduler::coCommitBlock and the engine services' newPayload commit): the observer
/// turns the block's delta into node/metadata upserts, expired deletions and queue changes,
/// applied to @p prewriteStorage so they land in the SAME WriteBatch as the block data
/// (CommitObserver.h explains the crash-atomicity contract). The NoopCommitObserver default returns
/// an empty batch, so a node without pruning configured pays nothing.
///
/// SERIALIZATION CONTRACT: MPTPruner stages the block's counting work on a single shared
/// overlay between this call and the matching CommitObserver::onCommit, so the caller must
/// hold its commit mutex across [prepareMPTPruneRows -> merge -> onCommit] and thereby
/// serialize the triple against every other commit (BaselineScheduler::m_commitMutex, the
/// engine services' m_commitMutex). A commit that fails before onCommit simply re-runs this
/// helper on retry — the staged overlay is discarded and re-derived (idempotent).
template <class MutableStorageType>
task::Task<void> applyMPTPruneRows(
    ledger::mpt::PruneRowBatch pruneRows, MutableStorageType& prewriteStorage)
{
    if (!pruneRows.upserts.empty())
    {
        co_await storage2::writeSome(prewriteStorage, std::move(pruneRows.upserts));
    }
    if (!pruneRows.deletions.empty())
    {
        // The mutable layer is LOGICAL_DELETION: removeSome writes tombstones that the
        // merge turns into physical deletes in the backend's WriteBatch (and removals
        // in the cache fan-out).
        co_await storage2::removeSome(prewriteStorage, std::move(pruneRows.deletions));
    }
    if (!pruneRows.queueUpserts.empty())
    {
        co_await storage2::writeSome(prewriteStorage, std::move(pruneRows.queueUpserts));
    }
    if (!pruneRows.queueDeletions.empty())
    {
        co_await storage2::removeSome(prewriteStorage, std::move(pruneRows.queueDeletions));
    }
}

template <class MutableStorageType>
task::Task<void> prepareMPTPruneRows(ledger::mpt::CommitObserver& commitObserver,
    protocol::BlockNumber blockNumber, ledger::mpt::MPTDeltaLayer const& mptDelta,
    MutableStorageType& prewriteStorage)
{
    auto pruneRows = co_await commitObserver.coPreparePruneRows(blockNumber, mptDelta);
    co_await applyMPTPruneRows(std::move(pruneRows), prewriteStorage);
}

/// Variant for the block's own mutable state layer. When the prepared batch contains a final row
/// for every new node, both the published layer and prewriteStorage receive that final row. The
/// layer stays readable by later blocks and a queued-layer drain cannot restore count=1, while
/// prewriteStorage keeps the current block's rows atomic even when FIFO merge pairs it with an
/// older layer. Observers returning an empty or partial batch keep the provisional rows.
template <class StateLayerType, class MutableStorageType>
task::Task<void> prepareMPTPruneRowsForMerge(ledger::mpt::CommitObserver& commitObserver,
    protocol::BlockNumber blockNumber, ledger::mpt::MPTDeltaLayer const& mptDelta,
    StateLayerType& stateLayer, MutableStorageType& prewriteStorage)
{
    auto pruneRows = co_await commitObserver.coPreparePruneRows(blockNumber, mptDelta);
    bool replaceProvisional = commitObserver.needsRefCountDeltas() && !mptDelta.newNodes.empty();
    std::unordered_set<bcos::executor_v1::StateKey> newNodeKeys;
    if (replaceProvisional)
    {
        std::unordered_set<bcos::executor_v1::StateKey> finalRows;
        finalRows.reserve(pruneRows.upserts.size());
        for (auto const& [key, value] : pruneRows.upserts)
        {
            finalRows.insert(key);
        }
        newNodeKeys.reserve(mptDelta.newNodes.size());
        for (auto const& [hash, raw] : mptDelta.newNodes)
        {
            auto key = bcos::storage2::mptNodeStateKey(hash);
            newNodeKeys.insert(key);
            if (!finalRows.contains(key))
            {
                replaceProvisional = false;
                break;
            }
        }
    }
    if (replaceProvisional)
    {
        std::vector<std::pair<bcos::executor_v1::StateKey, bcos::storage::Entry>> finalLayerRows;
        finalLayerRows.reserve(newNodeKeys.size());
        for (auto const& row : pruneRows.upserts)
        {
            if (newNodeKeys.contains(row.first))
            {
                finalLayerRows.push_back(row);
            }
        }
        co_await storage2::writeSome(stateLayer, std::move(finalLayerRows));
    }
    co_await applyMPTPruneRows(std::move(pruneRows), prewriteStorage);
}

}  // namespace bcos::scheduler_v1
