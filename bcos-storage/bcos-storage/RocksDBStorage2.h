#pragma once
#include "bcos-framework/storage2/Storage.h"
#include "bcos-task/Immediate.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/Error.h"
#include "bcos-utilities/Exceptions.h"
#include <rocksdb/db.h>
#include <rocksdb/iterator.h>
#include <rocksdb/options.h>
#include <rocksdb/slice.h>
#include <rocksdb/snapshot.h>
#include <boost/throw_exception.hpp>
#include <memory>
#include <optional>
#include <range/v3/view/chunk.hpp>
#include <ranges>
#include <type_traits>
#include <variant>

namespace bcos::storage2::rocksdb
{

namespace detail
{
struct EncodeProbe
{
    void operator()(bytesConstRef) const noexcept {}
    void operator()(::rocksdb::SliceParts) const noexcept {}
};
}  // namespace detail

template <class ResolverType, class Item>
concept PartEncoder = requires(ResolverType& resolver, const Item& item) {
    { resolver.encodeParts(item, detail::EncodeProbe{}) } -> std::same_as<void>;
};

template <class ResolverType, class Item>
concept ContiguousEncoder = requires(ResolverType& resolver, const Item& item) {
    { resolver.encode(item, detail::EncodeProbe{}) } -> std::same_as<void>;
};

template <class ResolverType, class Item>
concept Encoder = PartEncoder<ResolverType, Item> || ContiguousEncoder<ResolverType, Item>;

template <class ResolverType, class Item>
concept Resolver = Encoder<ResolverType, Item> && requires(ResolverType& resolver) {
    { resolver.decode(std::string_view{}) } -> std::convertible_to<Item>;
};

DERIVE_BCOS_EXCEPTION(RocksDBException);
DERIVE_BCOS_EXCEPTION(ResolverException);

template <class KeyType, class ValueType, Resolver<KeyType> KeyResolver,
    Resolver<ValueType> ValueResolver>
class RocksDBStorage2
{
public:
    // Opt-in marker for MPTPruner's kParallelSweepSafe (bcos-ledger/mpt/MPTPruner.h): every
    // RANGE_SEEK iterator pins its own snapshot and deletes go through the thread-safe DB
    // handle, so concurrent shard iterators plus delete batches are safe on this backend.
    static constexpr bool kConcurrentSweepSafe = true;

private:
    std::variant<std::reference_wrapper<::rocksdb::DB>, std::unique_ptr<::rocksdb::DB>> m_rocksDB;
    [[no_unique_address]] KeyResolver m_keyResolver;
    [[no_unique_address]] ValueResolver m_valueResolver;
    using Snapshot = std::shared_ptr<const ::rocksdb::Snapshot>;
    Snapshot m_snapshot;

    ::rocksdb::DB& rocksDBRef() noexcept
    {
        return std::visit(
            [](auto& handle) -> ::rocksdb::DB& {
                using Handle = std::decay_t<decltype(handle)>;
                if constexpr (std::is_same_v<Handle, std::reference_wrapper<::rocksdb::DB>>)
                {
                    return handle.get();
                }
                else
                {
                    return *handle;
                }
            },
            m_rocksDB);
    }

    // The continuation runs before encodeParts()/encode() returns, keeping all borrowed parts
    // alive. Nested key/value continuations extend that lifetime through WriteBatch::Put/Delete.
    // Keys must produce an encoding; values without an encoding are skipped.
    template <typename ResolverType, typename Item, typename Sink>
        requires Encoder<ResolverType, std::remove_cvref_t<Item>>
    static bool encodeOptional(ResolverType& resolver, Item&& item, Sink&& sink)
    {
        bool encoded = false;
        auto continuation = [&](::rocksdb::SliceParts parts) {
            if (encoded) [[unlikely]]
            {
                BOOST_THROW_EXCEPTION(
                    ResolverException{} << errinfo_comment(
                        "Resolver invoked the encoding continuation more than once"));
            }
            if (parts.num_parts < 0 || (parts.num_parts > 0 && parts.parts == nullptr)) [[unlikely]]
            {
                BOOST_THROW_EXCEPTION(ResolverException{}
                                      << errinfo_comment("Resolver produced invalid slice parts"));
            }
            encoded = true;
            sink(parts);
        };

        using ItemType = std::remove_cvref_t<Item>;
        if constexpr (PartEncoder<ResolverType, ItemType>)
        {
            resolver.encodeParts(std::forward<Item>(item), std::move(continuation));
        }
        else
        {
            resolver.encode(std::forward<Item>(item), [&](bytesConstRef data) {
                ::rocksdb::Slice part(reinterpret_cast<const char*>(data.data()), data.size());
                continuation(::rocksdb::SliceParts(&part, 1));
            });
        }
        return encoded;
    }

    template <typename ResolverType, typename Item, typename Sink>
        requires Encoder<ResolverType, std::remove_cvref_t<Item>>
    static void encodeRequired(ResolverType& resolver, Item&& item, Sink&& sink)
    {
        if (!encodeOptional(resolver, std::forward<Item>(item), std::forward<Sink>(sink)))
            [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(
                ResolverException{} << errinfo_comment("Key resolver produced no encoding"));
        }
    }

    template <typename ResolverType, typename Item, typename Continuation>
        requires Encoder<ResolverType, std::remove_cvref_t<Item>>
    static auto withKeySlice(ResolverType& resolver, Item&& item, Continuation&& continuation)
        -> std::invoke_result_t<Continuation, const ::rocksdb::Slice&>
    {
        using Result = std::invoke_result_t<Continuation, const ::rocksdb::Slice&>;
        static_assert(!std::is_void_v<Result>, "Key continuation must return a result");
        std::optional<Result> result;
        auto consume = [&](const ::rocksdb::Slice& slice) { result.emplace(continuation(slice)); };

        encodeRequired(resolver, std::forward<Item>(item), [&](::rocksdb::SliceParts parts) {
            if (parts.num_parts == 0)
            {
                consume(::rocksdb::Slice{});
            }
            else if (parts.num_parts == 1)
            {
                consume(parts.parts[0]);
            }
            else
            {
                std::string buffer;
                ::rocksdb::Slice contiguous(parts, &buffer);
                consume(contiguous);
            }
        });
        return std::move(result.value());
    }

    Snapshot pinSnapshot()
    {
        if (m_snapshot)
        {
            return m_snapshot;
        }
        auto& db = rocksDBRef();
        auto const* snapshot = db.GetSnapshot();
        if (!snapshot)
        {
            BOOST_THROW_EXCEPTION(RocksDBException{} << errinfo_comment("Could not pin snapshot"));
        }
        return Snapshot(
            snapshot, [&db](const ::rocksdb::Snapshot* pinned) { db.ReleaseSnapshot(pinned); });
    }

    ::rocksdb::ReadOptions readOptions() const
    {
        ::rocksdb::ReadOptions options;
        options.snapshot = m_snapshot.get();
        return options;
    }

public:
    RocksDBStorage2(::rocksdb::DB& rocksDB) : m_rocksDB(rocksDB) {}
    RocksDBStorage2(std::unique_ptr<::rocksdb::DB> rocksDB) : m_rocksDB(std::move(rocksDB)) {}
    RocksDBStorage2(::rocksdb::DB& rocksDB, KeyResolver keyResolver, ValueResolver valueResolver)
      : m_rocksDB(rocksDB),
        m_keyResolver(std::move(keyResolver)),
        m_valueResolver(std::move(valueResolver))
    {}
    RocksDBStorage2(std::unique_ptr<::rocksdb::DB> rocksDB, KeyResolver keyResolver,
        ValueResolver valueResolver)
      : m_rocksDB(std::move(rocksDB)),
        m_keyResolver(std::move(keyResolver)),
        m_valueResolver(std::move(valueResolver))
    {}
    using Key = KeyType;
    using Value = ValueType;

    ::rocksdb::DB& rocksDB() noexcept { return rocksDBRef(); }
    ::rocksdb::DB const& rocksDB() const noexcept { return rocksDBRef(); }

    /// Point-in-time reads over a borrowed DB. The DB must outlive the returned handle.
    RocksDBStorage2 readSnapshot()
    {
        RocksDBStorage2 storage(rocksDBRef(), m_keyResolver, m_valueResolver);
        storage.m_snapshot = pinSnapshot();
        return storage;
    }

    // Batch reads encode into one contiguous arena so every Slice stays alive through MultiGet.
    auto readSomeRaw(std::ranges::input_range auto&& keys, auto&&... /*args*/)
        -> task::Immediate<std::vector<StorageValueType<ValueType>>>
    {
        std::string encodedKeys;
        std::vector<std::pair<size_t, size_t>> encodedKeyOffsets;
        if constexpr (std::ranges::sized_range<decltype(keys)>)
        {
            encodedKeyOffsets.reserve(std::ranges::size(keys));
        }
        for (auto&& key : keys)
        {
            auto offset = encodedKeys.size();
            encodeRequired(
                m_keyResolver, std::forward<decltype(key)>(key), [&](::rocksdb::SliceParts parts) {
                    for (int index = 0; index < parts.num_parts; ++index)
                    {
                        const auto& part = parts.parts[index];
                        if (part.size() != 0)
                        {
                            encodedKeys.append(part.data(), part.size());
                        }
                    }
                });
            encodedKeyOffsets.emplace_back(offset, encodedKeys.size() - offset);
        }

        std::vector<::rocksdb::PinnableSlice> results(encodedKeyOffsets.size());
        std::vector<::rocksdb::Status> status(encodedKeyOffsets.size());
        std::vector<::rocksdb::Slice> rocksDBKeys;
        rocksDBKeys.reserve(encodedKeyOffsets.size());
        auto const* encodedKeysData = encodedKeys.empty() ? "" : encodedKeys.data();
        for (auto [offset, size] : encodedKeyOffsets)
        {
            rocksDBKeys.emplace_back(encodedKeysData + offset, size);
        }
        rocksDBRef().MultiGet(readOptions(), rocksDBRef().DefaultColumnFamily(), rocksDBKeys.size(),
            rocksDBKeys.data(), results.data(), status.data());

        auto values =
            std::ranges::views::zip(results, status) |
            std::ranges::views::transform([&](auto tuple) -> StorageValueType<ValueType> {
                auto& [result, status] = tuple;
                if (!status.ok())
                {
                    if (!status.IsNotFound())
                    {
                        BOOST_THROW_EXCEPTION(
                            RocksDBException{} << bcos::Error::ErrorMessage(status.ToString()));
                    }
                    return {};
                }
                return {m_valueResolver.decode(result.ToStringView())};
            }) |
            std::ranges::to<std::vector>();
        return values;
    }

    auto readOneRaw(auto key, auto&&... args) -> task::Immediate<StorageValueType<ValueType>>
    {
        (void)sizeof...(args);

        return withKeySlice(m_keyResolver, std::move(key),
            [&](const ::rocksdb::Slice& encodedKey) -> StorageValueType<ValueType> {
                ::rocksdb::PinnableSlice result;
                auto status = rocksDBRef().Get(
                    readOptions(), rocksDBRef().DefaultColumnFamily(), encodedKey, &result);
                if (!status.ok())
                {
                    if (status.IsNotFound())
                    {
                        return {};
                    }
                    BOOST_THROW_EXCEPTION(
                        RocksDBException{} << bcos::Error::ErrorMessage(status.ToString()));
                }
                return {m_valueResolver.decode(result.ToStringView())};
            });
    }

    auto readSome(std::ranges::input_range auto&& keys, auto&&... args)
        -> task::Immediate<std::vector<std::optional<ValueType>>>
    {
        auto rawValues =
            readSomeRaw(std::forward<decltype(keys)>(keys), std::forward<decltype(args)>(args)...);
        return std::ranges::views::transform(rawValues.value(),
                   [](auto&& value) -> std::optional<ValueType> {
                       if (auto* entry = std::get_if<ValueType>(std::addressof(value)))
                       {
                           return std::make_optional(std::move(*entry));
                       }
                       return {};
                   }) |
               std::ranges::to<std::vector>();
    }

    auto readOne(auto key, auto&&... args) -> task::Immediate<std::optional<ValueType>>
    {
        auto rawValue = readOneRaw(std::move(key), std::forward<decltype(args)>(args)...);
        if (auto* typed = std::get_if<ValueType>(std::addressof(rawValue.value())))
        {
            return std::optional<ValueType>{std::move(*typed)};
        }
        return std::optional<ValueType>{};
    }

    task::Immediate<void> writeSome(std::ranges::input_range auto&& keyValues)
    {
        ::rocksdb::WriteBatch writeBatch;
        for (auto&& [key, value] : keyValues)
        {
            encodeRequired(m_keyResolver, key, [&](::rocksdb::SliceParts keyParts) {
                encodeOptional(m_valueResolver, value, [&](::rocksdb::SliceParts valueParts) {
                    writeBatch.Put(keyParts, valueParts);
                });
            });
        }

        ::rocksdb::WriteOptions options;
        if (auto status = rocksDBRef().Write(options, std::addressof(writeBatch)); !status.ok())
        {
            BOOST_THROW_EXCEPTION(RocksDBException{} << errinfo_comment(status.ToString()));
        }
        return {};
    }

    task::Immediate<void> writeOne(auto key, auto value)
    {
        if constexpr (std::is_same_v<std::decay_t<decltype(value)>, storage2::DELETED_TYPE>)
        {
            return removeOne(key);
        }
        else
        {
            ::rocksdb::WriteBatch writeBatch;
            bool valueEncoded = false;
            encodeRequired(m_keyResolver, key, [&](::rocksdb::SliceParts keyParts) {
                valueEncoded =
                    encodeOptional(m_valueResolver, value, [&](::rocksdb::SliceParts valueParts) {
                        writeBatch.Put(keyParts, valueParts);
                    });
            });
            if (!valueEncoded)
            {
                return {};
            }

            ::rocksdb::WriteOptions options;
            if (auto status = rocksDBRef().Write(options, &writeBatch); !status.ok())
            {
                BOOST_THROW_EXCEPTION(RocksDBException{} << errinfo_comment(status.ToString()));
            }
            return {};
        }
    }

    task::Immediate<void> removeOne(auto const& key, auto&&... /*args*/)
    {
        return removeSome(std::ranges::single_view(key));
    }

    task::Immediate<void> removeSome(std::ranges::input_range auto&& keys)
    {
        ::rocksdb::WriteBatch writeBatch;

        for (auto const& key : keys)
        {
            encodeRequired(m_keyResolver, key,
                [&writeBatch](::rocksdb::SliceParts keyParts) { writeBatch.Delete(keyParts); });
        }

        ::rocksdb::WriteOptions options;
        if (auto status = rocksDBRef().Write(options, &writeBatch); !status.ok())
        {
            BOOST_THROW_EXCEPTION(RocksDBException{} << errinfo_comment(status.ToString()));
        }

        return {};
    }

    // The empty-batch overload never suspends; the variadic overload below awaits a generic
    // storage's range()/next(), which may suspend, so it (and merge) remains a Task.
    task::Immediate<void> writeToBatch(::rocksdb::WriteBatch& writeBatch) { return {}; }
    task::Task<void> writeToBatch(
        ::rocksdb::WriteBatch& writeBatch, auto& storage, auto&... fromStorage)
    {
        auto range = co_await storage2::range(storage);
        while (auto keyValue = co_await range.next())
        {
            auto&& [key, variantValue] = *keyValue;
            encodeRequired(m_keyResolver, key, [&](::rocksdb::SliceParts keyParts) {
                if (auto* value = std::get_if<ValueType>(std::addressof(variantValue)))
                {
                    encodeOptional(m_valueResolver, *value, [&](::rocksdb::SliceParts valueParts) {
                        writeBatch.Put(keyParts, valueParts);
                    });
                }
                else
                {
                    writeBatch.Delete(keyParts);
                }
            });
        }
        co_await writeToBatch(writeBatch, fromStorage...);
    }

    task::Task<void> merge(auto&... fromStorage)
    {
        static thread_local std::unique_ptr<::rocksdb::WriteBatch> writeBatch;
        auto currentWriteBatch =
            writeBatch ? std::move(writeBatch) : std::make_unique<::rocksdb::WriteBatch>();

        co_await writeToBatch(*currentWriteBatch, fromStorage...);
        ::rocksdb::WriteOptions options;
        auto status = rocksDBRef().Write(options, currentWriteBatch.get());

        currentWriteBatch->Clear();
        if (!writeBatch || currentWriteBatch->Data().capacity() > writeBatch->Data().capacity())
        {
            writeBatch = std::move(currentWriteBatch);
        }

        if (!status.ok())
        {
            BOOST_THROW_EXCEPTION(RocksDBException{} << errinfo_comment(status.ToString()));
        }
    }

    class Iterator
    {
    private:
        Snapshot m_snapshot;
        std::unique_ptr<::rocksdb::Iterator> m_iterator;
        RocksDBStorage2* m_storage;

    public:
        Iterator(const Iterator&) = delete;
        Iterator(Iterator&&) noexcept = default;
        Iterator& operator=(const Iterator&) = delete;
        Iterator& operator=(Iterator&& iterator) noexcept
        {
            m_iterator = std::move(iterator.m_iterator);
            m_snapshot = std::move(iterator.m_snapshot);
            m_storage = iterator.m_storage;
            return *this;
        }
        Iterator(Snapshot snapshot, ::rocksdb::Iterator* iterator, RocksDBStorage2* storage)
          : m_snapshot(std::move(snapshot)), m_iterator(iterator), m_storage(storage)
        {}

        auto next()
        {
            task::Immediate<std::optional<std::tuple<KeyType, StorageValueType<ValueType>>>> result;
            if (m_iterator->Valid())
            {
                auto key = m_storage->m_keyResolver.decode(m_iterator->key().ToStringView());
                auto value = m_storage->m_valueResolver.decode(m_iterator->value().ToStringView());
                m_iterator->Next();
                result.value().emplace(std::move(key), StorageValueType<Value>{std::move(value)});
            }
            return result;
        }
    };

    static task::Immediate<Iterator> rangeImpl(
        RocksDBStorage2& storage, const ::rocksdb::Slice* startSlice = nullptr)
    {
        auto snapshot = storage.pinSnapshot();
        ::rocksdb::ReadOptions readOptions;
        readOptions.snapshot = snapshot.get();
        auto* iterator = storage.rocksDBRef().NewIterator(readOptions);
        if (startSlice != nullptr)
        {
            iterator->Seek(*startSlice);
        }
        else
        {
            iterator->SeekToFirst();
        }
        return Iterator{std::move(snapshot), iterator, std::addressof(storage)};
    }

    task::Immediate<Iterator> range() { return rangeImpl(*this); }

    task::Immediate<Iterator> range(storage2::RANGE_SEEK_TYPE /*unused*/, auto&& startKey)
        requires Encoder<KeyResolver, std::remove_cvref_t<decltype(startKey)>>
    {
        return withKeySlice(m_keyResolver, startKey, [&](const ::rocksdb::Slice& encodedKey) {
            return rangeImpl(*this, std::addressof(encodedKey));
        });
    }
};

}  // namespace bcos::storage2::rocksdb
