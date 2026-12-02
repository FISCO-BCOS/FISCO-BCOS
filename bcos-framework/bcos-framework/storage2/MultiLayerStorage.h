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
/// @brief Layered storage composition: mutable views over backend and cache layers
/// with fork/merge semantics.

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
#include <concepts>
#include <deque>
#include <functional>
#include <range/v3/view/indirect.hpp>
#include <ranges>
#include <type_traits>
#include <variant>

namespace bcos::storage2
{

DERIVE_BCOS_EXCEPTION(DuplicateMutableStorageError);
DERIVE_BCOS_EXCEPTION(DuplicateMutableViewError);
DERIVE_BCOS_EXCEPTION(NonExistsKeyIteratorError);
DERIVE_BCOS_EXCEPTION(NotExistsMutableStorageError);
DERIVE_BCOS_EXCEPTION(NotExistsImmutableStorageError);
DERIVE_BCOS_EXCEPTION(UnexceptNotExistsValue);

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
    constexpr static bool withOrdered = MutableStorageType::withOrdered && [] {
        if constexpr (requires { BackendStorageType::withOrdered; })
        {
            return BackendStorageType::withOrdered;
        }
        return true;
    }();
    constexpr static bool withConcurrent = MutableStorageType::withConcurrent || [] {
        if constexpr (requires { BackendStorageType::withConcurrent; })
        {
            return BackendStorageType::withConcurrent;
        }
        return false;
    }();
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
    View(BackendStorage* backendStorage) : m_backendStorage(backendStorage) {}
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

    /// Borrow this view with the requested layers. includeMutable preserves the current private
    /// delta; includeImmutable preserves all parent pending layers. The returned view must not
    /// outlive this view when the backend is an owned snapshot.
    View fork(bool includeMutable, bool includeImmutable)
    {
        auto parent = [&]() {
            if constexpr (withCacheStorage)
            {
                if (m_cacheStorage)
                {
                    return View(&backendStorageRef(), *m_cacheStorage);
                }
            }
            return View(&backendStorageRef());
        }();
        if (includeMutable)
        {
            parent.m_mutableStorage = m_mutableStorage;
        }
        if (includeImmutable)
        {
            parent.m_immutableStorages = m_immutableStorages;
        }
        return parent;
    }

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

    /// Create a view over the current backend. includeImmutable includes all currently queued
    /// pending layers; includeMutable creates a fresh mutable layer for block execution.
    /// The defaults preserve the historical read-only, all-pending-layers fork behavior.
    ViewType fork(bool includeMutable = false, bool includeImmutable = true)
    {
        std::unique_lock lock(m_listMutex);
        auto view = [&]() {
            if constexpr (withCacheStorage)
            {
                return ViewType(&m_latestBackend, m_cacheStorage);
            }
            else
            {
                return ViewType(&m_latestBackend);
            }
        }();
        if (includeImmutable)
        {
            view.m_immutableStorages = m_storages;
        }
        if (includeMutable)
        {
            view.newMutable();
        }
        return view;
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
            return fork(false, false);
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
        return withLayers(fork(false, false), std::move(layers));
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
    /// state that fork()/fork(false, false) read first).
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
