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
 * @file ViewNodeStorage.h
 * @brief ViewNodeStorage — the trie-node plane of the execute view: buildAndCollect's node
 *        reads and writes expressed as ordinary "/mpt/" state rows on the SAME view
 *        executeBlock writes into (spec §5.6).
 *        Moved here from transaction-scheduler/MPTNodeStorage.h so every MPT state-root
 *        producer (BaselineScheduler, EthereumBlockVerifier, EngineServiceImpl, OpScheduler)
 *        shares the one adapter without a transaction-scheduler dependency; the old header
 *        remains as a namespace-alias shim.
 */
#pragma once

#include "NodeStorageCodec.h"
#include <bcos-framework/storage/Entry.h>
#include <bcos-framework/storage2/Storage.h>
#include <bcos-storage/KeyPrefixes.h>
#include <bcos-task/Task.h>
#include <bcos-utilities/Common.h>
#include <bcos-utilities/FixedBytes.h>
#include <memory>
#include <optional>
#include <ranges>
#include <utility>
#include <vector>

namespace bcos::ledger::mpt
{

/// The trie-node storage the execute path hands to buildAndCollect: a thin adapter mapping the
/// builder's (h256 → RLP bytes) contract onto ordinary state rows of the block's execute view
/// — StateKey{"/mpt/", digest} → Entry(RLP) (KeyPrefixes.h::mptNodeStateKey).
///
///  - node WRITES (buildAndCollect's end-of-build flush) land in the view's TOP mutable
///    layer, the same layer the block's flat-state delta lives in;
///  - node READS resolve through the FULL view (mutable → immutable pending layers → cache →
///    backend), the same mechanism readFlatAccountMeta uses for flat parent reads.
///
/// Everything the retired MPTNodeOverlay implemented by hand now falls out of the view's
/// layering:
///  - pipeline visibility: block N+1's fork() carries block N's not-yet-committed mutable
///    layer as an immutable layer, node rows included — no pending-delta snapshot, and the
///    shared_ptr layer chain keeps a layer readable across a concurrent commit-side pop;
///  - rollback: dropping a block's layer drops its node rows with it;
///  - commit atomicity: without pruning, node rows sit in the back layer and merge with flat
///    state in one WriteBatch. With pruning, the commit helper replaces the provisional rows
///    in place and also supplies the final rows through prewriteStorage in that same batch.
///
/// Ordering inside one build is safe by construction: the flush runs after the delta scan
/// completes, and a stray "/mpt/" row can never be classified as account state because
/// parseAccountTable() only accepts the two account-table shapes — "/apps/<40 hex>" and
/// "/s/<20 raw bytes>" (pinned by the stray-row test in TestMPTSchedulerWiring.cpp).
template <class View>
class ViewNodeStorage
{
public:
    using Key = bcos::h256;
    using Value = bcos::bytes;

    explicit ViewNodeStorage(View& view) : m_view(std::addressof(view)) {}

    task::Task<std::optional<bcos::bytes>> readOne(bcos::h256 key)
    {
        auto entry = co_await storage2::readOne(*m_view, storage2::mptNodeStateKey(key));
        if (!entry)
        {
            co_return std::nullopt;
        }
        auto raw = entry->get();
        co_return decodeStoredNode(raw).rlp;
    }

    task::Task<std::vector<std::optional<bcos::bytes>>> readSome(std::ranges::input_range auto keys)
    {
        // One batched read through the view rather than a coroutine round-trip per node: a
        // block's build resolves thousands of parent nodes.
        auto entries = co_await storage2::readSome(
            *m_view, keys | std::ranges::views::transform(
                                [](auto const& key) { return storage2::mptNodeStateKey(key); }));

        std::vector<std::optional<bcos::bytes>> values;
        values.reserve(entries.size());
        for (auto const& entry : entries)
        {
            if (!entry)
            {
                values.emplace_back(std::nullopt);
                continue;
            }
            auto raw = entry->get();
            values.emplace_back(decodeStoredNode(raw).rlp);
        }
        co_return values;
    }

    task::Task<void> writeOne(bcos::h256 key, bcos::bytes value)
    {
        storage::Entry entry;
        entry.set(encodeStoredNode(bcos::ref(value), 1));
        co_await storage2::writeOne(
            mutableStorage(*m_view), storage2::mptNodeStateKey(key), std::move(entry));
    }

    task::Task<void> writeSome(std::ranges::input_range auto keyValues)
    {
        // One batched write into the top mutable layer, same reason as readSome above. The
        // RLP is COPIED into each row's Entry, never moved out: flushTrieNodes hands const
        // references and MPTDeltaLayer::newNodes must stay intact for the CommitObserver.
        co_await storage2::writeSome(
            mutableStorage(*m_view), keyValues | std::ranges::views::transform([](auto&& keyValue) {
                auto const& [key, value] = keyValue;
                storage::Entry entry;
                entry.set(encodeStoredNode(bcos::ref(value), 1));
                return std::make_pair(storage2::mptNodeStateKey(key), std::move(entry));
            }));
    }

private:
    View* m_view;
};

}  // namespace bcos::ledger::mpt
