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
 */
#pragma once

#include <bcos-framework/ledger/Ledger.h>
#include <bcos-framework/protocol/BlockFactory.h>
#include <bcos-framework/storage2/StorageTreeErrors.h>
#include <bcos-ledger/LedgerMethods.h>
#include <bcos-rlp-protocol/BlockHeaderHash.h>
#include <bcos-rlp-protocol/EthBlockHeader.h>
#include <bcos-task/Task.h>
#include <algorithm>
#include <array>
#include <limits>
#include <optional>
#include <ranges>
#include <string_view>
#include <utility>
#include <vector>

namespace bcos::scheduler_v1
{
template <class GlobalStateStorage>
concept VersionedStorage =
    requires(GlobalStateStorage& storage, typename GlobalStateStorage::NodeId const& id) {
        storage.viewAt(id);
        storage.finalizedView();
        storage.activeViewSnapshot(id);
        storage.finalizedViewSnapshot();
        storage.tryInitializeFinalized(id);
        storage.empty();
    };

template <class GlobalStateStorage>
auto committedView(GlobalStateStorage& storage)
{
    if constexpr (VersionedStorage<GlobalStateStorage>)
    {
        return storage.finalizedView();
    }
    else
    {
        return storage.forkCommitted();
    }
}

inline constexpr std::array<std::string_view, 7> kRollbackNumberKeyedTables{
    ledger::SYS_NUMBER_2_HASH,
    ledger::SYS_NUMBER_2_BLOCK_HEADER,
    ledger::SYS_NUMBER_2_TXS,
    ledger::SYS_BLOCK_NUMBER_2_NONCES,
    ledger::SYS_NUMBER_2_WITHDRAWALS,
    ledger::SYS_NUMBER_2_BLOBS,
    ledger::SYS_ROLLBACK_JOURNAL,
};

template <class View>
task::Task<protocol::BlockHeader::Ptr> readCanonicalHeader(View& view,
    protocol::BlockFactory& blockFactory, protocol::BlockNumber number,
    bcos::crypto::HashType const& expectedHash)
{
    auto entry = co_await storage2::readOne(
        view, executor_v1::StateKeyView{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(number)});
    if (!entry)
    {
        co_return nullptr;
    }
    auto field = entry->get();
    auto header = blockFactory.blockHeaderFactory()->createBlockHeader(
        bcos::bytesConstRef(reinterpret_cast<bcos::byte const*>(field.data()), field.size()));
    if (header->number() != number)
    {
        co_return nullptr;
    }
    auto const actualHash = header->ethBlockVersion() == protocol::EthBlockVersion::NON_ETH &&
                                    !protocol::isOpEthereumBlock(*header) ?
                                protocol::canonicalBlockHash(*header) :
                                protocol::EthBlockHeader::computeHash(*header);
    if (actualHash != expectedHash)
    {
        co_return nullptr;
    }
    co_return header;
}

template <class View>
task::Task<bool> canonicalTipHasNoSurvivingSuccessor(View& view, bcos::protocol::BlockNumber tip)
{
    if (tip < 0)
    {
        co_return false;
    }
    if (tip == std::numeric_limits<bcos::protocol::BlockNumber>::max())
    {
        co_return true;
    }
    auto const key = std::to_string(tip + 1);
    std::vector<executor_v1::StateKey> keys;
    keys.reserve(kRollbackNumberKeyedTables.size());
    for (auto table : kRollbackNumberKeyedTables)
    {
        keys.emplace_back(table, key);
    }
    auto rows = co_await storage2::readSome(view, keys);
    co_return std::ranges::all_of(rows, [](auto const& row) { return !row; });
}

/// Resolve the active parent view for a block whose parent may be a pending candidate or the
/// committed canonical tip. Bootstraps the tree's finalized root once from the backend's canonical
/// tip when it matches parentHash and the tree has no candidates yet. Returns nullopt when the
/// parent is retired, unknown, or disagrees with expectedParentNumber (the supplied parent
/// header's height). Never bootstraps before height and hash mappings all agree and no
/// canonical successor survives above the reported tip.
template <VersionedStorage GlobalStateStorage>
task::Task<std::optional<typename GlobalStateStorage::ViewSnapshot>> viewAtParentSnapshot(
    GlobalStateStorage& storage, protocol::BlockFactory& blockFactory,
    bcos::crypto::HashType parentHash, bcos::protocol::BlockNumber expectedParentNumber)
{
    if (auto snapshot = storage.activeViewSnapshot(parentHash))
    {
        auto const viewNumber =
            co_await ledger::getCurrentBlockNumber(snapshot->view, ledger::fromStorage);
        if (viewNumber != expectedParentNumber)
        {
            co_return std::nullopt;
        }
        co_return std::move(snapshot);
    }

    auto committed = storage.finalizedView();
    std::optional<bcos::protocol::BlockNumber> parentNumber;
    try
    {
        parentNumber = co_await ledger::getBlockNumber(committed, parentHash, ledger::fromStorage);
    }
    catch (boost::bad_lexical_cast const&)
    {
        co_return std::nullopt;
    }
    if (!parentNumber || *parentNumber != expectedParentNumber)
    {
        co_return std::nullopt;
    }
    auto const backendTip = co_await ledger::getCurrentBlockNumber(committed, ledger::fromStorage);
    if (backendTip != expectedParentNumber || !storage.empty())
    {
        co_return std::nullopt;
    }
    auto const canonical =
        co_await ledger::getBlockHash(committed, backendTip, ledger::fromStorage);
    if (!canonical || *canonical != parentHash)
    {
        co_return std::nullopt;
    }
    if (!co_await canonicalTipHasNoSurvivingSuccessor(committed, backendTip))
    {
        co_return std::nullopt;
    }
    if (!co_await readCanonicalHeader(committed, blockFactory, backendTip, parentHash))
    {
        co_return std::nullopt;
    }

    try
    {
        if (!storage.tryInitializeFinalized(parentHash))
        {
            co_return std::nullopt;
        }
    }
    catch (storage2::StorageTreeInitializedError const&)
    {
        co_return std::nullopt;
    }
    auto finalized = storage.finalizedViewSnapshot();
    if (!finalized || finalized->root != parentHash)
    {
        co_return std::nullopt;
    }
    co_return std::move(finalized);
}
}  // namespace bcos::scheduler_v1
