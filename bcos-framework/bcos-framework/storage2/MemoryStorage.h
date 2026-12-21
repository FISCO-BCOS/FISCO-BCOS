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

/// @file MemoryStorage.h
/// @brief In-memory Storage2 backend: ordered/concurrent buckets, logical deletion
/// and the merge primitives (each merge destination needs its own copy of a row).

#pragma once

#include "Storage.h"
#include "bcos-task/Immediate.h"
#include "bcos-utilities/Overloaded.h"
#include <oneapi/tbb/parallel_for.h>
#include <oneapi/tbb/rw_mutex.h>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/identity.hpp>
#include <boost/multi_index/key.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index_container.hpp>
#include <boost/throw_exception.hpp>
#include <concepts>
#include <memory>
#include <optional>
#include <ranges>
#include <type_traits>
#include <utility>

namespace bcos::storage2::memory_storage
{

struct TransparentHash
{
    using is_transparent = void;
    template <typename T>
    std::size_t operator()(T&& val) const
    {
        return std::hash<std::decay_t<T>>{}(std::forward<T>(val));
    }
};

struct NullLock
{
    NullLock(auto&&... /*unused*/) {}
    constexpr bool try_acquire(auto&&... /*unused*/) { return true; }
    constexpr void release() {}
    static constexpr bool upgrade_to_writer() { return true; }
};

template <class Object>
concept HasMemberSize = requires(Object object) {
    { object.size() } -> std::integral;
};

struct Empty
{
};

enum Attribute : uint8_t
{
    UNORDERED = 0,
    ORDERED = 1,
    CONCURRENT = 1 << 1,
    LRU = 1 << 2,
    LOGICAL_DELETION = 1 << 3
};

template <class KeyType, class ValueType = Empty, uint8_t attribute = Attribute::UNORDERED,
    class HasherType = TransparentHash, class Equal = std::equal_to<>,
    class BucketHasherType = HasherType>
class MemoryStorage
{
public:
    constexpr static bool withOrdered = (attribute & Attribute::ORDERED) != 0;
    constexpr static bool withConcurrent = (attribute & Attribute::CONCURRENT) != 0;
    constexpr static bool withLRU = (attribute & Attribute::LRU) != 0;
    constexpr static bool withLogicalDeletion = (attribute & Attribute::LOGICAL_DELETION) != 0;

    using Key = KeyType;
    using Value = ValueType;
    using BucketHasher = BucketHasherType;

    MemoryStorage(unsigned buckets = 0, int64_t capacity = DEFAULT_CAPACITY)
    {
        if constexpr (withConcurrent)
        {
            m_buckets = decltype(m_buckets)(buckets == 0 ? getBucketSize() : buckets);
        }
        if constexpr (withLRU)
        {
            m_maxCapacity = capacity;
        }
    }
    MemoryStorage(const MemoryStorage& other)
      : MemoryStorage(static_cast<unsigned>(other.m_buckets.size()))
    {
        std::vector<std::unique_ptr<Lock>> locks;
        locks.reserve(other.m_buckets.size());
        for (auto& bucket : const_cast<MemoryStorage&>(other).m_buckets)
        {
            locks.emplace_back(std::make_unique<Lock>(bucket.mutex, false));
        }

        if constexpr (withLRU)
        {
            m_maxCapacity = other.m_maxCapacity;
        }
        for (auto index = 0U; index < other.m_buckets.size(); ++index)
        {
            auto& bucket = other.m_buckets[index];
            m_buckets[index].container = bucket.container;
            m_buckets[index].capacity = bucket.capacity;
        }
    }
    MemoryStorage(MemoryStorage&&) noexcept = default;
    MemoryStorage& operator=(const MemoryStorage&) = default;
    MemoryStorage& operator=(MemoryStorage&&) noexcept = default;
    ~MemoryStorage() noexcept = default;

    constexpr unsigned getBucketSize()
    {
        return withConcurrent ? std::thread::hardware_concurrency() * 2 + 1 : 1;  // Magic
    }

    static_assert(withOrdered || !std::is_void_v<HasherType>);
    static_assert(!withConcurrent || !std::is_void_v<BucketHasherType>);

    constexpr static unsigned DEFAULT_CAPACITY = 32 * 1024 * 1024;  // For mru
    using Mutex = std::conditional_t<withConcurrent, tbb::rw_mutex, Empty>;
    using Lock = std::conditional_t<withConcurrent, tbb::rw_mutex::scoped_lock, NullLock>;
    using DataValue = StorageValueType<Value>;

    static int64_t getSize(const DataValue& object)
    {
        return std::visit([](const auto& value) { return getSize(value); }, object);
    }
    static int64_t getSize(auto const& object)
    {
        using ObjectType = std::remove_cvref_t<decltype(object)>;
        if constexpr (HasMemberSize<ObjectType>)
        {
            return object.size();
        }
        // Treat any no-size() object as trivial
        return sizeof(ObjectType);
    }

    struct Data
    {
        KeyType key;
        DataValue value;
    };

    using IndexType = std::conditional_t<withOrdered,
        boost::multi_index::ordered_unique<boost::multi_index::member<Data, KeyType, &Data::key>,
            std::less<>>,
        boost::multi_index::hashed_unique<boost::multi_index::member<Data, KeyType, &Data::key>,
            HasherType, Equal>>;
    using Container = std::conditional_t<withLRU,
        boost::multi_index_container<Data,
            boost::multi_index::indexed_by<IndexType, boost::multi_index::sequenced<>>>,
        boost::multi_index_container<Data, boost::multi_index::indexed_by<IndexType>>>;
    struct Bucket
    {
        Container container;
        [[no_unique_address]] Mutex mutex;  // For concurrent
        [[no_unique_address]] std::conditional_t<withLRU, int64_t, Empty> capacity = {};  // LRU
    };
    using Buckets = std::conditional_t<withConcurrent, std::vector<Bucket>, std::array<Bucket, 1>>;

    Buckets m_buckets;
    [[no_unique_address]] std::conditional_t<withLRU, int64_t, Empty> m_maxCapacity;

    void setMaxCapacity(int64_t capacity)
        requires withLRU
    {
        m_maxCapacity = capacity;
    }

    // The copy constructor locks every source bucket while copying its contents.
    MemoryStorage readSnapshot() { return MemoryStorage(*this); }

    void clear()
    {
        for (auto& bucket : m_buckets)
        {
            Lock lock(bucket.mutex, true);
            bucket.container.clear();
            if constexpr (withLRU)
            {
                bucket.capacity = {};
            }
        }
    }

    size_t getBucketIndex(auto const& key)
    {
        if constexpr (!withConcurrent)
        {
            return 0;
        }
        else
        {
            auto hash = typename MemoryStorage::BucketHasher{}(key);
            return hash % m_buckets.size();
        }
    }

    Bucket& getBucket(auto const& key) noexcept
    {
        if constexpr (!withConcurrent)
        {
            return m_buckets[0];
        }
        else
        {
            auto index = getBucketIndex(key);
            return m_buckets[index];
        }
    }

    void updateLRUAndCheck(
        Bucket& bucket, typename Container::template nth_index<0>::type::iterator entryIt)
        requires withLRU
    {
        auto& index = bucket.container.template get<1>();
        auto seqIt = index.iterator_to(*entryIt);
        index.relocate(index.end(), seqIt);

        while (bucket.capacity > m_maxCapacity && !bucket.container.empty())
        {
            auto const& item = index.front();
            bucket.capacity -= (getSize(item.key) + getSize(item.value));
            index.pop_front();
        }
    }

    auto readOneRaw(const auto& key, auto&&... /*args*/) -> task::Immediate<DataValue>
    {
        auto& bucket = this->getBucket(key);
        Lock lock(bucket.mutex, false);

        auto const& index = bucket.container.template get<0>();
        if (auto it = index.find(key); it != index.end())
        {
            if constexpr (withLRU)
            {
                if (lock.upgrade_to_writer())
                {
                    updateLRUAndCheck(bucket, it);
                }
            }
            return it->value;
        }
        return DataValue{};
    }

    auto readSomeRaw(std::ranges::input_range auto&& keys, auto&&... args)
        -> task::Immediate<std::vector<DataValue>>
    {
        std::vector<DataValue> values;
        if constexpr (std::ranges::sized_range<decltype(keys)>)
        {
            values.reserve(std::ranges::size(keys));
        }
        for (auto&& key : keys)
        {
            auto rawValue =
                readOneRaw(std::forward<decltype(key)>(key), std::forward<decltype(args)>(args)...);
            values.emplace_back(std::move(rawValue.value()));
        }
        return values;
    }

    static std::optional<Value> toOptional(DataValue&& value)
    {
        if (auto* typed = std::get_if<Value>(std::addressof(value)))
        {
            return std::make_optional(std::move(*typed));
        }
        return std::nullopt;
    }

    bool writeOne(
        Bucket& bucket, auto key, auto value, bool ignoreLogicalDeletion, bool insertOnly = false)
    {
        auto const& index = bucket.container.template get<0>();
        int64_t updatedCapacity = 0;
        constexpr static auto deleteOP =
            std::is_same_v<std::decay_t<decltype(value)>, DELETED_TYPE>;

        bool found = false;
        auto it = [&]() {
            if constexpr (withOrdered)
            {
                auto it = index.lower_bound(key);
                found = (it != index.end() && it->key == key);
                return it;
            }
            else
            {
                auto it = index.find(key);
                found = (it != index.end());
                return it;
            }
        }();

        if (found)
        {
            if (insertOnly)
            {
                return false;
            }
            if (!deleteOP || (withLogicalDeletion && !ignoreLogicalDeletion))
            {
                bucket.container.modify(it, [&](Data& data) mutable {
                    if constexpr (withLRU)
                    {
                        updatedCapacity = getSize(data.value);
                    }
                    data.value.template emplace<decltype(value)>(std::move(value));
                    if constexpr (withLRU)
                    {
                        updatedCapacity = getSize(data.value) - updatedCapacity;
                    }
                });
            }
            else
            {
                if constexpr (withLRU)
                {
                    updatedCapacity = -(getSize(it->key) + getSize(it->value));
                }
                it = bucket.container.erase(it);
            }
        }
        else
        {
            if (!deleteOP || (withLogicalDeletion && !ignoreLogicalDeletion))
            {
                it = bucket.container.emplace_hint(
                    it, Data{.key = Key{std::move(key)}, .value = {std::move(value)}});
                if constexpr (withLRU)
                {
                    updatedCapacity = getSize(it->key) + getSize(it->value);
                }
            }
        }

        if constexpr (withLRU && !deleteOP)
        {
            bucket.capacity += updatedCapacity;
            updateLRUAndCheck(bucket, it);
        }
        return !found;
    }

    void removeSome(std::ranges::input_range auto&& keys, bool ignoreLogicalDeletion)
    {
        for (auto&& key : keys)
        {
            auto& bucket = getBucket(key);
            Lock lock(bucket.mutex, true);
            writeOne(bucket, std::forward<decltype(key)>(key), deleteItem, ignoreLogicalDeletion);
        }
    }

    auto readSome(std::ranges::input_range auto&& keys, auto&&... args)
        -> task::Immediate<std::vector<std::optional<Value>>>
    {
        std::vector<std::optional<Value>> values;
        if constexpr (std::ranges::sized_range<decltype(keys)>)
        {
            values.reserve(std::ranges::size(keys));
        }
        for (auto&& key : keys)
        {
            auto rawValue =
                readOneRaw(std::forward<decltype(key)>(key), std::forward<decltype(args)>(args)...);
            values.emplace_back(toOptional(std::move(rawValue.value())));
        }
        return values;
    }

    auto readOne(auto key, auto&&... args) -> task::Immediate<std::optional<Value>>
    {
        auto rawValue = readOneRaw(std::move(key), std::forward<decltype(args)>(args)...);
        return toOptional(std::move(rawValue.value()));
    }

    auto existsOne(auto key, auto&&... args) -> task::Immediate<bool>
    {
        auto rawValue = readOneRaw(std::move(key), std::forward<decltype(args)>(args)...);
        return toOptional(std::move(rawValue.value())).has_value();
    }

    task::Immediate<void> writeOne(auto key, auto value)
    {
        auto& bucket = getBucket(key);
        Lock lock(bucket.mutex, true);
        writeOne(bucket, std::move(key), std::move(value), false);
        return {};
    }

    task::Immediate<bool> insertIfAbsent(auto key, auto value)
    {
        auto& bucket = getBucket(key);
        Lock lock(bucket.mutex, true);
        return {writeOne(bucket, std::move(key), std::move(value), false, /*insertOnly=*/true)};
    }

    task::Immediate<bool> writeOneIf(
        auto key, auto value, std::predicate<Value const&> auto predicate)
    {
        auto& bucket = getBucket(key);
        [[maybe_unused]] Lock lock(bucket.mutex, true);

        // Read existing value and evaluate predicate under the same lock
        auto const& index = bucket.container.template get<0>();
        bool shouldWrite = true;
        if (auto it = index.find(key); it != index.end())
        {
            shouldWrite = std::visit(bcos::overloaded{[](DELETED_TYPE) { return true; },
                                         [](NOT_EXISTS_TYPE) { return true; },
                                         [&](Value const& itValue) { return predicate(itValue); }},
                it->value);
        }

        if (!shouldWrite)
        {
            return {false};
        }

        writeOne(bucket, std::move(key), std::move(value), false);
        return {true};
    }

    task::Immediate<void> writeSome(std::ranges::input_range auto&& keyValues)
    {
        using Range = decltype(keyValues);
        using Element = std::ranges::range_reference_t<Range>;
        constexpr bool mayBorrow = std::is_lvalue_reference_v<Range> ||
                                   std::ranges::borrowed_range<Range> ||
                                   std::ranges::view<std::remove_cvref_t<Range>>;

        for (auto&& [key, value] : keyValues)
        {
            auto& bucket = getBucket(key);
            Lock lock(bucket.mutex, true);
            // Copy elements that may belong to the caller; only consume elements generated
            // by a view or owned by an rvalue range.
            if constexpr (mayBorrow && std::is_lvalue_reference_v<Element>)
            {
                writeOne(bucket, key, value, false);
            }
            else
            {
                writeOne(bucket, std::forward<decltype(key)>(key),
                    std::forward<decltype(value)>(value), false);
            }
        }
        return {};
    }

    task::Immediate<void> removeOne(auto key)
    {
        removeSome(std::ranges::views::single(std::move(key)), false);
        return {};
    }

    // FIB-157: predicate-guarded remove. Atomically reads the existing value and removes it
    // only if predicate(existing) is true. The read, predicate evaluation and remove all
    // happen under the same bucket-level writer lock, so a concurrent writer cannot publish
    // a fresher value between the read and the remove.
    task::Immediate<bool> removeOneIf(auto key, std::predicate<Value const&> auto predicate)
    {
        auto& bucket = getBucket(key);
        [[maybe_unused]] Lock lock(bucket.mutex, true);

        auto const& index = bucket.container.template get<0>();
        auto it = index.find(key);
        if (it == index.end())
        {
            return {false};
        }
        bool shouldRemove =
            std::visit(bcos::overloaded{[](DELETED_TYPE) { return false; },
                           [](NOT_EXISTS_TYPE) { return false; },
                           [&](Value const& itValue) { return predicate(itValue); }},
                it->value);

        if (!shouldRemove)
        {
            return {false};
        }

        // Reuse the writeOne(deleteItem) path under the same lock to keep LRU bookkeeping
        // and logical-deletion semantics consistent with removeSome().
        writeOne(bucket, std::move(key), deleteItem, /*ignoreLogicalDeletion=*/false);
        return {true};
    }

    task::Immediate<void> removeOne(auto key, auto... tags)
    {
        constexpr bool physical = contains_tag_v<BYPASS_LOGICAL_DELETE_TYPE, decltype(tags)...>;
        removeSome(std::ranges::views::single(std::move(key)), physical);
        return {};
    }

    task::Immediate<void> removeSome(std::ranges::input_range auto&& keys)
    {
        removeSome(std::forward<decltype(keys)>(keys), false);
        return {};
    }

    task::Immediate<void> removeSome(std::ranges::input_range auto&& keys, auto... tags)
    {
        constexpr bool physical = contains_tag_v<BYPASS_LOGICAL_DELETE_TYPE, decltype(tags)...>;
        removeSome(std::forward<decltype(keys)>(keys), physical);
        return {};
    }

    task::Immediate<void> merge(MemoryStorage& fromStorage)
        requires(!std::is_const_v<decltype(fromStorage)>)
    {
        for (auto&& [bucket, fromBucket] :
            std::ranges::views::zip(m_buckets, fromStorage.m_buckets))
        {
            Lock toLock(bucket.mutex, true);
            Lock fromLock(fromBucket.mutex, true);

            auto& toIndex = bucket.container.template get<0>();
            auto& fromIndex = fromBucket.container.template get<0>();

            if (toIndex.empty())
            {
                toIndex.swap(fromIndex);
                continue;
            }
            auto hintIt = toIndex.end();
            while (!fromIndex.empty())
            {
                auto node = fromIndex.extract(fromIndex.begin());
                hintIt = toIndex.insert(hintIt, std::move(node));
                if (!node.empty())
                {
                    hintIt = toIndex.insert(toIndex.erase(hintIt), std::move(node));
                }
            }
        }
        return {};
    }
    class Iterator
    {
    private:
        size_t m_bucketIndex{};
        std::reference_wrapper<Buckets> m_buckets;
        std::unique_ptr<Lock> m_bucketLock;
        std::ranges::iterator_t<Container> m_begin;
        std::ranges::iterator_t<Container> m_end;

        void updateIterator()
        {
            if constexpr (withConcurrent)
            {
                m_bucketLock = std::make_unique<Lock>(m_buckets.get()[m_bucketIndex].mutex, false);
            }
            m_begin = (m_buckets.get()[m_bucketIndex]).container.begin();
            m_end = (m_buckets.get()[m_bucketIndex]).container.end();
        }

    public:
        Iterator(Buckets& buckets) : m_buckets(buckets) { updateIterator(); }

        auto next()
        {
            std::optional<std::tuple<Key const&, DataValue const&>> result;
            if (m_begin != m_end)
            {
                auto const& data = *m_begin;
                result.emplace(std::make_tuple(std::cref(data.key), std::cref(data.value)));
                ++m_begin;
                return task::Immediate(std::move(result));
            }

            if (m_bucketIndex + 1 < m_buckets.get().size())
            {
                ++m_bucketIndex;
                updateIterator();
                return next();
            }
            return task::Immediate(std::move(result));
        }

        auto seek(const auto& key)
            // TODO: need !withConcurrent, fix benchmarkScheduler
            // requires(!withConcurrent && withOrdered)
            requires withOrdered
        {
            auto const& index = m_buckets.get()[m_bucketIndex].container.template get<0>();
            m_begin = index.lower_bound(std::forward<decltype(key)>(key));
        }
    };

    auto range() { return task::Immediate(Iterator(m_buckets)); }

    auto range(RANGE_SEEK_TYPE /*unused*/, const auto& key)
        // TODO: need !withConcurrent, fix benchmarkScheduler
        // requires(!withConcurrent && withOrdered)
        requires withOrdered
    {
        auto iterator = Iterator(m_buckets);
        iterator.seek(key);
        return task::Immediate(std::move(iterator));
    }

    void mergeConcurrent(MemoryStorage& toStorage)
        requires withConcurrent
    {}
    template <class FromStorage, class... FromStorages>
    void mergeConcurrent(
        MemoryStorage& toStorage, FromStorage& fromStorage, FromStorages&... fromStorages)
        requires(withConcurrent && !FromStorage::withConcurrent &&
                 (... && (!FromStorages::withConcurrent)))
    {
        auto& bucket = fromStorage.m_buckets[0];
        auto& index = bucket.container.template get<0>();
        auto sortedList = std::ranges::views::transform(index,
                              [&](typename std::decay_t<FromStorage>::Data const& data) {
                                  return std::make_tuple(
                                      std::addressof(data), toStorage.getBucketIndex(data.key));
                              }) |
                          std::ranges::to<std::vector>();
        std::sort(sortedList.begin(), sortedList.end(), [](auto const& left, auto const& right) {
            return std::get<1>(left) < std::get<1>(right);
        });
        auto chunks = std::ranges::views::chunk_by(sortedList, [](auto const& left,
                                                                   auto const& right) {
            return std::get<1>(left) == std::get<1>(right);
        }) | std::ranges::to<std::vector>();
        tbb::parallel_for(tbb::blocked_range<size_t>(0U, chunks.size()), [&](auto const& range) {
            for (auto i = range.begin(); i < range.end(); ++i)
            {
                auto& chunk = chunks[i];
                auto index = std::get<1>(chunk.front());
                auto& bucket = toStorage.m_buckets[index];
                Lock lock(bucket.mutex, true);

                for (auto& [data, _] : chunk)
                {
                    auto&& [key, value] = *data;
                    // A copy, spelled as one. The source is const-bound (the transform
                    // lambda above takes Data const&), so innerValue deduces const and
                    // this line was ALREADY a copy when it read std::move(innerValue) —
                    // a const rvalue selects the copy constructor. Keep it explicit so
                    // nobody "optimizes" it into a real move: mergeIntoBackends merges
                    // the SAME source storage into the backend and the cache in
                    // parallel (tbb::parallel_invoke), so two mergeConcurrent passes
                    // read this source concurrently, and a real move here would let the
                    // second pass write a moved-from (gutted) Entry — one layer silently
                    // corrupted. Recovering the move needs an explicit move-and-erase
                    // contract on the source, agreed with every caller of
                    // mergeBackStorage/mergeToBackends — not a silent move here.
                    std::visit(
                        [&](auto& innerValue) {
                            toStorage.writeOne(bucket, key, innerValue, false);
                        },
                        value);
                }
            }
        });
        mergeConcurrent(toStorage, fromStorages...);
    }

    template <class... FromStorages>
        requires(withConcurrent && (... && (!FromStorages::withConcurrent)))
    task::Immediate<void> merge(FromStorages&... fromStorage)
    {
        mergeConcurrent(*this, fromStorage...);
        return {};
    }
};

}  // namespace bcos::storage2::memory_storage
