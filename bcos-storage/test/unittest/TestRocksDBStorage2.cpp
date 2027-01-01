#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/storage2/VersionedMultiLayerStorage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-task/Wait.h"
#include <bcos-framework/storage/Entry.h>
#include <bcos-storage/CheckpointRocksDBStorage.h>
#include <bcos-storage/RocksDBStorage2.h>
#include <bcos-storage/StateKVResolver.h>
#include <fmt/format.h>
#include <boost/filesystem.hpp>
#include <boost/test/unit_test.hpp>
#include <filesystem>
#include <range/v3/view/enumerate.hpp>
#include <ranges>
#include <stdexcept>
#include <string_view>

using namespace bcos;
using namespace bcos::storage2::rocksdb;
using namespace bcos::executor_v1;
using namespace std::string_view_literals;

namespace
{
struct StringResolver
{
    static bytesConstRef bytes(std::string_view value)
    {
        return {reinterpret_cast<const bcos::byte*>(value.data()), value.size()};
    }

    static void encode(const std::string& value, auto&& sink) { sink(bytes(value)); }
    static std::string decode(std::string_view value) { return std::string(value); }
};

struct MultiPartResolver : StringResolver
{
    static void encodeParts(const std::string& value, auto&& sink)
    {
        auto midpoint = value.size() / 2;
        std::array parts = {::rocksdb::Slice(value.data(), midpoint),
            ::rocksdb::Slice(value.data() + midpoint, value.size() - midpoint)};
        sink(::rocksdb::SliceParts(parts.data(), static_cast<int>(parts.size())));
    }
};

struct FunctionPointerResolver
{
    static void encode(const std::string&, void (*)(bytesConstRef)) {}
    static std::string decode(std::string_view value) { return std::string(value); }
};

struct MultiEncodeResolver : StringResolver
{
    static void encode(const std::string& value, auto&& sink)
    {
        sink(bytes(value));
        sink(bytes(value));
    }
};

struct NoEncodeResolver : StringResolver
{
    static void encode(const std::string&, auto&&) {}
};

static_assert(ContiguousEncoder<StringResolver, std::string>);
static_assert(PartEncoder<MultiPartResolver, std::string>);
static_assert(Resolver<StringResolver, std::string>);
static_assert(Resolver<MultiPartResolver, std::string>);
static_assert(Resolver<MultiEncodeResolver, std::string>);
static_assert(Resolver<NoEncodeResolver, std::string>);
static_assert(!Resolver<FunctionPointerResolver, std::string>);
}  // namespace

using TestCheckpointStorage =
    CheckpointRocksDBStorage<StateKey, StateValue, StateKeyResolver, StateValueResolver>;

struct TestRocksDBStorage2Fixture
{
    std::string path = "./rocksdbtestdb" + std::to_string(std::random_device{}());

    TestRocksDBStorage2Fixture()
    {
        ::rocksdb::Options options;
        options.create_if_missing = true;

        rocksdb::DB* db;
        rocksdb::Status s = rocksdb::DB::Open(options, path, &db);
        BOOST_CHECK_EQUAL(s.ok(), true);

        originRocksDB.reset(db);
    }

    ~TestRocksDBStorage2Fixture() { boost::filesystem::remove_all(path); }
    std::unique_ptr<rocksdb::DB> originRocksDB;

    static void populate(const std::string& dbPath, std::string_view table, std::string_view key,
        std::string_view value)
    {
        boost::filesystem::create_directories(dbPath);

        ::rocksdb::Options options;
        options.create_if_missing = true;

        rocksdb::DB* db = nullptr;
        auto status = rocksdb::DB::Open(options, dbPath, &db);
        BOOST_REQUIRE(status.ok());
        std::unique_ptr<rocksdb::DB> guard(db);

        RocksDBStorage2<StateKey, StateValue, StateKeyResolver, StateValueResolver> storage(
            *guard, StateKeyResolver{}, StateValueResolver{});
        task::syncWait(
            storage2::writeOne(storage, StateKey{table, key}, storage::Entry(std::string(value))));
    }
};

BOOST_FIXTURE_TEST_SUITE(TestRocksDBStorage2, TestRocksDBStorage2Fixture)

BOOST_AUTO_TEST_CASE(kvResolver)
{
    std::string_view mergedKey = "test_table!!!:key100";
    auto decodedKey = bcos::storage2::rocksdb::StateKeyResolver::decode(mergedKey);

    StateKey key("test_table!!!"sv, "key100"sv);
    BOOST_CHECK(key == decodedKey);

    StateKeyView keyView(key);
    std::string encoded;
    StateKeyResolver::encodeParts(keyView, [&](::rocksdb::SliceParts parts) {
        BOOST_CHECK_EQUAL(parts.num_parts, 3);
        for (int index = 0; index < parts.num_parts; ++index)
        {
            const auto& part = parts.parts[index];
            encoded.append(part.data(), part.size());
        }
    });
    BOOST_CHECK_EQUAL(encoded, mergedKey);
}

BOOST_AUTO_TEST_CASE(customStringResolver)
{
    using Storage = RocksDBStorage2<std::string, std::string, StringResolver, StringResolver>;
    using PartStorage =
        RocksDBStorage2<std::string, std::string, MultiPartResolver, MultiPartResolver>;
    Storage storage(*originRocksDB, StringResolver{}, StringResolver{});
    PartStorage partStorage(*originRocksDB, MultiPartResolver{}, MultiPartResolver{});
    std::vector<std::pair<std::string, std::string>> rows = {
        {"a", "first"}, {"empty", ""}, {"long-key", "second"}};
    task::syncWait(storage2::writeSome(partStorage, rows));

    auto values = task::syncWait(storage2::readSome(
        partStorage, std::array<std::string, 4>{"a", "empty", "long-key", "missing"}));
    BOOST_REQUIRE(values[0] && values[1] && values[2]);
    BOOST_CHECK_EQUAL(*values[0], "first");
    BOOST_CHECK_EQUAL(*values[1], "");
    BOOST_CHECK_EQUAL(*values[2], "second");
    BOOST_CHECK(!values[3]);

    auto legacyValue = task::syncWait(storage2::readOne(storage, std::string("a")));
    BOOST_REQUIRE(legacyValue);
    BOOST_CHECK_EQUAL(*legacyValue, "first");

    task::syncWait(storage2::writeOne(storage, std::string("legacy"), std::string("single")));
    task::syncWait(storage2::writeOne(partStorage, std::string("part"), std::string("parts")));
    auto legacyWrite = task::syncWait(storage2::readOne(partStorage, std::string("legacy")));
    auto partWrite = task::syncWait(storage2::readOne(storage, std::string("part")));
    BOOST_REQUIRE(legacyWrite && partWrite);
    BOOST_CHECK_EQUAL(*legacyWrite, "single");
    BOOST_CHECK_EQUAL(*partWrite, "parts");

    auto iterator =
        task::syncWait(storage2::range(partStorage, storage2::RANGE_SEEK, std::string("empty")));
    auto first = task::syncWait(iterator.next());
    BOOST_REQUIRE(first);
    BOOST_CHECK_EQUAL(std::get<0>(*first), "empty");
    BOOST_CHECK_EQUAL(std::get<std::string>(std::get<1>(*first)), "");

    auto singlePartIterator =
        task::syncWait(storage2::range(storage, storage2::RANGE_SEEK, std::string("legacy")));
    auto singlePartRow = task::syncWait(singlePartIterator.next());
    BOOST_REQUIRE(singlePartRow);
    BOOST_CHECK_EQUAL(std::get<0>(*singlePartRow), "legacy");
    BOOST_CHECK_EQUAL(std::get<std::string>(std::get<1>(*singlePartRow)), "single");

    task::syncWait(storage2::removeOne(partStorage, std::string("a")));
    BOOST_CHECK(!task::syncWait(storage2::readOne(storage, std::string("a"))));
}

BOOST_AUTO_TEST_CASE(resolverEncodingContract)
{
    RocksDBStorage2<StateKey, StateValue, StateKeyResolver, StateValueResolver> stateStorage(
        *originRocksDB, StateKeyResolver{}, StateValueResolver{});
    StateKey key{"state"sv, "empty"sv};
    BOOST_CHECK_NO_THROW(task::syncWait(storage2::writeOne(stateStorage, key, StateValue{})));
    BOOST_CHECK(!task::syncWait(storage2::readOne(stateStorage, key)));

    RocksDBStorage2<std::string, std::string, NoEncodeResolver, StringResolver> noKeyStorage(
        *originRocksDB, NoEncodeResolver{}, StringResolver{});
    BOOST_CHECK_THROW(
        task::syncWait(storage2::readOne(noKeyStorage, std::string("key"))), ResolverException);

    RocksDBStorage2<std::string, std::string, MultiEncodeResolver, StringResolver> multiKeyStorage(
        *originRocksDB, MultiEncodeResolver{}, StringResolver{});
    BOOST_CHECK_THROW(
        task::syncWait(storage2::readOne(multiKeyStorage, std::string("key"))), ResolverException);

    RocksDBStorage2<std::string, std::string, StringResolver, MultiEncodeResolver>
        multiValueStorage(*originRocksDB, StringResolver{}, MultiEncodeResolver{});
    std::array rows{std::pair{std::string("key"), std::string("value")}};
    BOOST_CHECK_THROW(
        task::syncWait(storage2::writeSome(multiValueStorage, rows)), ResolverException);
    BOOST_CHECK(!task::syncWait(storage2::readOne(multiValueStorage, std::string("key"))));
}

BOOST_AUTO_TEST_CASE(readWriteRemoveSeek)
{
    task::syncWait([this]() -> task::Task<void> {
        RocksDBStorage2<StateKey, StateValue, StateKeyResolver,
            bcos::storage2::rocksdb::StateValueResolver>
            rocksDB(*originRocksDB, StateKeyResolver{}, StateValueResolver{});

        auto notExistsValue =
            co_await storage2::readOne(rocksDB, StateKey{"Non exists table"sv, "Non exists key"sv});
        BOOST_REQUIRE(!notExistsValue);

        auto keys = std::ranges::views::iota(0, 100) | std::ranges::views::transform([](int num) {
            auto tableName = fmt::format("Table~{}", num % 10);
            auto key = fmt::format("Key~{}", num);
            auto stateKey = StateKey{std::string_view(tableName), std::string_view(key)};
            return stateKey;
        });
        auto values = std::ranges::views::iota(0, 100) | std::ranges::views::transform([](int num) {
            storage::Entry entry;
            entry.set(fmt::format("Entry value is: i am a value!!!!!!! {}", num));
            return entry;
        });

        BOOST_CHECK_NO_THROW(
            co_await storage2::writeSome(rocksDB, std::ranges::views::zip(keys, values)));

        auto queryKeys =
            std::ranges::views::iota(0, 150) | std::ranges::views::transform([](int num) {
                auto tableName = fmt::format("Table~{}", num % 10);
                auto key = fmt::format("Key~{}", num);
                auto stateKey = StateKey{std::string_view(tableName), std::string_view(key)};
                return stateKey;
            });
        auto gotValues = co_await rocksDB.readSomeRaw(queryKeys);
        for (auto&& [i, value] : ::ranges::views::enumerate(gotValues))
        {
            if (i < 100)
            {
                BOOST_CHECK(std::holds_alternative<storage::Entry>(value));
                BOOST_CHECK_EQUAL(std::get<storage::Entry>(value).get(),
                    fmt::format("Entry value is: i am a value!!!!!!! {}", i));
            }
            else
            {
                BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value));
            }
        }

        // Remove some
        auto removeKeys =
            std::ranges::views::iota(50, 70) | std::ranges::views::transform([](int num) {
                auto tableName = fmt::format("Table~{}", num % 10);
                auto key = fmt::format("Key~{}", num);
                StateKey stateKey{std::string_view(tableName), std::string_view(key)};
                return stateKey;
            });
        co_await storage2::removeSome(rocksDB, removeKeys);

        auto gotValues2 = co_await rocksDB.readSomeRaw(queryKeys);
        for (auto&& [i, value] : ::ranges::views::enumerate(gotValues2))
        {
            if (i >= 50 && i < 70)
            {
                BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value));
            }
            else if (i < 100)
            {
                BOOST_CHECK(std::holds_alternative<storage::Entry>(value));
                BOOST_CHECK_EQUAL(std::get<storage::Entry>(value).get(),
                    fmt::format("Entry value is: i am a value!!!!!!! {}", i));
            }
            else
            {
                BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(value));
            }
        }

        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(readSomeVariableLengthKeys)
{
    task::syncWait([this]() -> task::Task<void> {
        RocksDBStorage2<StateKey, StateValue, StateKeyResolver,
            bcos::storage2::rocksdb::StateValueResolver>
            storage(*originRocksDB, StateKeyResolver{}, StateValueResolver{});
        std::vector<StateKey> keys;
        std::vector<std::pair<StateKey, StateValue>> rows;
        for (auto i : std::ranges::views::iota(0, 512))
        {
            auto table = fmt::format("{}-{}", std::string((i % 5) + 1, 't'), i % 13);
            auto key =
                fmt::format("{}-{}", std::string((i % 61) + 1, static_cast<char>('a' + i % 26)), i);
            keys.emplace_back(table, key);
            rows.emplace_back(keys.back(), StateValue{fmt::format("value-{}", i)});
        }
        co_await storage2::writeSome(storage, rows);

        auto values = co_await storage2::readSome(storage, keys);
        BOOST_REQUIRE_EQUAL(values.size(), keys.size());
        for (auto i : std::ranges::views::iota(0, 512))
        {
            BOOST_REQUIRE(values[i].has_value());
            BOOST_CHECK_EQUAL(values[i]->get(), fmt::format("value-{}", i));
        }
    }());
}

BOOST_AUTO_TEST_CASE(merge)
{
    task::syncWait([this]() -> task::Task<void> {
        storage2::memory_storage::MemoryStorage<StateKey, StateValue,
            storage2::memory_storage::ORDERED>
            memoryStorage;

        auto keys = std::ranges::views::iota(0, 100) | std::ranges::views::transform([](int num) {
            auto tableName = fmt::format("Table~{}", num % 10);
            auto key = fmt::format("Key~{}", num);
            auto stateKey = StateKey{std::string_view(tableName), std::string_view(key)};
            return stateKey;
        });
        auto values = std::ranges::views::iota(0, 100) | std::ranges::views::transform([](int num) {
            storage::Entry entry;
            entry.set(fmt::format("Entry value is: i am a value!!!!!!! {}", num));
            return entry;
        });
        co_await storage2::writeSome(memoryStorage, std::ranges::views::zip(keys, values));

        RocksDBStorage2<StateKey, StateValue, StateKeyResolver,
            bcos::storage2::rocksdb::StateValueResolver>
            rocksDB(*originRocksDB, StateKeyResolver{}, StateValueResolver{});
        co_await storage2::merge(rocksDB, memoryStorage);

        auto seekIt = co_await storage2::range(rocksDB);

        int i = 0;
        while (auto keyValue = co_await seekIt.next())
        {
            ++i;
        }
        BOOST_CHECK_EQUAL(i, 100);

        StateKeyView seekKeyView{"Table~5"sv, "Key~5"sv};
        auto seekIt2 = co_await storage2::range(rocksDB, storage2::RANGE_SEEK, seekKeyView);

        int j = 54;
        while (auto keyValue = co_await seekIt2.next())
        {
            ++j;
        }
        BOOST_CHECK_EQUAL(j, 100);

        storage2::memory_storage::MemoryStorage<StateKey, StateValue,
            storage2::memory_storage::ORDERED>
            storage3;
        storage2::memory_storage::MemoryStorage<StateKey, StateValue,
            storage2::memory_storage::ORDERED>
            storage4;
        RocksDBStorage2<StateKey, StateValue, StateKeyResolver,
            bcos::storage2::rocksdb::StateValueResolver>
            rocksDB2(*originRocksDB, StateKeyResolver{}, StateValueResolver{});

        co_await storage2::writeSome(storage3,
            std::ranges::views::zip(
                std::ranges::views::iota(0, 10) | std::ranges::views::transform([](int i) {
                    return StateKey{"Hello"sv, fmt::format("key{}", i)};
                }),
                std::ranges::views::repeat(storage::Entry{"Hello"})));
        co_await storage2::writeSome(storage4,
            std::ranges::views::zip(
                std::ranges::views::iota(10, 20) | std::ranges::views::transform([](int i) {
                    return StateKey{"Hello"sv, fmt::format("key{}", i)};
                }),
                std::ranges::views::repeat(storage::Entry{"Hello"})));
        co_await storage2::merge(rocksDB2, storage3, storage4);

        auto values2 = co_await rocksDB2.readSomeRaw(
            std::ranges::views::iota(0, 20) | std::ranges::views::transform([](int i) {
                return StateKey{"Hello"sv, fmt::format("key{}", i)};
            }));
        BOOST_CHECK_EQUAL(values2.size(), 20);
        for (auto& value : values2)
        {
            BOOST_CHECK(std::holds_alternative<storage::Entry>(value));
            BOOST_CHECK_EQUAL(std::get<storage::Entry>(value).get(), "Hello");
        }

        co_return;
    }());
}

// merge() folds its sources into ONE WriteBatch in ARGUMENT ORDER, so when two sources carry
// the same key the LAST one wins on disk. MultiLayerStorage::mergeBackStorage leans on exactly
// this: it passes the committing block's own layer first and commit's prewrite storage second,
// so a row both of them hold — SYS_NUMBER_2_BLOCK_HEADER, written unsigned at execute time and
// signed at commit time — persists in the prewrite (signed) version. The MultiLayerStorage-level
// test lives in TestMPTSchedulerWiring; this one pins the property at the physical RocksDB layer.
BOOST_AUTO_TEST_CASE(mergeAppliesSourcesInArgumentOrder)
{
    task::syncWait([this]() -> task::Task<void> {
        RocksDBStorage2<StateKey, StateValue, StateKeyResolver, StateValueResolver> rocksDB(
            *originRocksDB, StateKeyResolver{}, StateValueResolver{});

        storage2::memory_storage::MemoryStorage<StateKey, StateValue,
            storage2::memory_storage::ORDERED>
            firstSource;
        storage2::memory_storage::MemoryStorage<StateKey, StateValue,
            storage2::memory_storage::ORDERED>
            secondSource;

        StateKey const sharedKey{"s_number_2_header"sv, "7"sv};
        co_await storage2::writeOne(firstSource, sharedKey, storage::Entry{"executed-unsigned"});
        co_await storage2::writeOne(secondSource, sharedKey, storage::Entry{"committed-signed"});
        // A key only the first source holds must survive the merge untouched.
        StateKey const firstOnlyKey{"s_number_2_hash"sv, "7"sv};
        co_await storage2::writeOne(firstSource, firstOnlyKey, storage::Entry{"hash-row"});

        co_await storage2::merge(rocksDB, firstSource, secondSource);

        auto shared = co_await storage2::readOne(rocksDB, sharedKey);
        BOOST_REQUIRE(shared);
        BOOST_CHECK_EQUAL(shared->get(), "committed-signed");

        auto firstOnly = co_await storage2::readOne(rocksDB, firstOnlyKey);
        BOOST_REQUIRE(firstOnly);
        BOOST_CHECK_EQUAL(firstOnly->get(), "hash-row");

        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(readSnapshotIsPointInTime)
{
    task::syncWait([this]() -> task::Task<void> {
        RocksDBStorage2<StateKey, StateValue, StateKeyResolver, StateValueResolver> storage(
            *originRocksDB, StateKeyResolver{}, StateValueResolver{});
        StateKey const key{"state"sv, "account"sv};
        StateKey const added{"state"sv, "added-after-snapshot"sv};
        co_await storage2::writeOne(storage, key, storage::Entry{"old"});
        auto before = storage.readSnapshot();

        co_await storage2::writeOne(storage, key, storage::Entry{"new"});
        co_await storage2::writeOne(storage, added, storage::Entry{"added"});
        auto pinned = before.readSnapshot();
        auto after = storage.readSnapshot();

        auto const beforeRows = co_await storage2::readSome(before, std::array{key, added});
        auto const pinnedRows = co_await storage2::readSome(pinned, std::array{key, added});
        auto const afterRows = co_await storage2::readSome(after, std::array{key, added});
        BOOST_REQUIRE(beforeRows[0] && pinnedRows[0] && afterRows[0] && afterRows[1]);
        BOOST_CHECK_EQUAL(beforeRows[0]->get(), "old");
        BOOST_CHECK(!beforeRows[1]);
        BOOST_CHECK_EQUAL(pinnedRows[0]->get(), "old");
        BOOST_CHECK(!pinnedRows[1]);
        BOOST_CHECK_EQUAL(afterRows[0]->get(), "new");
        BOOST_CHECK_EQUAL(afterRows[1]->get(), "added");

        auto iterator = co_await storage2::range(before);
        auto row = co_await iterator.next();
        BOOST_REQUIRE(row);
        auto const& value = std::get<1>(*row);
        BOOST_REQUIRE(std::holds_alternative<storage::Entry>(value));
        BOOST_CHECK_EQUAL(std::get<storage::Entry>(value).get(), "old");
        BOOST_CHECK(!(co_await iterator.next()));
    }());
}

BOOST_AUTO_TEST_CASE(finalizedSnapshotsKeepTheOldBackendAndBypassTheCache)
{
    using namespace storage2::memory_storage;
    using Layer = MemoryStorage<StateKey, StateValue, ORDERED | LOGICAL_DELETION>;
    using Cache = MemoryStorage<StateKey, StateValue, CONCURRENT | LRU>;
    TestCheckpointStorage checkpoint(path + "/checkpoints");
    Cache cache(1);
    cache.setMaxCapacity(1024 * 1024);
    storage2::MultiLayerStorage<Layer, Cache, TestCheckpointStorage> storage(checkpoint, cache);

    StateKey const key{"state"sv, "account"sv};
    StateKey const added{"state"sv, "winner-only"sv};
    Layer block;
    task::syncWait(storage2::writeOne(block, key, bcos::storage::Entry{"old"}));
    task::syncWait(storage.mergeFinalized(block));
    auto before = storage.forkCommittedSnapshot();

    task::syncWait(storage2::writeOne(block, key, bcos::storage::Entry{"new"}));
    task::syncWait(storage2::writeOne(block, added, bcos::storage::Entry{"visible after publish"}));
    task::syncWait(storage.mergeFinalized(block));
    auto during = storage.forkCommittedSnapshot(&before);
    auto after = storage.forkCommittedSnapshot();

    auto const old = task::syncWait(storage2::readOne(before, key));
    auto const duringRows = task::syncWait(storage2::readSome(during, std::array{key, added}));
    auto const current = task::syncWait(storage2::readOne(after, key));
    BOOST_REQUIRE(old && duringRows[0] && current);
    BOOST_CHECK_EQUAL(old->get(), "old");
    BOOST_CHECK_EQUAL(duringRows[0]->get(), "old");
    BOOST_CHECK(!duringRows[1]);
    BOOST_CHECK_EQUAL(current->get(), "new");
    auto const cached = task::syncWait(storage2::readOne(cache, key));
    BOOST_REQUIRE(cached);
    BOOST_CHECK_EQUAL(cached->get(), "new");
}

BOOST_AUTO_TEST_CASE(versionedFinalizedViewsUseRocksSnapshots)
{
    using namespace storage2::memory_storage;
    using Layer = MemoryStorage<StateKey, StateValue, ORDERED | LOGICAL_DELETION>;
    using Cache = MemoryStorage<StateKey, StateValue, CONCURRENT | LRU>;
    TestCheckpointStorage checkpoint(path + "/versioned-checkpoints");
    Cache cache(1);
    cache.setMaxCapacity(1024 * 1024);
    storage2::VersionedMultiLayerStorage<Layer, Cache, TestCheckpointStorage> storage(
        checkpoint, cache);

    StateKey const key{"state"sv, "account"sv};
    StateKey const added{"state"sv, "added-after-snapshot"sv};
    auto first = std::make_shared<Layer>();
    task::syncWait(storage2::writeOne(*first, key, storage::Entry{"old"}));
    storage.attach(h256(1), storage.finalizedTip(), {first});
    task::syncWait(storage.finalizeUpTo(h256(1)));
    auto before = storage.finalizedView();

    auto second = std::make_shared<Layer>();
    task::syncWait(storage2::writeOne(*second, key, storage::Entry{"new"}));
    task::syncWait(storage2::writeOne(*second, added, storage::Entry{"added"}));
    storage.attach(h256(2), h256(1), {second});
    task::syncWait(storage.finalizeUpTo(h256(2)));
    auto after = storage.finalizedView();

    auto const beforeRows = task::syncWait(storage2::readSome(before, std::array{key, added}));
    auto const afterRows = task::syncWait(storage2::readSome(after, std::array{key, added}));
    BOOST_REQUIRE(beforeRows[0] && afterRows[0] && afterRows[1]);
    BOOST_CHECK_EQUAL(beforeRows[0]->get(), "old");
    BOOST_CHECK(!beforeRows[1]);
    BOOST_CHECK_EQUAL(afterRows[0]->get(), "new");
    BOOST_CHECK_EQUAL(afterRows[1]->get(), "added");
    auto const cached = task::syncWait(storage2::readOne(cache, key));
    BOOST_REQUIRE(cached);
    BOOST_CHECK_EQUAL(cached->get(), "new");
}

BOOST_AUTO_TEST_CASE(failedFinalizedWriteLeavesTheCacheUnchanged)
{
    struct ReadOnlyCheckpoint : TestCheckpointStorage
    {
        using TestCheckpointStorage::open;
        using TestCheckpointStorage::TestCheckpointStorage;

        Storage open()
        {
            ::rocksdb::DB* db = nullptr;
            auto status = ::rocksdb::DB::OpenForReadOnly({}, latestPath(), &db);
            BOOST_REQUIRE_MESSAGE(status.ok(), status.ToString());
            return Storage(std::unique_ptr<::rocksdb::DB>(db));
        }
    };

    using namespace storage2::memory_storage;
    using Layer = MemoryStorage<StateKey, StateValue, ORDERED | LOGICAL_DELETION>;
    using Cache = MemoryStorage<StateKey, StateValue, CONCURRENT | LRU>;
    ReadOnlyCheckpoint checkpoint(path + "/checkpoints");
    auto const key = StateKey{"state"sv, "account"sv};
    {
        auto writable = checkpoint.TestCheckpointStorage::open();
        task::syncWait(storage2::writeOne(writable, key, storage::Entry{"old"}));
    }
    Cache cache(1);
    cache.setMaxCapacity(1024 * 1024);
    task::syncWait(storage2::writeOne(cache, key, storage::Entry{"old"}));
    storage2::MultiLayerStorage<Layer, Cache, ReadOnlyCheckpoint> mls(checkpoint, cache);

    Layer block;
    task::syncWait(storage2::writeOne(block, key, storage::Entry{"new"}));
    BOOST_CHECK_THROW(task::syncWait(mls.mergeFinalized(block)), RocksDBException);
    auto const cached = task::syncWait(storage2::readOne(cache, key));
    auto const disk = task::syncWait(storage2::readOne(mls.latestBackend(), key));
    BOOST_REQUIRE(cached && disk);
    BOOST_CHECK_EQUAL(cached->get(), "old");
    BOOST_CHECK_EQUAL(disk->get(), "old");
}

BOOST_AUTO_TEST_CASE(failedFinalizedCacheRefreshClearsTheCache)
{
    using namespace storage2::memory_storage;
    using Layer = MemoryStorage<StateKey, StateValue, ORDERED | LOGICAL_DELETION>;
    using Cache = MemoryStorage<StateKey, StateValue, CONCURRENT | LRU>;
    struct FailingCache : Cache
    {
        using Cache::Cache;
        bool wrotePartialEntry = false;

        task::Task<void> merge(Layer& block)
        {
            StateKey const key{"state"sv, "account"sv};
            auto entry = co_await storage2::readOne(block, key);
            co_await storage2::writeOne(*this, key, std::move(entry.value()));
            wrotePartialEntry = true;
            throw std::runtime_error("Injected cache refresh failure");
        }
    };

    TestCheckpointStorage checkpoint(path + "/checkpoints");
    FailingCache cache(1);
    cache.setMaxCapacity(1024 * 1024);
    storage2::MultiLayerStorage<Layer, FailingCache, TestCheckpointStorage> mls(checkpoint, cache);

    StateKey const priorKey{"state"sv, "cached-account"sv};
    StateKey const updatedKey{"state"sv, "account"sv};
    task::syncWait(storage2::writeOne(cache, priorKey, storage::Entry{"cached"}));
    Layer block;
    task::syncWait(storage2::writeOne(block, updatedKey, storage::Entry{"finalized"}));

    BOOST_CHECK_NO_THROW(task::syncWait(mls.mergeFinalized(block)));
    BOOST_REQUIRE(cache.wrotePartialEntry);
    BOOST_CHECK(!task::syncWait(storage2::readOne(cache, priorKey)));
    BOOST_CHECK(!task::syncWait(storage2::readOne(cache, updatedKey)));

    auto view = mls.forkCommitted();
    auto const finalized = task::syncWait(storage2::readOne(view, updatedKey));
    BOOST_REQUIRE(finalized);
    BOOST_CHECK_EQUAL(finalized->get(), "finalized");
}

BOOST_AUTO_TEST_CASE(openLatestOrCheckpointByDirectory)
{
    auto root = path + "_checkpoint_root";
    TestCheckpointStorage checkpointRocksDBStorage(root, StateKeyResolver{}, StateValueResolver{});
    auto latestPath = checkpointRocksDBStorage.latestPath();
    auto firstCheckpointName =
        h256("1111111111111111111111111111111111111111111111111111111111111111");
    auto secondCheckpointName =
        h256("2222222222222222222222222222222222222222222222222222222222222222");
    auto firstCheckpointPath = checkpointRocksDBStorage.checkpointPath(firstCheckpointName);
    auto secondCheckpointPath = checkpointRocksDBStorage.checkpointPath(secondCheckpointName);

    task::syncWait([&]() -> task::Task<void> {
        auto latestStorage = checkpointRocksDBStorage.open();
        co_await storage2::writeOne(
            latestStorage, StateKey{"sys"sv, "key"sv}, storage::Entry("latest-value-1"));
        auto latestValue = co_await storage2::readOne(latestStorage, StateKey{"sys"sv, "key"sv});
        BOOST_REQUIRE(latestValue);
        BOOST_CHECK_EQUAL(latestValue->get(), "latest-value-1");
        BOOST_CHECK_EQUAL(checkpointRocksDBStorage.latestPath(), latestPath);
        BOOST_CHECK(!checkpointRocksDBStorage.latestCheckpointName());
        BOOST_CHECK(!checkpointRocksDBStorage.oldestCheckpointName());

        checkpointRocksDBStorage.createCheckpoint(latestStorage, firstCheckpointName);
        auto firstCheckpointTime = std::filesystem::file_time_type::clock::now();
        std::filesystem::last_write_time(firstCheckpointPath, firstCheckpointTime);
        BOOST_REQUIRE(checkpointRocksDBStorage.latestCheckpointName());
        BOOST_REQUIRE(checkpointRocksDBStorage.oldestCheckpointName());
        BOOST_CHECK_EQUAL(*checkpointRocksDBStorage.latestCheckpointName(), firstCheckpointName);
        BOOST_CHECK_EQUAL(*checkpointRocksDBStorage.oldestCheckpointName(), firstCheckpointName);

        auto firstCheckpointStorage = checkpointRocksDBStorage.open(firstCheckpointName);
        auto firstCheckpointValue =
            co_await storage2::readOne(firstCheckpointStorage, StateKey{"sys"sv, "key"sv});
        BOOST_REQUIRE(firstCheckpointValue);
        BOOST_CHECK_EQUAL(firstCheckpointValue->get(), "latest-value-1");
        BOOST_CHECK_EQUAL(
            checkpointRocksDBStorage.checkpointPath(firstCheckpointName), firstCheckpointPath);

        co_await storage2::writeOne(
            latestStorage, StateKey{"sys"sv, "key"sv}, storage::Entry("latest-value-2"));
        checkpointRocksDBStorage.createCheckpoint(latestStorage, secondCheckpointName);
        auto secondCheckpointTime = firstCheckpointTime + std::chrono::seconds(1);
        std::filesystem::last_write_time(secondCheckpointPath, secondCheckpointTime);
        BOOST_REQUIRE(checkpointRocksDBStorage.latestCheckpointName());
        BOOST_REQUIRE(checkpointRocksDBStorage.oldestCheckpointName());
        BOOST_CHECK_EQUAL(*checkpointRocksDBStorage.latestCheckpointName(), secondCheckpointName);
        BOOST_CHECK_EQUAL(*checkpointRocksDBStorage.oldestCheckpointName(), firstCheckpointName);

        auto secondCheckpointStorage = checkpointRocksDBStorage.open(secondCheckpointName);
        auto secondCheckpointValue =
            co_await storage2::readOne(secondCheckpointStorage, StateKey{"sys"sv, "key"sv});
        BOOST_REQUIRE(secondCheckpointValue);
        BOOST_CHECK_EQUAL(secondCheckpointValue->get(), "latest-value-2");
        BOOST_CHECK_EQUAL(
            checkpointRocksDBStorage.checkpointPath(secondCheckpointName), secondCheckpointPath);

        auto latestValueAfterSecondCheckpoint =
            co_await storage2::readOne(latestStorage, StateKey{"sys"sv, "key"sv});
        BOOST_REQUIRE(latestValueAfterSecondCheckpoint);
        BOOST_CHECK_EQUAL(latestValueAfterSecondCheckpoint->get(), "latest-value-2");

        checkpointRocksDBStorage.deleteCheckpoint(firstCheckpointName);
        BOOST_REQUIRE(checkpointRocksDBStorage.latestCheckpointName());
        BOOST_REQUIRE(checkpointRocksDBStorage.oldestCheckpointName());
        BOOST_CHECK_EQUAL(*checkpointRocksDBStorage.latestCheckpointName(), secondCheckpointName);
        BOOST_CHECK_EQUAL(*checkpointRocksDBStorage.oldestCheckpointName(), secondCheckpointName);

        checkpointRocksDBStorage.deleteCheckpoint(secondCheckpointName);
        BOOST_CHECK(!checkpointRocksDBStorage.latestCheckpointName());
        BOOST_CHECK(!checkpointRocksDBStorage.oldestCheckpointName());

        co_return;
    }());

    boost::filesystem::remove_all(root);
}

BOOST_AUTO_TEST_SUITE_END()
