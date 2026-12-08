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

/// @file MultiLayerStorage.h
/// @brief Layered views over a finalized backend and an in-memory versioned node tree.

#pragma once
#include "CheckpointStorage.h"
#include "Storage.h"
#include "bcos-task/TBBWait.h"
#include "bcos-task/Trait.h"
#include "bcos-utilities/Exceptions.h"
#include "bcos-utilities/ITTAPI.h"
#include "bcos-utilities/Overloaded.h"
#include <oneapi/tbb/parallel_invoke.h>
#include <boost/throw_exception.hpp>
#include <algorithm>
#include <concepts>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <range/v3/view/indirect.hpp>
#include <ranges>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace bcos::storage2
{

DERIVE_BCOS_EXCEPTION(DuplicateMutableStorageError);
DERIVE_BCOS_EXCEPTION(DuplicateMutableViewError);
DERIVE_BCOS_EXCEPTION(NonExistsKeyIteratorError);
DERIVE_BCOS_EXCEPTION(NotExistsMutableStorageError);
DERIVE_BCOS_EXCEPTION(NotExistsImmutableStorageError);
DERIVE_BCOS_EXCEPTION(UnexceptNotExistsValue);
DERIVE_BCOS_EXCEPTION(UnknownStorageNodeError);
DERIVE_BCOS_EXCEPTION(StorageNodeConflictError);
DERIVE_BCOS_EXCEPTION(StaleStorageParentError);
DERIVE_BCOS_EXCEPTION(PinnedStorageNodeError);
DERIVE_BCOS_EXCEPTION(InvalidStorageFinalizationError);
DERIVE_BCOS_EXCEPTION(StorageTreeInitializedError);

template <class Value>
std::optional<Value> getValue(auto& input)
{
    return std::visit(bcos::overloaded{[](storage2::NOT_EXISTS_TYPE) {
                                           BOOST_THROW_EXCEPTION(UnexceptNotExistsValue{});
                                           return std::optional<Value>{};
                                       },
                          [](storage2::DELETED_TYPE) { return std::optional<Value>{}; },
                          [](Value& value) { return std::make_optional(std::move(value)); }},
        input);
}

template <class KeyType, class ValueType>
task::Task<bool> fillMissingValues(
    auto& storage, std::ranges::input_range auto& keys, std::ranges::input_range auto& values)
{
    using StoreKeyType =
        std::conditional_t<std::is_lvalue_reference_v<std::ranges::range_value_t<decltype(keys)>>,
            std::reference_wrapper<KeyType>, KeyType>;

    std::vector<
        std::pair<StoreKeyType, std::reference_wrapper<storage2::StorageValueType<ValueType>>>>
        missingKeyValues;
    for (auto&& [key, value] : std::ranges::views::zip(std::forward<decltype(keys)>(keys), values))
    {
        if (std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value))
        {
            missingKeyValues.emplace_back(std::forward<decltype(key)>(key), std::ref(value));
        }
    }

    auto gotValues =
        co_await [&]() -> task::Task<std::vector<storage2::StorageValueType<ValueType>>> {
        if constexpr (task::IsAwaitable<decltype(storage.readSomeRaw(
                          std::ranges::views::keys(missingKeyValues)))>)
        {
            co_return co_await storage.readSomeRaw(std::ranges::views::keys(missingKeyValues));
        }
        else
        {
            co_return storage.readSomeRaw(std::ranges::views::keys(missingKeyValues));
        }
    }();

    auto gotSize = std::ranges::size(gotValues);
    size_t count = 0;
    for (auto&& [from, to] :
        std::ranges::views::zip(gotValues, std::ranges::views::values(missingKeyValues)))
    {
        if (!std::holds_alternative<storage2::NOT_EXISTS_TYPE>(from))
        {
            to.get() = std::move(from);
            ++count;
        }
    }

    co_return count == gotSize;
}

template <class MutableStorageType, class CachedStorage, class BackendStorageType>
    requires((std::is_void_v<CachedStorage> || (!std::is_void_v<CachedStorage>)))
class View
{
public:
    constexpr static bool withCacheStorage = !std::is_void_v<CachedStorage>;
    using Key = std::remove_cvref_t<typename MutableStorageType::Key>;
    using Value = std::remove_cvref_t<typename MutableStorageType::Value>;
    using MutableStorage = MutableStorageType;
    using BackendStorage = BackendStorageType;

    std::shared_ptr<MutableStorageType> m_mutableStorage;
    std::deque<std::shared_ptr<MutableStorageType>> m_immutableStorages;
    std::variant<BackendStorage, BackendStorage*> m_backendStorage;
    [[no_unique_address]] std::conditional_t<withCacheStorage,
        std::add_pointer_t<std::remove_reference_t<CachedStorage>>, std::monostate>
        m_cacheStorage{};

    // Owned backend snapshots bypass the mutable, unversioned cache.
    View(BackendStorage backendStorage) : m_backendStorage(std::move(backendStorage)) {}
    View(BackendStorage* backendStorage)
        requires(!withCacheStorage)
      : m_backendStorage(backendStorage)
    {}
    View(BackendStorage backendStorage,
        std::conditional_t<withCacheStorage, std::add_lvalue_reference_t<CachedStorage>,
            std::monostate>
            cacheStorage)
        requires(withCacheStorage)
      : m_backendStorage(std::move(backendStorage)), m_cacheStorage(std::addressof(cacheStorage))
    {}
    View(BackendStorage* backendStorage,
        std::conditional_t<withCacheStorage, std::add_lvalue_reference_t<CachedStorage>,
            std::monostate>
            cacheStorage)
        requires(withCacheStorage)
      : m_backendStorage(backendStorage), m_cacheStorage(std::addressof(cacheStorage))
    {}

    View(const View&) = delete;
    View& operator=(const View&) = delete;
    View(View&&) noexcept = default;
    View& operator=(View&&) noexcept = default;
    ~View() noexcept = default;

    BackendStorage& backendStorageRef()
    {
        return std::visit(
            []<typename T>(T& storage) -> BackendStorage& {
                if constexpr (std::is_same_v<std::decay_t<T>, BackendStorage>)
                {
                    return storage;
                }
                else
                {
                    return *storage;
                }
            },
            m_backendStorage);
    }

    friend MutableStorage& mutableStorage(View& storage)
    {
        if (!storage.m_mutableStorage)
        {
            BOOST_THROW_EXCEPTION(NotExistsMutableStorageError{});
        }
        return *storage.m_mutableStorage;
    }

    template <std::ranges::input_range Keys>
    auto readSomeRaw(Keys keys) -> task::Task<std::vector<storage2::StorageValueType<Value>>>
        requires std::ranges::sized_range<Keys>
    {
        auto keySize = static_cast<size_t>(keys.size());
        std::vector<storage2::StorageValueType<Value>> values(keySize);
        if (m_mutableStorage &&
            co_await fillMissingValues<typename View::Key, typename View::Value>(
                *m_mutableStorage, keys, values))
        {
            co_return values;
        }

        for (auto& immutableStorage : m_immutableStorages)
        {
            if (co_await fillMissingValues<typename View::Key, typename View::Value>(
                    *immutableStorage, keys, values))
            {
                co_return values;
            }
        }

        if constexpr (withCacheStorage)
        {
            if (m_cacheStorage &&
                co_await fillMissingValues<typename View::Key, typename View::Value>(
                    *m_cacheStorage, keys, values))
            {
                co_return values;
            }
        }

        co_await fillMissingValues<typename View::Key, typename View::Value>(
            backendStorageRef(), keys, values);
        co_return values;
    }

    template <std::ranges::input_range Keys>
    auto readSomeRaw(Keys keys, auto... tags)
        -> task::Task<std::vector<storage2::StorageValueType<Value>>>
        requires std::ranges::sized_range<Keys>
    {
        constexpr bool bypassMultiLayer = contains_tag_v<BYPASS_MULTILAYER_TYPE, decltype(tags)...>;
        if constexpr (bypassMultiLayer)
        {
            if (m_mutableStorage)
            {
                co_return co_await m_mutableStorage->readSomeRaw(std::move(keys));
            }

            for (auto& immutableStorage : m_immutableStorages)
            {
                co_return co_await immutableStorage->readSomeRaw(std::move(keys));
            }

            if constexpr (withCacheStorage)
            {
                if (m_cacheStorage)
                {
                    co_return co_await m_cacheStorage->readSomeRaw(std::move(keys));
                }
            }

            co_return co_await backendStorageRef().readSomeRaw(std::move(keys));
        }
        else
        {
            co_return co_await readSomeRaw(std::move(keys));
        }
    }

    auto readOneRaw(const auto& key) -> task::Task<storage2::StorageValueType<Value>>
    {
        if (m_mutableStorage)
        {
            if (auto value = co_await m_mutableStorage->readOneRaw(key);
                !std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value))
            {
                co_return value;
            }
        }

        for (auto& immutableStorage : m_immutableStorages)
        {
            if (auto value = co_await immutableStorage->readOneRaw(key);
                !std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value))
            {
                co_return value;
            }
        }

        if constexpr (withCacheStorage)
        {
            if (m_cacheStorage)
            {
                if (auto value = co_await m_cacheStorage->readOneRaw(key);
                    !std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value))
                {
                    co_return value;
                }
            }
        }

        co_return co_await backendStorageRef().readOneRaw(key);
    }

    auto readOneRaw(const auto& key, auto... tags) -> task::Task<storage2::StorageValueType<Value>>
    {
        constexpr bool bypassMultiLayer = contains_tag_v<BYPASS_MULTILAYER_TYPE, decltype(tags)...>;
        if constexpr (bypassMultiLayer)
        {
            if (m_mutableStorage)
            {
                co_return co_await m_mutableStorage->readOneRaw(key);
            }

            for (auto& immutableStorage : m_immutableStorages)
            {
                co_return co_await immutableStorage->readOneRaw(key);
            }

            if constexpr (withCacheStorage)
            {
                if (m_cacheStorage)
                {
                    co_return co_await m_cacheStorage->readOneRaw(key);
                }
            }

            co_return co_await backendStorageRef().readOneRaw(key);
        }
        else
        {
            co_return co_await readOneRaw(key);
        }
    }

    template <std::ranges::input_range Keys>
    task::Task<std::vector<std::optional<Value>>> readSome(Keys keys)
    {
        auto values = co_await readSomeRaw(std::move(keys));
        co_return std::ranges::views::transform(values, [](auto&& value) -> std::optional<Value> {
            if (auto entry = std::get_if<Value>(std::addressof(value)))
            {
                return std::make_optional(std::move(*entry));
            }
            return {};
        }) | std::ranges::to<std::vector>();
    }

    auto readOne(const auto& key) -> task::Task<task::AwaitableReturnType<
        std::invoke_result_t<storage2::ReadOne, MutableStorage&, decltype(key)>>>
    {
        if (m_mutableStorage)
        {
            if (auto value = co_await m_mutableStorage->readOneRaw(key);
                !std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value))
            {
                co_return getValue<Value>(value);
            }
        }

        for (auto& immutableStorage : m_immutableStorages)
        {
            if (auto value = co_await immutableStorage->readOneRaw(key);
                !std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value))
            {
                co_return getValue<Value>(value);
            }
        }

        if constexpr (withCacheStorage)
        {
            if (m_cacheStorage)
            {
                if (auto value = co_await storage2::readOne(*m_cacheStorage, key))
                {
                    co_return value;
                }
            }
        }

        co_return co_await storage2::readOne(backendStorageRef(), key);
    }

    task::Task<void> writeSome(std::ranges::input_range auto keyValues)
    {
        co_await storage2::writeSome(mutableStorage(*this), std::move(keyValues));
    }

    auto writeOne(auto key, auto value) -> task::Task<void>
    {
        co_await storage2::writeOne(mutableStorage(*this), std::move(key), std::move(value));
    }

    task::Task<void> merge(auto&... fromStorage)
    {
        co_await storage2::merge(mutableStorage(*this), fromStorage...);
    }

    task::Task<void> removeOne(auto key, auto&&... args)
    {
        co_await storage2::removeOne(
            mutableStorage(*this), std::move(key), std::forward<decltype(args)>(args)...);
    }

    task::Task<void> removeSome(std::ranges::input_range auto keys, auto&&... args)
    {
        co_await storage2::removeSome(
            mutableStorage(*this), std::move(keys), std::forward<decltype(args)>(args)...);
    }

    class Iterator
    {
    private:
        using StorageIterator =
            std::variant<task::AwaitableReturnType<std::invoke_result_t<storage2::Range,
                             std::add_lvalue_reference_t<MutableStorage>>>,
                task::AwaitableReturnType<std::invoke_result_t<storage2::Range,
                    std::add_lvalue_reference_t<BackendStorage>>>>;
        using RangeValue = std::optional<std::tuple<Key, storage2::StorageValueType<Value>>>;
        std::vector<std::tuple<StorageIterator, RangeValue>> m_iterators;

        task::Task<void> forwardIterators(std::ranges::range auto iterators)
        {
            for (auto& [variantIterator, item] : iterators)
            {
                item = co_await std::visit(
                    [&](auto& input) -> task::Task<RangeValue> {
                        RangeValue item;
                        if (auto rangeValue = co_await input.next(); rangeValue)
                        {
                            auto&& [key, value] = *rangeValue;
                            item.emplace(key, std::move(value));
                        }
                        co_return item;
                    },
                    variantIterator);
            }
        }

    public:
        task::Task<void> init(View& view, auto&&... args)
        {
            if (view.m_mutableStorage)
            {
                m_iterators.emplace_back(co_await storage2::range(*view.m_mutableStorage,
                                             std::forward<decltype(args)>(args)...),
                    RangeValue{});
            }
            for (auto& storage : view.m_immutableStorages)
            {
                m_iterators.emplace_back(
                    co_await storage2::range(*storage, std::forward<decltype(args)>(args)...),
                    RangeValue{});
            }
            m_iterators.emplace_back(co_await storage2::range(view.backendStorageRef(),
                                         std::forward<decltype(args)>(args)...),
                RangeValue{});
            co_await forwardIterators(std::ranges::views::all(m_iterators));
        }

        task::Task<RangeValue> next()
        {
            // Based on merge sort, find the minimum value of all iterators, advance the
            // iterator and return its value
            auto iterators = m_iterators | std::ranges::views::filter([](auto const& rangeValue) {
                return std::get<1>(rangeValue).has_value();
            });
            if (std::ranges::empty(iterators))
            {
                co_return {};
            }

            std::vector<std::tuple<StorageIterator, RangeValue>*> minIterators;
            for (auto& it : iterators)
            {
                if (minIterators.empty())
                {
                    minIterators.emplace_back(std::addressof(it));
                }
                else
                {
                    auto& [variantIterator, value] = it;
                    auto& key = std::get<0>(*value);
                    auto& existsKey = std::get<0>(*std::get<1>(*minIterators[0]));

                    if (key < existsKey)
                    {
                        minIterators.clear();
                        minIterators.emplace_back(std::addressof(it));
                    }
                    else if (key == existsKey)
                    {
                        minIterators.emplace_back(std::addressof(it));
                    }
                }
            }

            RangeValue result = std::get<1>(*minIterators[0]);
            co_await forwardIterators(::ranges::views::indirect(minIterators));
            co_return result;
        };
    };

    void newMutable(auto&&... args)
    {
        if (m_mutableStorage)
        {
            BOOST_THROW_EXCEPTION(DuplicateMutableStorageError{});
        }

        m_mutableStorage = std::make_shared<MutableStorage>(std::forward<decltype(args)>(args)...);
    }

    friend BackendStorage& backendStorage(View& view) { return view.backendStorageRef(); }

    task::Task<Iterator> range(auto&&... args)
    {
        Iterator iterator;
        co_await iterator.init(*this, std::forward<decltype(args)>(args)...);
        co_return iterator;
    }
};

template <class MutableStorageType, class CachedStorage, class BackendStorage>
    requires MutableStorageType::withLogicalDeletion &&
             CheckpointStorage<std::remove_reference_t<BackendStorage>,
                 typename MutableStorageType::Key, typename MutableStorageType::Value>
class MultiLayerStorage
{
public:
    constexpr static bool withCacheStorage = !std::is_void_v<CachedStorage>;
    using KeyType = std::remove_cvref_t<typename MutableStorageType::Key>;
    using ValueType = std::remove_cvref_t<typename MutableStorageType::Value>;
    using OpenedStorage = decltype(std::declval<std::remove_reference_t<BackendStorage>&>().open());
    using ViewType =
        View<MutableStorageType, CachedStorage, std::remove_reference_t<OpenedStorage>>;
    using CheckpointName = typename std::remove_reference_t<BackendStorage>::CheckpointName;
    using NodeId = CheckpointName;
    using LayerPtr = std::shared_ptr<MutableStorageType>;

    class NodeLease
    {
    public:
        NodeLease() = default;
        NodeLease(MultiLayerStorage* owner, NodeId id) : m_owner(owner), m_id(std::move(id)) {}
        NodeLease(const NodeLease&) = delete;
        NodeLease& operator=(const NodeLease&) = delete;
        NodeLease(NodeLease&& other) noexcept
          : m_owner(std::exchange(other.m_owner, nullptr)), m_id(std::move(other.m_id))
        {}
        NodeLease& operator=(NodeLease&& other) noexcept
        {
            if (this != &other)
            {
                reset();
                m_owner = std::exchange(other.m_owner, nullptr);
                m_id = std::move(other.m_id);
            }
            return *this;
        }
        ~NodeLease() { reset(); }

        void reset() noexcept
        {
            if (m_owner)
            {
                m_owner->unpin(m_id);
                m_owner = nullptr;
            }
        }

    private:
        MultiLayerStorage* m_owner = nullptr;
        NodeId m_id{};
    };

    struct ExecutionView
    {
        NodeId parent;
        uint64_t parentGeneration;
        NodeLease lease;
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
    std::unordered_map<NodeId, std::size_t> m_pins;
    std::optional<ViewType> m_preFinalizeView;
    std::mutex m_finalizeMutex;
    std::mutex m_treeMutex;

public:
    std::deque<std::shared_ptr<MutableStorageType>> m_storages;
    std::mutex m_listMutex;
    std::mutex m_mergeMutex;

    std::reference_wrapper<std::remove_reference_t<BackendStorage>> m_backendStorage;
    [[no_unique_address]] std::conditional_t<withCacheStorage,
        std::reference_wrapper<std::remove_reference_t<CachedStorage>>, std::monostate>
        m_cacheStorage;
    OpenedStorage m_latestBackend;

    using MutableStorage = MutableStorageType;
    using Key = KeyType;
    using Value = ValueType;

    explicit MultiLayerStorage(BackendStorage& backendStorage) noexcept
        requires(!withCacheStorage)
      : m_backendStorage(backendStorage), m_latestBackend(backendStorage.open())
    {}

    MultiLayerStorage(BackendStorage& backendStorage,
        std::conditional_t<withCacheStorage, std::add_lvalue_reference_t<CachedStorage>,
            std::monostate>
            cacheStorage) noexcept
        requires(withCacheStorage)
      : m_backendStorage(backendStorage),
        m_cacheStorage(cacheStorage),
        m_latestBackend(backendStorage.open())
    {
        static_assert(std::same_as<typename MutableStorageType::Key, typename CachedStorage::Key>);
        static_assert(
            std::same_as<typename MutableStorageType::Value, typename CachedStorage::Value>);
    }
    MultiLayerStorage(const MultiLayerStorage&) = delete;
    MultiLayerStorage(MultiLayerStorage&&) noexcept = default;
    MultiLayerStorage& operator=(const MultiLayerStorage&) = delete;
    MultiLayerStorage& operator=(MultiLayerStorage&&) noexcept = default;
    ~MultiLayerStorage() noexcept = default;

    void initializeFinalized(const NodeId& id)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        if (m_finalized == id)
        {
            return;
        }
        if (!m_nodes.empty() || !m_pins.empty())
        {
            BOOST_THROW_EXCEPTION(StorageTreeInitializedError{});
        }
        m_finalized = id;
        m_children.clear();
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

    NodeLease pin(const NodeId& id)
    {
        std::unique_lock finalizeLock(m_finalizeMutex);
        std::unique_lock treeLock(m_treeMutex);
        pinLocked(id);
        return NodeLease(this, id);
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
        pinLocked(parent);
        return ExecutionView{parent, m_generation, NodeLease(this, parent), std::move(*view)};
    }

    std::optional<ViewType> viewAt(const NodeId& id)
    {
        std::unique_lock treeLock(m_treeMutex);
        return viewAtLocked(id);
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

    /// Add block-local metadata before finalization. Existing views keep their layer snapshot.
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
            {
                std::unique_lock treeLock(m_treeMutex);
                auto it = m_nodes.find(id);
                if (it == m_nodes.end())
                {
                    BOOST_THROW_EXCEPTION(InvalidStorageFinalizationError{});
                }
                layers = it->second.layers;
                auto snapshot = forkCommittedSnapshot();
                m_preFinalizeView.emplace(std::move(snapshot));
            }

            try
            {
                if (!layers.empty())
                {
                    MutableStorageType finalizedDelta;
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
                    co_await mergeFinalized(finalizedDelta);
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
            for (auto it = m_nodes.begin(); it != m_nodes.end();)
            {
                auto nodeId = it->first;
                if (!survivors.contains(nodeId))
                {
                    if (nodeId != id)
                    {
                        report.pruned.push_back(std::move(nodeId));
                    }
                    it = m_nodes.erase(it);
                }
                else
                {
                    ++it;
                }
            }
            rebuildChildrenLocked();
            m_preFinalizeView.reset();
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
        if (isPinnedLocked(id))
        {
            BOOST_THROW_EXCEPTION(PinnedStorageNodeError{});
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
        for (auto const& nodeId : discarded)
        {
            if (isPinnedLocked(nodeId))
            {
                BOOST_THROW_EXCEPTION(PinnedStorageNodeError{});
            }
        }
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

    void pinLocked(const NodeId& id)
    {
        if (!containsLocked(id))
        {
            BOOST_THROW_EXCEPTION(UnknownStorageNodeError{});
        }
        ++m_pins[id];
    }

    bool isPinnedLocked(const NodeId& id) const
    {
        auto it = m_pins.find(id);
        return it != m_pins.end() && it->second > 0;
    }

    void unpin(const NodeId& id)
    {
        std::unique_lock treeLock(m_treeMutex);
        auto it = m_pins.find(id);
        if (it == m_pins.end())
        {
            return;
        }
        if (--it->second == 0)
        {
            m_pins.erase(it);
        }
    }

    std::optional<ViewType> viewAtLocked(const NodeId& id)
    {
        if (!containsLocked(id))
        {
            return std::nullopt;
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
        return forkChainSnapshot(
            std::move(layers), m_preFinalizeView ? std::addressof(*m_preFinalizeView) : nullptr);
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

public:
    // Compatibility for existing tests and benchmarks. Production block commits use the
    // versioned tree above instead of this anonymous FIFO queue.
    ViewType fork()
    {
        std::unique_lock lock(m_listMutex);
        if constexpr (withCacheStorage)
        {
            ViewType view(&m_latestBackend, m_cacheStorage);
            view.m_immutableStorages = m_storages;
            return view;
        }
        else
        {
            ViewType view(&m_latestBackend);
            view.m_immutableStorages = m_storages;
            return view;
        }
    }

    /// A fresh COMMITTED view (cache -> committed backend, NO in-flight pending layers).
    /// Unlike fork(), the uncommitted layers of in-flight blocks stay invisible — the
    /// "latest = last committed block" plane Ethereum state-read semantics require.
    ViewType forkCommitted()
    {
        std::unique_lock lock(m_listMutex);
        if constexpr (withCacheStorage)
        {
            return ViewType(&m_latestBackend, m_cacheStorage);
        }
        else
        {
            return ViewType(&m_latestBackend);
        }
    }

    /// Borrow the same pinned backend as @p pinned, or capture the currently committed version.
    ViewType forkCommittedSnapshot(ViewType* pinned = nullptr)
    {
        if constexpr (requires { m_latestBackend.readSnapshot(); })
        {
            auto& backend = pinned ? pinned->backendStorageRef() : m_latestBackend;
            return ViewType(backend.readSnapshot());
        }
        else
        {
            return forkCommitted();
        }
    }

    ViewType forkChainSnapshot(
        std::vector<std::shared_ptr<MutableStorageType>> layers, ViewType* pinned = nullptr)
    {
        return withLayers(forkCommittedSnapshot(pinned), std::move(layers));
    }

    /// A view over the committed backend (and cache) plus an EXPLICIT ordered layer list,
    /// ignoring the anonymous m_storages deque. @p layers is oldest first: layers.front()
    /// sits directly on the backend, layers.back() is the newest and is read first. Null
    /// entries are skipped. This is the read/execute view of one chain inside an unfinalized
    /// block tree (OpScheduler's window, D1 §8.3): sibling branches keep their own layers and
    /// are invisible to each other because only the requested ancestor chain is stacked.
    ViewType forkChain(std::vector<std::shared_ptr<MutableStorageType>> layers)
    {
        return withLayers(forkCommitted(), std::move(layers));
    }

private:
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

public:
    void pushView(ViewType view)
    {
        if (!view.m_mutableStorage)
        {
            return;
        }
        std::unique_lock lock(m_listMutex);
        m_storages.push_front(std::move(view.m_mutableStorage));
    }

    /// mergeView = pushView + mergeBackStorage combined: push first, then merge the oldest layer
    /// (m_storages.back(), FIFO). If mergeBackStorage throws, the pushed layer stays queued for
    /// retry (degraded semantics, exception propagation decided by caller). No-op on empty mutable.
    ///
    /// ⚠️ WARNING — FIFO merge target, NOT the pushed layer:
    /// The push adds the view to the FRONT of the deque, but mergeBackStorage merges the BACK
    /// (oldest pending). So the layer just pushed is NOT the one that gets merged this call —
    /// it will be merged by a FUTURE mergeView/mergeBackStorage call when it becomes the oldest.
    /// If the deque already has N pending layers, this call merges the Nth-oldest, not the (N+1)th
    /// just pushed. Callers that need the pushed layer's writes to reach the backend immediately
    /// must drain the deque first (call mergeBackStorage in a loop until empty).
    ///
    /// Caveats:
    /// 1. NOT atomic: pushView and mergeBackStorage are independent critical sections.
    /// 2. Empty-mutable no-op: a view with no writes does NOT advance the merge pipeline.
    task::Task<void> mergeView(ViewType view)
    {
        if (!view.m_mutableStorage)
            co_return;
        pushView(std::move(view));
        co_await mergeBackStorage();
    }

    void popFrontStorage()
    {
        std::unique_lock lock(m_listMutex);
        if (!m_storages.empty())
        {
            m_storages.pop_front();
        }
    }

private:
    /// Shared merge body of mergeBackStorage / mergeToBackends — the only difference
    /// between the two is whether a queued layer participates in the merge.
    /// Private on purpose: every other public mutator on this class
    /// self-locks; this body performs an unlocked storage2::merge into the backends,
    /// so exposing it would let a caller race mergeBackStorage on m_latestBackend.
    /// mergeBackStorage/mergeToBackends hold m_mergeMutex around the call.
    task::Task<void> mergeIntoBackends(auto&... storages)
    {
        if constexpr (withCacheStorage)
        {
            tbb::parallel_invoke(
                [&]() {
                    ittapi::Report report(ittapi::ITT_DOMAINS::instance().STORAGE2,
                        ittapi::ITT_DOMAINS::instance().MERGE_BACKEND);
                    task::tbb::syncWait(storage2::merge(m_latestBackend, storages...));
                },
                [&]() {
                    ittapi::Report report(ittapi::ITT_DOMAINS::instance().STORAGE2,
                        ittapi::ITT_DOMAINS::instance().MERGE_CACHE);
                    task::tbb::syncWait(storage2::merge(m_cacheStorage.get(), storages...));
                });
        }
        else
        {
            ittapi::Report report(ittapi::ITT_DOMAINS::instance().STORAGE2,
                ittapi::ITT_DOMAINS::instance().MERGE_BACKEND);
            co_await storage2::merge(m_latestBackend, storages...);
        }
        co_return;
    }

public:
    task::Task<std::shared_ptr<MutableStorage>> mergeBackStorage(auto&... extraStorages)
    {
        std::unique_lock mergeLock(m_mergeMutex);
        std::unique_lock listLock(m_listMutex);
        if (m_storages.empty())
        {
            BOOST_THROW_EXCEPTION(NotExistsImmutableStorageError{});
        }
        auto backStoragePtr = m_storages.back();
        auto& backStorage = *backStoragePtr;
        listLock.unlock();

        co_await mergeIntoBackends(backStorage, extraStorages...);

        listLock.lock();
        m_storages.pop_back();

        co_return backStoragePtr;
    }

    /// Merge the given storages into the latest backend (and the cache storage when
    /// enabled) WITHOUT taking a queued layer — mergeBackStorage's counterpart for a
    /// committer whose queued layer was already drained by someone else (mergeBackStorage
    /// throws NotExistsImmutableStorageError on an empty deque; this helper never touches
    /// the deque).
    task::Task<void> mergeToBackends(auto&... fromStorage)
    {
        std::unique_lock mergeLock(m_mergeMutex);
        co_await mergeIntoBackends(fromStorage...);
    }

    /// Publish the durable block before touching the cache. If cache refresh fails, drop it
    /// so future non-snapshot reads fall through to disk.
    task::Task<void> mergeFinalized(auto&... fromStorage)
    {
        std::unique_lock mergeLock(m_mergeMutex);
        co_await storage2::merge(m_latestBackend, fromStorage...);
        if constexpr (withCacheStorage)
        {
            try
            {
                co_await storage2::merge(m_cacheStorage.get(), fromStorage...);
            }
            catch (...)
            {
                m_cacheStorage.get().clear();
            }
        }
    }

    /// Cache-layer read (nullopt when this composition has no cache layer — a caller
    /// cannot distinguish that from "key absent"; the intended consumer, the engine's
    /// canonicalize undo journal, is a follow-up (OpScheduler.h marks it so) and will
    /// pair this with writeCacheLayer: mergeToBackends merges into backend AND cache,
    /// so a failed batch must restore BOTH or the cache keeps half-applied canonical
    /// state that fork()/forkCommitted() read first).
    task::Task<std::optional<Value>> readCacheLayer(Key key)
    {
        if constexpr (withCacheStorage)
        {
            co_return co_await storage2::readOne(m_cacheStorage.get(), std::move(key));
        }
        else
        {
            co_return std::nullopt;
        }
    }

    /// Cache-layer counterpart of readCacheLayer: write @p value, or remove the key when
    /// absent. No-op without a cache layer.
    task::Task<void> writeCacheLayer(Key key, std::optional<Value> value)
    {
        if constexpr (withCacheStorage)
        {
            if (value.has_value())
            {
                co_await storage2::writeOne(
                    m_cacheStorage.get(), std::move(key), std::move(*value));
            }
            else
            {
                co_await storage2::removeOne(m_cacheStorage.get(), std::move(key));
            }
        }
        co_return;
    }

    auto fork(CheckpointName const& blockhash)
    {
        auto openedBackend = m_backendStorage.get().open(blockhash);
        using HistoricalViewType =
            View<MutableStorageType, void, std::decay_t<decltype(openedBackend)>>;
        HistoricalViewType view(std::move(openedBackend));
        // Read-only historical view: no mutable, no immutable, no cache
        return view;
    }

    BackendStorage& backendStorage() { return m_backendStorage; }

    OpenedStorage& latestBackend() { return m_latestBackend; }
};

}  // namespace bcos::storage2
