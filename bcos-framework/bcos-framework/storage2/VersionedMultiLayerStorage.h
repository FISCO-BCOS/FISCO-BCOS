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

#include "MultiLayerStorage.h"
#include <algorithm>
#include <concepts>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bcos::storage2
{
DERIVE_BCOS_EXCEPTION(UnknownStorageNodeError);
DERIVE_BCOS_EXCEPTION(StorageNodeConflictError);
DERIVE_BCOS_EXCEPTION(StaleStorageParentError);
DERIVE_BCOS_EXCEPTION(InvalidStorageFinalizationError);
DERIVE_BCOS_EXCEPTION(StorageTreeInitializedError);

template <class MutableStorageType, class CachedStorage, class BackendStorage>
    requires MutableStorageType::withLogicalDeletion &&
             CheckpointStorage<std::remove_reference_t<BackendStorage>,
                 typename MutableStorageType::Key, typename MutableStorageType::Value>
class VersionedMultiLayerStorage
  : public MultiLayerStorage<MutableStorageType, CachedStorage, BackendStorage>
{
public:
    using Base = MultiLayerStorage<MutableStorageType, CachedStorage, BackendStorage>;
    using Base::Base;
    using OpenedStorage = typename Base::OpenedStorage;
    using ValueType = typename Base::ValueType;
    using ViewType = typename Base::ViewType;
    using CheckpointName = typename Base::CheckpointName;
    using NodeId = CheckpointName;
    using LayerPtr = std::shared_ptr<MutableStorageType>;

    struct ExecutionView
    {
        NodeId parent;
        uint64_t parentGeneration;
        ViewType view;
    };

    struct FinalizationReport
    {
        std::vector<NodeId> finalized;
        std::vector<NodeId> pruned;
        NodeId finalizedTip;
    };

private:
    struct TreeNode
    {
        NodeId parent;
        std::vector<LayerPtr> layers;
    };

    NodeId m_finalized{};
    uint64_t m_generation = 0;
    std::unordered_map<NodeId, TreeNode> m_nodes;
    std::unordered_map<NodeId, std::unordered_set<NodeId>> m_children;
    std::optional<ViewType> m_preFinalizeView;
    // Keep the last pruned branch readable during the scheduler's publication window.
    std::optional<ViewType> m_retiredView;
    NodeId m_retiredRoot{};
    std::unordered_map<NodeId, TreeNode> m_retiredNodes;
    std::mutex m_finalizeMutex;
    std::mutex m_treeMutex;

public:
    VersionedMultiLayerStorage(const VersionedMultiLayerStorage&) = delete;
    VersionedMultiLayerStorage(VersionedMultiLayerStorage&&) noexcept = default;
    VersionedMultiLayerStorage& operator=(const VersionedMultiLayerStorage&) = delete;
    VersionedMultiLayerStorage& operator=(VersionedMultiLayerStorage&&) noexcept = default;
    ~VersionedMultiLayerStorage() noexcept
    {
        // Snapshot deleters reference the live backend, so views must be released first.
        m_retiredView.reset();
        m_preFinalizeView.reset();
    }

    void initializeFinalized(const NodeId& id)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        if (m_finalized == id)
        {
            return;
        }
        if (!m_nodes.empty())
        {
            BOOST_THROW_EXCEPTION(StorageTreeInitializedError{});
        }
        m_finalized = id;
        m_children.clear();
        m_retiredNodes.clear();
        m_retiredView.reset();
        ++m_generation;
    }

    NodeId finalizedTip()
    {
        std::unique_lock treeLock(m_treeMutex);
        return m_finalized;
    }

    uint64_t generation()
    {
        std::unique_lock treeLock(m_treeMutex);
        return m_generation;
    }

    bool contains(const NodeId& id)
    {
        std::unique_lock treeLock(m_treeMutex);
        return containsLocked(id);
    }

    bool empty()
    {
        std::unique_lock treeLock(m_treeMutex);
        return m_nodes.empty();
    }

    std::size_t size()
    {
        std::unique_lock treeLock(m_treeMutex);
        return m_nodes.size();
    }

    ExecutionView forkMutable(const NodeId& parent)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        auto view = viewAtLocked(parent);
        if (!view)
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        view->newMutable();
        return ExecutionView{parent, m_generation, std::move(*view)};
    }

    std::optional<ViewType> viewAt(const NodeId& id)
    {
        std::unique_lock treeLock(m_treeMutex);
        return viewAtLocked(id);
    }

    std::optional<std::vector<LayerPtr>> layersAt(const NodeId& id)
    {
        std::unique_lock treeLock(m_treeMutex);
        if (auto it = m_nodes.find(id); it != m_nodes.end())
        {
            return it->second.layers;
        }
        if (auto it = m_retiredNodes.find(id); it != m_retiredNodes.end())
        {
            return it->second.layers;
        }
        return std::nullopt;
    }

    ViewType finalizedView()
    {
        std::unique_lock treeLock(m_treeMutex);
        auto view = viewAtLocked(m_finalized);
        if (!view)
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        return std::move(*view);
    }

    void attach(const NodeId& id, const NodeId& parent, std::vector<LayerPtr> layers,
        std::optional<uint64_t> expectedParentGeneration = std::nullopt)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        if (expectedParentGeneration && *expectedParentGeneration != m_generation)
        {
            BOOST_THROW_EXCEPTION(StaleStorageParentError{});
        }
        if (!containsLocked(parent))
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        if (id == m_finalized || id == parent)
        {
            BOOST_THROW_EXCEPTION(StorageNodeConflictError{});
        }
        if (auto it = m_nodes.find(id); it != m_nodes.end())
        {
            if (it->second.parent != parent)
            {
                BOOST_THROW_EXCEPTION(StorageNodeConflictError{});
            }
            return;
        }
        m_nodes.emplace(id, TreeNode{parent, std::move(layers)});
        m_children[parent].insert(id);
    }

    std::vector<NodeId> pathTo(const NodeId& target)
    {
        std::unique_lock treeLock(m_treeMutex);
        std::vector<NodeId> path;
        auto cursor = target;
        while (cursor != m_finalized)
        {
            auto it = m_nodes.find(cursor);
            if (it == m_nodes.end())
            {
                BOOST_THROW_EXCEPTION(InvalidStorageFinalizationError{});
            }
            path.push_back(cursor);
            cursor = it->second.parent;
        }
        std::ranges::reverse(path);
        return path;
    }

    void appendLayer(const NodeId& id, LayerPtr layer)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        auto it = m_nodes.find(id);
        if (it == m_nodes.end())
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        it->second.layers.push_back(std::move(layer));
    }

    task::Task<FinalizationReport> finalizeUpTo(const NodeId& target)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        FinalizationReport report;
        std::vector<NodeId> path;
        {
            std::unique_lock treeLock(m_treeMutex);
            report.finalizedTip = m_finalized;
            auto cursor = target;
            while (cursor != m_finalized)
            {
                auto it = m_nodes.find(cursor);
                if (it == m_nodes.end())
                {
                    BOOST_THROW_EXCEPTION(InvalidStorageFinalizationError{});
                }
                path.push_back(cursor);
                cursor = it->second.parent;
            }
            std::ranges::reverse(path);
        }

        for (auto const& id : path)
        {
            std::vector<LayerPtr> layers;
            std::unordered_map<NodeId, TreeNode> previousNodes;
            NodeId previousFinalized;
            {
                std::unique_lock treeLock(m_treeMutex);
                previousNodes = m_nodes;
                previousFinalized = m_finalized;
                auto it = m_nodes.find(id);
                if (it == m_nodes.end())
                {
                    BOOST_THROW_EXCEPTION(InvalidStorageFinalizationError{});
                }
                layers = it->second.layers;
                auto snapshot = backendSnapshot();
                m_preFinalizeView.emplace(std::move(snapshot));
            }

            try
            {
                if (!layers.empty())
                {
                    auto finalizedDelta = [&] {
                        if constexpr (requires { this->m_latestBackend.m_buckets.size(); })
                        {
                            return MutableStorageType(this->m_latestBackend.m_buckets.size());
                        }
                        else
                        {
                            return MutableStorageType();
                        }
                    }();
                    for (auto const& layer : layers)
                    {
                        if (!layer)
                        {
                            continue;
                        }
                        auto iterator = co_await storage2::range(*layer);
                        while (auto item = co_await iterator.next())
                        {
                            auto& [key, value] = *item;
                            if (std::holds_alternative<DELETED_TYPE>(value))
                            {
                                co_await storage2::removeOne(finalizedDelta, key);
                            }
                            else if (auto* entry = std::get_if<ValueType>(std::addressof(value)))
                            {
                                co_await storage2::writeOne(finalizedDelta, key, *entry);
                            }
                        }
                    }
                    co_await this->mergeFinalized(finalizedDelta);
                }
            }
            catch (...)
            {
                std::unique_lock treeLock(m_treeMutex);
                m_preFinalizeView.reset();
                throw;
            }

            std::unique_lock treeLock(m_treeMutex);
            m_finalized = id;
            report.finalized.push_back(id);
            report.finalizedTip = id;
            auto survivors = descendantsLocked(id);
            survivors.erase(id);
            std::vector<NodeId> pruned;
            for (auto it = m_nodes.begin(); it != m_nodes.end();)
            {
                auto nodeId = it->first;
                if (!survivors.contains(nodeId))
                {
                    if (nodeId != id)
                    {
                        pruned.push_back(std::move(nodeId));
                    }
                    it = m_nodes.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            rebuildChildrenLocked();
            if (!pruned.empty())
            {
                m_retiredNodes.clear();
                for (auto const& prunedId : pruned)
                {
                    if (auto it = previousNodes.find(prunedId); it != previousNodes.end())
                    {
                        m_retiredNodes.emplace(prunedId, std::move(it->second));
                    }
                }
                m_retiredRoot = previousFinalized;
                m_retiredView.emplace(std::move(*m_preFinalizeView));
            }
            m_preFinalizeView.reset();
            report.pruned.insert(report.pruned.end(), pruned.begin(), pruned.end());
            ++m_generation;
        }
        co_return report;
    }

    std::vector<NodeId> discardLeaf(const NodeId& id)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        auto it = m_nodes.find(id);
        if (it == m_nodes.end())
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        if (auto children = m_children.find(id);
            children != m_children.end() && !children->second.empty())
        {
            BOOST_THROW_EXCEPTION(StorageNodeConflictError{});
        }
        auto parent = it->second.parent;
        m_nodes.erase(it);
        eraseChildLocked(parent, id);
        ++m_generation;
        return {id};
    }

    std::vector<NodeId> discardBranch(const NodeId& id)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        auto it = m_nodes.find(id);
        if (it == m_nodes.end())
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        auto discarded = descendantsLocked(id);
        auto parent = it->second.parent;
        std::vector<NodeId> result;
        result.reserve(discarded.size());
        for (auto const& nodeId : discarded)
        {
            m_nodes.erase(nodeId);
            result.push_back(nodeId);
        }
        eraseChildLocked(parent, id);
        ++m_generation;
        return result;
    }

private:
    bool containsLocked(const NodeId& id) const
    {
        return id == m_finalized || m_nodes.contains(id);
    }

    std::optional<ViewType> viewAtLocked(const NodeId& id)
    {
        if (!containsLocked(id))
        {
            return retiredViewAtLocked(id);
        }
        std::vector<TreeNode const*> chain;
        auto cursor = id;
        while (cursor != m_finalized)
        {
            auto it = m_nodes.find(cursor);
            if (it == m_nodes.end())
            {
                return std::nullopt;
            }
            chain.push_back(std::addressof(it->second));
            cursor = it->second.parent;
        }

        std::vector<LayerPtr> layers;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        {
            auto const& nodeLayers = (*it)->layers;
            layers.insert(layers.end(), nodeLayers.begin(), nodeLayers.end());
        }
        return makeLayeredView(
            std::move(layers), m_preFinalizeView ? std::addressof(*m_preFinalizeView) : nullptr);
    }

    std::optional<ViewType> retiredViewAtLocked(const NodeId& id)
    {
        if (!m_retiredView || !m_retiredNodes.contains(id))
        {
            return std::nullopt;
        }
        std::vector<TreeNode const*> chain;
        auto cursor = id;
        while (cursor != m_retiredRoot)
        {
            auto it = m_retiredNodes.find(cursor);
            if (it == m_retiredNodes.end())
            {
                return std::nullopt;
            }
            chain.push_back(std::addressof(it->second));
            cursor = it->second.parent;
        }

        std::vector<LayerPtr> layers;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        {
            auto const& nodeLayers = (*it)->layers;
            layers.insert(layers.end(), nodeLayers.begin(), nodeLayers.end());
        }
        return makeLayeredView(std::move(layers), std::addressof(*m_retiredView));
    }

    std::unordered_set<NodeId> descendantsLocked(const NodeId& id) const
    {
        std::unordered_set<NodeId> result{id};
        std::vector<NodeId> pending{id};
        while (!pending.empty())
        {
            auto current = std::move(pending.back());
            pending.pop_back();
            if (auto it = m_children.find(current); it != m_children.end())
            {
                for (auto const& child : it->second)
                {
                    if (result.insert(child).second)
                    {
                        pending.push_back(child);
                    }
                }
            }
        }
        return result;
    }

    void eraseChildLocked(const NodeId& parent, const NodeId& child)
    {
        if (auto it = m_children.find(parent); it != m_children.end())
        {
            it->second.erase(child);
            if (it->second.empty())
            {
                m_children.erase(it);
            }
        }
    }

    void rebuildChildrenLocked()
    {
        m_children.clear();
        for (auto const& [id, node] : m_nodes)
        {
            m_children[node.parent].insert(id);
        }
    }

    static_assert(
        requires(std::remove_reference_t<OpenedStorage>& storage) { storage.readSnapshot(); },
        "VersionedMultiLayerStorage requires point-in-time backend snapshots");

    ViewType backendSnapshot(ViewType* pinned = nullptr)
    {
        std::unique_lock mergeLock(this->m_mergeMutex);
        auto& backend = pinned ? pinned->backendStorageRef() : this->m_latestBackend;
        using SnapshotBackend = std::remove_reference_t<OpenedStorage>;
        if constexpr (std::same_as<decltype(backend.readSnapshot()), SnapshotBackend>)
        {
            return ViewType(backend.readSnapshot());
        }
        else
        {
            // A derived memory backend keeps its concrete type through its snapshot copy.
            return ViewType(backend);
        }
    }

    ViewType makeLayeredView(
        std::vector<std::shared_ptr<MutableStorageType>> layers, ViewType* pinned = nullptr)
    {
        return withLayers(backendSnapshot(pinned), std::move(layers));
    }

    static ViewType withLayers(
        ViewType view, std::vector<std::shared_ptr<MutableStorageType>> layers)
    {
        for (auto it = layers.rbegin(); it != layers.rend(); ++it)
        {
            if (*it)
            {
                view.m_immutableStorages.push_back(std::move(*it));
            }
        }
        return view;
    }
};

}  // namespace bcos::storage2
