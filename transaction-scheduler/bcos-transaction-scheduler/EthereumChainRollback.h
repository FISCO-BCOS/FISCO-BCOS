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
 * @file EthereumChainRollback.h
 * @brief EL-mode shallow-reorg support: a per-block rollback journal plus the executor
 *        that rewinds the committed state from head h back to a target r within the
 *        configured reorg window.
 *
 * Design (Phase 3 of the EL-mode reorg plan):
 *  - Journal: the commit of every block N writes ONE row into SYS_ROLLBACK_JOURNAL
 *    (key = block number) recording the PRE-BLOCK value of every row the executed view
 *    dirtied (absent = the row did not exist). This includes complete "/mpt/" rows, so
 *    node RLP, inline count/deadline and physically deleted nodes can all be restored
 *    without a reachability rebuild. Prune metadata and queue rows are journaled too.
 *    The two SYS_CURRENT_STATE counters are bumped by the ledger prewrite OUTSIDE the
 *    executed view, so their pre-block values are appended unconditionally. The journal
 *    row lands in the SAME WriteBatch as the block data.
 *  - Format: version 1 journals contain MPT preimages. Legacy unversioned journals remain
 *    decodable, but pruning-enabled rollback refuses them during read-only preflight;
 *    treating them as complete could restore flat state while retaining abandoned counts.
 *    Startup rebuilds and garbage sweeps mutate MPT storage outside block journals, so they
 *    delete all existing journals before the first MPT write. New blocks re-arm rollback.
 *  - Retention: the commit of block N deletes journal row N - reorgWindow. Rolling back
 *    to r needs journals r+1..head, so the deepest supported target is head - reorgWindow.
 *    Full MPT preimages make this independent of mpt_prune_window: nodes deleted after r
 *    are restored from the same journals even when their original pruning window elapsed.
 *  - Rollback: a read-only preflight then ONE MutableStorage batch merged straight into
 *    the backends via mergeToBackends. The oldest journaled value of every touched row
 *    wins (lowest block first), current_number becomes r, and the rolled-back blocks'
 *    number-keyed ledger rows are deleted. Restoring MPT and flat state in one durable
 *    batch leaves no post-rollback rebuild window. The caller clears the volatile cache
 *    afterwards. SYS_HASH_2_TX / SYS_HASH_2_RECEIPT stay because they are content-addressed.
 */
#pragma once

#include "bcos-codec/rlp/RLPDecode.h"
#include "bcos-codec/rlp/RLPEncode.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/storage/Entry.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-storage/KeyPrefixes.h"
#include "bcos-task/Task.h"
#include <boost/throw_exception.hpp>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace bcos::scheduler_v1
{

/// One journaled row: the pre-block value of (table, key); nullopt oldValue = the row did
/// not exist before the block, so a rollback DELETES it.
struct RollbackJournalEntry
{
    std::string table;
    std::string key;
    std::optional<bcos::bytes> oldValue;
};

/// ADL hooks so the shared RLP codec (bcos-codec/rlp) handles RollbackJournalEntry inside
/// vectors/optionals: an entry encodes as the list [table, key, oldValue?] — the optional
/// is simply absent from the list tail when the row did not exist.
inline size_t length(RollbackJournalEntry const& entry) noexcept
{
    return bcos::codec::rlp::length(entry.table, entry.key, entry.oldValue);
}
inline void encode(bcos::bytes& to, RollbackJournalEntry const& entry) noexcept
{
    bcos::codec::rlp::encode(to, entry.table, entry.key, entry.oldValue);
}
inline void decode(bcos::bytesRef& from, RollbackJournalEntry& entry)
{
    bcos::codec::rlp::decode(from, entry.table, entry.key, entry.oldValue);
}

inline constexpr uint64_t kRollbackJournalVersion = 1;

/// One block's journal: every dirtied row's absolute pre-block value, plus the two ledger
/// counters' pre-block values. Version 1 proves the capture included the MPT tables;
/// includesMPT is false only for a decoded legacy journal.
struct RollbackJournal
{
    std::vector<RollbackJournalEntry> entries;
    bool includesMPT = false;
};

inline bcos::bytes encodeRollbackJournal(RollbackJournal const& journal)
{
    bcos::bytes out;
    bcos::codec::rlp::encode(out, kRollbackJournalVersion, journal.entries);
    return out;
}

/// @throws bcos::codec::rlp::RlpDecodeException on malformed or unsupported input — a
///         corrupted journal row is local disk corruption, surfaced to the rollback caller.
inline RollbackJournal decodeRollbackJournal(bcos::bytesConstRef encoded)
{
    RollbackJournal journal;
    bcos::bytesRef input(const_cast<bcos::byte*>(encoded.data()), encoded.size());
    auto const header = bcos::codec::rlp::decodeHeader(input);
    if (header.isList && header.payloadLength > 0 && input[0] < bcos::codec::rlp::LIST_HEAD_BASE)
    {
        uint64_t version = 0;
        bcos::bytesRef versioned(const_cast<bcos::byte*>(encoded.data()), encoded.size());
        bcos::codec::rlp::decode(versioned, version, journal.entries);
        if (!versioned.empty())
        {
            bcos::codec::rlp::throwRlpDecodeError(
                bcos::codec::rlp::UnexpectedListElements, "trailing bytes after rollback journal");
        }
        if (version != kRollbackJournalVersion)
        {
            bcos::codec::rlp::throwRlpDecodeError(bcos::codec::rlp::InvalidFieldset,
                "unsupported rollback journal version " + std::to_string(version));
        }
        journal.includesMPT = true;
        return journal;
    }

    bcos::codec::rlp::decodeExact(encoded, journal.entries);
    return journal;
}

/// Capture every dirty row of the view's top mutable layer, including complete MPT node
/// preimages, plus the two ledger counters the commit's prewrite bumps outside the view.
/// Pre-block values are batch-read from @p committed, a COMMITTED-plane view without
/// in-flight layers. The caller runs on the commit path under the commit mutex.
template <class ViewType, class CommittedStorage>
task::Task<RollbackJournal> captureRollbackJournal(ViewType& view, CommittedStorage& committed)
{
    RollbackJournal journal;
    journal.includesMPT = true;
    auto iterator = co_await bcos::storage2::range(mutableStorage(view));
    while (auto keyValue = co_await iterator.next())
    {
        auto const& [stateKey, dataValue] = *keyValue;
        executor_v1::StateKeyView const keyView{stateKey};
        journal.entries.push_back(RollbackJournalEntry{
            std::string(keyView.m_table), std::string(keyView.m_key), std::nullopt});
    }
    // The counters are bumped by the ledger prewrite (into the prewrite buffer), never
    // through the executed view — append them unconditionally so the rollback can restore
    // them from the DEEPEST rolled-back block's journal.
    journal.entries.push_back(RollbackJournalEntry{std::string(ledger::SYS_CURRENT_STATE),
        std::string(ledger::SYS_KEY_TOTAL_TRANSACTION_COUNT), std::nullopt});
    journal.entries.push_back(RollbackJournalEntry{std::string(ledger::SYS_CURRENT_STATE),
        std::string(ledger::SYS_KEY_TOTAL_FAILED_TRANSACTION), std::nullopt});

    std::vector<executor_v1::StateKey> keys;
    keys.reserve(journal.entries.size());
    for (auto const& entry : journal.entries)
    {
        keys.emplace_back(entry.table, entry.key);
    }
    auto oldEntries = co_await storage2::readSome(committed, keys);
    for (size_t i = 0; i < oldEntries.size(); ++i)
    {
        if (oldEntries[i])
        {
            auto const value = oldEntries[i]->get();
            journal.entries[i].oldValue = bcos::bytes(value.begin(), value.end());
        }
    }
    co_return journal;
}

/// Persist @p journal as block @p blockNumber's row into the commit's prewrite buffer (the
/// same WriteBatch as the block data — the crash-atomicity contract), and prune the row
/// that just left the reorg window (block blockNumber - reorgWindow, when positive).
template <class Storage>
task::Task<void> writeRollbackJournalRows(Storage& prewriteStorage,
    protocol::BlockNumber blockNumber, RollbackJournal const& journal, int64_t reorgWindow)
{
    storage::Entry journalEntry;
    journalEntry.set(encodeRollbackJournal(journal));
    co_await storage2::writeOne(prewriteStorage,
        executor_v1::StateKey{ledger::SYS_ROLLBACK_JOURNAL, std::to_string(blockNumber)},
        std::move(journalEntry));
    auto const expired = blockNumber - reorgWindow;
    if (expired >= 1)
    {
        co_await storage2::removeOne(prewriteStorage,
            executor_v1::StateKey{ledger::SYS_ROLLBACK_JOURNAL, std::to_string(expired)});
    }
}

/// Thrown when a rollback cannot be served: the target is not behind the head, the depth
/// exceeds the reorg window, or a needed journal row is missing (pruned by the window, or
/// never captured — e.g. blocks committed before journaling was wired into every commit
/// lane). The caller classifies this as "reorg too deep — resync", never as a peer
/// fault.
struct RollbackRefused : public std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct RollbackResult
{
    protocol::BlockNumber oldHead;
    protocol::BlockNumber newHead;
};

/// Rewind the committed chain from the current head to @p targetNumber (exclusive of the
/// rolled-back range [targetNumber+1, head]).
///
/// Preflight is fully read-only and refuses LOUDLY (RollbackRefused) before any write;
/// the apply is ONE MutableStorage batch merged via mergeToBackends (no interaction with
/// the pending-layer deque — the caller guarantees it is empty, which the serialized
/// commit path under the verifier's commit mutex provides).
///
/// @tparam GlobalStateStorage MultiLayerStorage-like: fork(false, false)/mergeToBackends()/
///         MutableStorage
template <class GlobalStateStorage>
task::Task<RollbackResult> rollbackCommittedChain(GlobalStateStorage& globalStateStorage,
    protocol::BlockNumber targetNumber, int64_t reorgWindow, bool requireMPTPreimages = true)
{
    auto committed = globalStateStorage.fork(false, false);
    auto const head = co_await ledger::getCurrentBlockNumber(committed, ledger::fromStorage);
    if (targetNumber < 0 || targetNumber >= head)
    {
        BOOST_THROW_EXCEPTION(RollbackRefused{"rollback target " + std::to_string(targetNumber) +
                                              " is not behind the head " + std::to_string(head)});
    }
    auto const depth = head - targetNumber;
    if (reorgWindow <= 0 || depth > reorgWindow)
    {
        BOOST_THROW_EXCEPTION(
            RollbackRefused{"rollback depth " + std::to_string(depth) + " (head " +
                            std::to_string(head) + " -> target " + std::to_string(targetNumber) +
                            ") exceeds the reorg window " + std::to_string(reorgWindow)});
    }

    // Preflight + load: journals targetNumber+1 .. head, every row must be present.
    std::vector<RollbackJournal> journals;
    journals.reserve(static_cast<size_t>(depth));
    for (auto block = targetNumber + 1; block <= head; ++block)
    {
        auto entry = co_await storage2::readOne(committed,
            executor_v1::StateKeyView{ledger::SYS_ROLLBACK_JOURNAL, std::to_string(block)});
        if (!entry)
        {
            BOOST_THROW_EXCEPTION(
                RollbackRefused{"rollback journal missing for block " + std::to_string(block) +
                                " (pruned by the window, or committed without journaling — "
                                "cannot rewind safely)"});
        }
        auto const raw = entry->get();
        auto journal = decodeRollbackJournal(
            bcos::bytesConstRef(reinterpret_cast<bcos::byte const*>(raw.data()), raw.size()));
        if (requireMPTPreimages && !journal.includesMPT)
        {
            BOOST_THROW_EXCEPTION(
                RollbackRefused{"rollback journal for block " + std::to_string(block) +
                                " predates MPT preimages; cannot restore pruning state safely"});
        }
        journals.push_back(std::move(journal));
    }

    typename GlobalStateStorage::MutableStorage batch;

    // Restore the journaled pre-block values, LOWEST block first: the first writer of a
    // key in [target+1, head] order holds the value the target block's state had.
    std::set<executor_v1::StateKey> restored;
    for (auto const& journal : journals)
    {
        for (auto const& entry : journal.entries)
        {
            executor_v1::StateKey stateKey{entry.table, entry.key};
            if (!restored.insert(stateKey).second)
            {
                continue;
            }
            if (entry.oldValue)
            {
                storage::Entry restoreEntry;
                restoreEntry.set(*entry.oldValue);
                co_await storage2::writeOne(batch, std::move(stateKey), std::move(restoreEntry));
            }
            else
            {
                co_await storage2::removeOne(batch, std::move(stateKey));
            }
        }
    }

    // Delete the rolled-back blocks' number-keyed ledger rows. The hash->number row goes
    // too (read the hash first): the Engine API's newPayload idempotence check resolves a
    // known payload through it and would otherwise report VALID for a block the canonical
    // chain no longer contains.
    for (auto block = targetNumber + 1; block <= head; ++block)
    {
        auto const numberStr = std::to_string(block);
        if (auto hashEntry = co_await storage2::readOne(
                committed, executor_v1::StateKeyView{ledger::SYS_NUMBER_2_HASH, numberStr}))
        {
            auto const hashBinary = hashEntry->get();
            co_await storage2::removeOne(
                batch, executor_v1::StateKey{ledger::SYS_HASH_2_NUMBER,
                           std::string_view(hashBinary.data(), hashBinary.size())});
        }
        co_await storage2::removeOne(
            batch, executor_v1::StateKey{ledger::SYS_NUMBER_2_HASH, numberStr});
        co_await storage2::removeOne(
            batch, executor_v1::StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, numberStr});
        co_await storage2::removeOne(
            batch, executor_v1::StateKey{ledger::SYS_NUMBER_2_TXS, numberStr});
        co_await storage2::removeOne(
            batch, executor_v1::StateKey{ledger::SYS_BLOCK_NUMBER_2_NONCES, numberStr});
        co_await storage2::removeOne(
            batch, executor_v1::StateKey{ledger::SYS_NUMBER_2_WITHDRAWALS, numberStr});
        // Locally built blob blocks carry a sidecar row (EthEngineService's commit);
        // leaving it behind would let engine_getBlobsV* serve the orphaned block's
        // blobs for this height after the reorg.
        co_await storage2::removeOne(
            batch, executor_v1::StateKey{ledger::SYS_NUMBER_2_BLOBS, numberStr});
        co_await storage2::removeOne(
            batch, executor_v1::StateKey{ledger::SYS_ROLLBACK_JOURNAL, numberStr});
    }

    // The head itself.
    storage::Entry numberEntry;
    numberEntry.set(std::to_string(targetNumber));
    co_await storage2::writeOne(batch,
        executor_v1::StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER},
        std::move(numberEntry));

    co_await globalStateStorage.mergeToBackends(batch);
    co_return RollbackResult{.oldHead = head, .newHead = targetNumber};
}

}  // namespace bcos::scheduler_v1
