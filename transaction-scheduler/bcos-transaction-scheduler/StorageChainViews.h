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
#include <bcos-framework/storage2/StorageTreeErrors.h>
#include <bcos-ledger/LedgerMethods.h>
#include <bcos-task/Task.h>
#include <optional>
#include <utility>
#include <vector>

namespace bcos::scheduler_v1
{
template <class GlobalStateStorage>
concept VersionedStorage =
    requires(GlobalStateStorage& storage, typename GlobalStateStorage::NodeId const& id,
        std::vector<typename GlobalStateStorage::LayerPtr> layers) {
        storage.viewAt(id);
        storage.activeViewAt(id);
        storage.activeViewSnapshot(id);
        storage.attach(id, id, std::move(layers));
        storage.attach(id, id, std::move(layers), std::optional<uint64_t>{});
        storage.finalizeUpTo(id);
        storage.finalizeUpToWithExtraLayers(id, std::move(layers));
        storage.pathTo(id);
        storage.size();
        storage.empty();
        storage.finalizedView();
        storage.finalizedViewSnapshot();
        storage.tryInitializeFinalized(id);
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

template <VersionedStorage GlobalStateStorage>
task::Task<std::optional<typename GlobalStateStorage::ViewSnapshot>> viewAtParentSnapshot(
    GlobalStateStorage& storage, bcos::crypto::HashType parentHash)
{
    if (auto snapshot = storage.activeViewSnapshot(parentHash))
    {
        co_return std::move(snapshot);
    }

    auto committed = storage.finalizedView();
    auto const parentNumber =
        co_await ledger::getBlockNumber(committed, parentHash, ledger::fromStorage);
    if (!parentNumber)
    {
        co_return std::nullopt;
    }
    auto const backendTip = co_await ledger::getCurrentBlockNumber(committed, ledger::fromStorage);
    if (backendTip != *parentNumber || !storage.empty())
    {
        co_return std::nullopt;
    }
    auto const canonical =
        co_await ledger::getBlockHash(committed, backendTip, ledger::fromStorage);
    if (!canonical || *canonical != parentHash)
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

template <VersionedStorage GlobalStateStorage>
task::Task<std::optional<typename GlobalStateStorage::ViewType>> viewAtParent(
    GlobalStateStorage& storage, bcos::crypto::HashType parentHash)
{
    auto snapshot = co_await viewAtParentSnapshot(storage, std::move(parentHash));
    if (!snapshot)
    {
        co_return std::nullopt;
    }
    co_return std::optional<typename GlobalStateStorage::ViewType>{std::move(snapshot->view)};
}
}  // namespace bcos::scheduler_v1
