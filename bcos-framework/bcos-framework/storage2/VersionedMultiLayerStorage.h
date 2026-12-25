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
#include "StorageTreeErrors.h"
#include <algorithm>
#include <concepts>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bcos::storage2
{
template <class MutableStorageType, class CachedStorage, class BackendStorage>
    requires MutableStorageType::withLogicalDeletion &&
             CheckpointStorage<std::remove_reference_t<BackendStorage>,
                 typename MutableStorageType::Key, typename MutableStorageType::Value,
                 typename std::remove_reference_t<BackendStorage>::CheckpointName>
class VersionedMultiLayerStorage
  : public MultiLayerStorage<MutableStorageType, CachedStorage, BackendStorage>
{
public:
    using Base = MultiLayerStorage<MutableStorageType, CachedStorage, BackendStorage>;
    using Base::Base;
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

    struct ViewSnapshot
    {
        ViewType view;
        NodeId root;
        uint64_t generation;
        bool rootInitialized;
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

    using NodeMap = std::unordered_map<NodeId, TreeNode>;
    using ChildrenMap = std::unordered_map<NodeId, std::unordered_set<NodeId>>;
    static_assert(std::is_nothrow_swappable_v<NodeMap>);
    static_assert(std::is_nothrow_swappable_v<ChildrenMap>);

    struct PublicationPlan
    {
        // Iterators stay valid while the finalization semaphore excludes tree mutations. Erasing
        // by iterator keeps the post-merge publication free of hashing and allocation.
        std::vector<typename NodeMap::iterator> eraseNodes;
        std::vector<NodeId> pruned;
        ChildrenMap children;
        NodeMap retiredNodes;
        NodeMap retiredAncestors;
        bool startsRetirement = false;
    };

    class FinalizationGuard
    {
    public:
        explicit FinalizationGuard(std::binary_semaphore& semaphore) : m_semaphore(semaphore)
        {
            m_semaphore.acquire();
        }
        FinalizationGuard(const FinalizationGuard&) = delete;
        FinalizationGuard& operator=(const FinalizationGuard&) = delete;
        ~FinalizationGuard() noexcept { m_semaphore.release(); }

    private:
        std::binary_semaphore& m_semaphore;
    };

    NodeId m_finalized{};
    // True once a finalized root has been published by bootstrap, finalization or rollback.
    // initializeFinalized() is a one-time bootstrap and must never replace an existing root.
    bool m_rootEstablished = false;
    uint64_t m_generation = 0;
    NodeMap m_nodes;
    ChildrenMap m_children;
    std::optional<ViewType> m_preFinalizeView;
    // Keep pruned branches readable during the scheduler's publication window.
    std::optional<ViewType> m_retiredView;
    NodeId m_retiredRoot{};
    NodeMap m_retiredNodes;
    NodeMap m_retiredAncestors;
    std::binary_semaphore m_finalizeSemaphore{1};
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

    /// Bootstrap the finalized root. Returns the new generation when this call published the
    /// root, or nullopt when a root was already established or the tree already has candidates.
    /// This is a one-time operation: once a root exists, later bootstrap calls never replace it.
    std::optional<uint64_t> tryInitializeFinalized(const NodeId& id)
    {
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
        std::unique_lock treeLock(m_treeMutex);
        if (m_rootEstablished)
        {
            return std::nullopt;
        }
        if (!m_nodes.empty())
        {
            BOOST_THROW_EXCEPTION(StorageTreeInitializedError{});
        }
        m_finalized = id;
        m_rootEstablished = true;
        m_children.clear();
        m_retiredNodes.clear();
        m_retiredAncestors.clear();
        m_retiredView.reset();
        ++m_generation;
        return m_generation;
    }

    void initializeFinalized(const NodeId& id)
    {
        if (tryInitializeFinalized(id))
        {
            return;
        }
        std::unique_lock treeLock(m_treeMutex);
        if (m_finalized == id)
        {
            return;
        }
        BOOST_THROW_EXCEPTION(StorageTreeInitializedError{});
    }

    task::Task<void> rollbackFinalized(MutableStorageType& rollbackBatch, NodeId target,
        NodeId expectedFinalized, uint64_t expectedGeneration)
    {
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
        auto snapshot = this->forkCommittedSnapshot();
        {
            std::unique_lock treeLock(m_treeMutex);
            if (m_finalized != expectedFinalized || m_generation != expectedGeneration)
            {
                BOOST_THROW_EXCEPTION(StaleStorageParentError{});
            }
            if (!m_nodes.empty())
            {
                BOOST_THROW_EXCEPTION(StorageTreeInitializedError{});
            }
            m_preFinalizeView.emplace(std::move(snapshot));
        }
        try
        {
            co_await this->mergeFinalized(rollbackBatch);
        }
        catch (...)
        {
            std::unique_lock treeLock(m_treeMutex);
            m_preFinalizeView.reset();
            throw;
        }
        {
            std::unique_lock treeLock(m_treeMutex);
            m_finalized = target;
            m_rootEstablished = true;
            m_children.clear();
            m_retiredNodes.clear();
            m_retiredAncestors.clear();
            m_retiredView.reset();
            m_preFinalizeView.reset();
            ++m_generation;
        }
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
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
        std::unique_lock treeLock(m_treeMutex);
        if (!containsLocked(parent))
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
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

    std::optional<ViewType> activeViewAt(const NodeId& id)
    {
        std::unique_lock treeLock(m_treeMutex);
        if (!containsLocked(id))
        {
            return std::nullopt;
        }
        return viewAtLocked(id);
    }

    std::optional<ViewSnapshot> activeViewSnapshot(const NodeId& id)
    {
        std::unique_lock treeLock(m_treeMutex);
        if (!containsLocked(id))
        {
            return std::nullopt;
        }
        auto view = viewAtLocked(id);
        if (!view)
        {
            return std::nullopt;
        }
        return ViewSnapshot{std::move(*view), m_finalized, m_generation, m_rootEstablished};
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

    std::optional<ViewSnapshot> finalizedViewSnapshot()
    {
        std::unique_lock treeLock(m_treeMutex);
        auto view = viewAtLocked(m_finalized);
        if (!view)
        {
            return std::nullopt;
        }
        return ViewSnapshot{std::move(*view), m_finalized, m_generation, m_rootEstablished};
    }

    void attach(const NodeId& id, const NodeId& parent, std::vector<LayerPtr> layers,
        std::optional<uint64_t> expectedParentGeneration = std::nullopt)
    {
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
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
        auto nodeIt = m_nodes.emplace(id, TreeNode{parent, std::move(layers)}).first;
        try
        {
            m_children[parent].insert(id);
        }
        catch (...)
        {
            m_nodes.erase(nodeIt);
            if (auto childIt = m_children.find(parent);
                childIt != m_children.end() && childIt->second.empty())
            {
                m_children.erase(childIt);
            }
            throw;
        }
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
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
        std::unique_lock treeLock(m_treeMutex);
        auto it = m_nodes.find(id);
        if (it == m_nodes.end())
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        it->second.layers.push_back(std::move(layer));
        ++m_generation;
    }

    // Task is lazy, so own the target in the coroutine frame rather than holding a reference to
    // the argument. Otherwise awaiting a stored Task after the original temporary is gone dangles.
    task::Task<FinalizationReport> finalizeUpTo(NodeId target)
    {
        co_return co_await finalizeUpToWithExtraLayers(std::move(target), {});
    }

    /// Like finalizeUpTo, additionally merging @p extraLayers on top of @p target's own layers.
    /// The extra layers participate in the same finalization WriteBatch but are NOT attached to
    /// the tree. A failed backend merge therefore leaves no extra layer in the node, so a retry
    /// can pass freshly prepared layers without mutating any attached, reader-visible layer.
    /// Extra layers are ignored when @p target is already the finalized tip (empty path).
    task::Task<FinalizationReport> finalizeUpToWithExtraLayers(
        NodeId target, std::vector<LayerPtr> extraLayers)
    {
        auto prepare = [target, extraLayers = std::move(extraLayers)](
                           NodeId const& id) mutable -> task::Task<std::vector<LayerPtr>> {
            if (id == target)
            {
                co_return std::move(extraLayers);
            }
            co_return {};
        };
        auto done = [](NodeId const&, std::vector<NodeId> const&) noexcept {};
        co_return co_await finalizeUpToWithHooks(
            std::move(target), std::move(prepare), std::move(done));
    }

    /// Finalize the whole path to @p target in one finalization/retirement context. `prepare`
    /// is awaited before each node's merge and returns transient layers for that node (merged
    /// but never attached to the tree). `done` is called synchronously after the node's durable
    /// publication and before the next node, with that node's pruned ids; it must be noexcept
    /// so no post-merge coroutine allocation or exception can interrupt observer notification.
    /// Keeping the whole path in one call preserves the retired views of every pruned branch.
    template <class Prepare, class Done>
    task::Task<FinalizationReport> finalizeUpToWithHooks(NodeId target, Prepare prepare, Done done)
    {
        static_assert(std::is_nothrow_invocable_v<Done&, NodeId const&, std::vector<NodeId> const&>,
            "finalizeUpToWithHooks completion hook must be noexcept");
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
        FinalizationReport report;
        std::vector<NodeId> path;
        NodeId finalizationRoot;
        NodeMap finalizationNodes;
        std::optional<ViewType> finalizationView;
        bool retirementStarted = false;
        {
            std::unique_lock treeLock(m_treeMutex);
            report.finalizedTip = m_finalized;
            finalizationRoot = m_finalized;
            finalizationNodes = m_nodes;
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
            report.finalized.reserve(path.size());
        }

        for (auto const& id : path)
        {
            auto extraLayers = co_await prepare(id);
            std::vector<LayerPtr> layers;
            PublicationPlan plan;
            {
                std::unique_lock treeLock(m_treeMutex);
                auto it = m_nodes.find(id);
                if (it == m_nodes.end())
                {
                    BOOST_THROW_EXCEPTION(InvalidStorageFinalizationError{});
                }
                layers = it->second.layers;
                for (auto& layer : extraLayers)
                {
                    if (layer)
                    {
                        layers.push_back(std::move(layer));
                    }
                }

                auto survivors = descendantsLocked(id);
                survivors.erase(id);
                plan.children.reserve(survivors.size());
                for (auto nodeIt = m_nodes.begin(); nodeIt != m_nodes.end(); ++nodeIt)
                {
                    if (!survivors.contains(nodeIt->first))
                    {
                        plan.eraseNodes.push_back(nodeIt);
                        if (nodeIt->first != id)
                        {
                            plan.pruned.push_back(nodeIt->first);
                        }
                    }
                    else
                    {
                        plan.children[nodeIt->second.parent].insert(nodeIt->first);
                    }
                }

                if (!plan.pruned.empty())
                {
                    plan.startsRetirement = !retirementStarted;
                    if (retirementStarted)
                    {
                        plan.retiredNodes = m_retiredNodes;
                        plan.retiredAncestors = m_retiredAncestors;
                    }
                    else
                    {
                        plan.retiredNodes.reserve(plan.pruned.size());
                    }
                    for (auto const& prunedId : plan.pruned)
                    {
                        auto retired = finalizationNodes.find(prunedId);
                        if (retired != finalizationNodes.end())
                        {
                            plan.retiredNodes.emplace(prunedId, retired->second);
                        }
                    }
                    for (auto const& prunedId : plan.pruned)
                    {
                        auto retired = finalizationNodes.find(prunedId);
                        if (retired == finalizationNodes.end())
                        {
                            continue;
                        }
                        auto ancestorCursor = retired->second.parent;
                        while (ancestorCursor != finalizationRoot)
                        {
                            auto ancestor = finalizationNodes.find(ancestorCursor);
                            if (ancestor == finalizationNodes.end())
                            {
                                break;
                            }
                            if (!plan.retiredNodes.contains(ancestorCursor) &&
                                !plan.retiredAncestors.contains(ancestorCursor))
                            {
                                plan.retiredAncestors.emplace(ancestorCursor, ancestor->second);
                            }
                            ancestorCursor = ancestor->second.parent;
                        }
                    }
                }

                report.finalized.push_back(id);
                report.finalizedTip = id;
                report.pruned.insert(report.pruned.end(), plan.pruned.begin(), plan.pruned.end());

                auto snapshot = this->forkCommittedSnapshot();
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

            {
                std::unique_lock treeLock(m_treeMutex);
                m_finalized = id;
                m_rootEstablished = true;
                // Every container and report entry is prepared before mergeFinalized().
                // Publishing below performs only noexcept erases, swaps and moves.
                for (auto nodeIt : plan.eraseNodes)
                {
                    m_nodes.erase(nodeIt);
                }
                m_children.swap(plan.children);

                if (!finalizationView && !retirementStarted)
                {
                    finalizationView.emplace(std::move(*m_preFinalizeView));
                }
                m_preFinalizeView.reset();

                if (plan.startsRetirement)
                {
                    m_retiredRoot = finalizationRoot;
                    m_retiredNodes.swap(plan.retiredNodes);
                    m_retiredAncestors.swap(plan.retiredAncestors);
                    m_retiredView.emplace(std::move(*finalizationView));
                    finalizationView.reset();
                    retirementStarted = true;
                }
                else if (!plan.pruned.empty())
                {
                    m_retiredNodes.swap(plan.retiredNodes);
                    m_retiredAncestors.swap(plan.retiredAncestors);
                }
                ++m_generation;
            }
            done(id, plan.pruned);
        }
        co_return report;
    }

    /// NOTE: callers that keep per-node side metadata (e.g. a pending MPT delta keyed by node
    /// id) must also release their entries for the returned/discarded ids.
    std::vector<NodeId> discardLeaf(const NodeId& id)
    {
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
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
        std::vector<NodeId> result{id};
        m_nodes.erase(it);
        eraseChildLocked(parent, id);
        ++m_generation;
        return result;
    }

    /// NOTE: as with discardLeaf, external per-node side metadata is not notified.
    std::vector<NodeId> discardBranch(const NodeId& id)
    {
        FinalizationGuard finalizeGuard(m_finalizeSemaphore);
        std::unique_lock treeLock(m_treeMutex);
        auto it = m_nodes.find(id);
        if (it == m_nodes.end())
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        auto discarded = descendantsLocked(id);
        auto parent = it->second.parent;
        // Build the complete result before mutating the tree: a throwing NodeId copy must
        // never leave a partially erased branch with stale child links or an unchanged
        // generation.
        std::vector<NodeId> result;
        result.reserve(discarded.size());
        for (auto const& nodeId : discarded)
        {
            result.push_back(nodeId);
        }
        for (auto const& nodeId : result)
        {
            m_nodes.erase(nodeId);
            m_children.erase(nodeId);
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
        return this->forkChainSnapshot(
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
            TreeNode const* node = nullptr;
            if (auto it = m_retiredNodes.find(cursor); it != m_retiredNodes.end())
            {
                node = std::addressof(it->second);
            }
            else if (auto it = m_retiredAncestors.find(cursor); it != m_retiredAncestors.end())
            {
                node = std::addressof(it->second);
            }
            if (!node)
            {
                return std::nullopt;
            }
            chain.push_back(node);
            cursor = node->parent;
        }

        std::vector<LayerPtr> layers;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        {
            auto const& nodeLayers = (*it)->layers;
            layers.insert(layers.end(), nodeLayers.begin(), nodeLayers.end());
        }
        return this->forkChainSnapshot(std::move(layers), std::addressof(*m_retiredView));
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
};

}  // namespace bcos::storage2
