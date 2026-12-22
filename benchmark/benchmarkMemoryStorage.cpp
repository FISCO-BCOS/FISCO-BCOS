#include "bcos-framework/bcos-framework/storage/Entry.h"
#include "bcos-framework/bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "libtask/bcos-task/Wait.h"
#include <benchmark/benchmark.h>
#include <fmt/format.h>
#include <tbb/concurrent_hash_map.h>
#include <tbb/concurrent_map.h>
#include <tbb/concurrent_unordered_map.h>
#include <array>
#include <ranges>
#include <variant>

using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::storage2::memory_storage;
using namespace bcos::executor_v1;

using Key = StateKey;

struct Fixture
{
    Fixture() = default;

    void prepareData(int64_t count)
    {
        allKeys.clear();
        allValues.clear();
        for (auto i : std::ranges::views::iota(0, count))
        {
            auto tableName = fmt::format("Table-{}", i % 1000);  // All 1000 tables
            auto key = fmt::format("Key-{}", i);
            allKeys.emplace_back(std::string_view(tableName), std::string_view(key));

            storage::Entry entry;
            entry.set(fmt::format("value is {}", i));
            allValues.emplace_back(std::move(entry));
        }
    }

    std::vector<Key> allKeys;
    std::vector<storage::Entry> allValues;
};

void setCapacityForMRU(auto& storage)
{
    if constexpr (std::is_same_v<std::remove_cvref_t<decltype(storage)>,
                      MemoryStorage<Key, storage::Entry,
                          memory_storage::Attribute(ORDERED | CONCURRENT | LRU)>> ||
                  std::is_same_v<std::remove_cvref_t<decltype(storage)>,
                      MemoryStorage<Key, storage::Entry,
                          memory_storage::Attribute(CONCURRENT | LRU)>>)
    {
        storage.setMaxCapacity(1000 * 1000 * 1000);
    }
}

Fixture fixture;
std::variant<MemoryStorage<Key, storage::Entry, ORDERED>,
    MemoryStorage<Key, storage::Entry, ORDERED | CONCURRENT>,
    MemoryStorage<Key, storage::Entry, ORDERED | CONCURRENT | LRU>,
    MemoryStorage<Key, storage::Entry>, MemoryStorage<Key, storage::Entry, CONCURRENT>,
    MemoryStorage<Key, storage::Entry, CONCURRENT | LRU>>
    allStorage;

template <class Storage>
static void read(benchmark::State& state)
{
    if (state.thread_index() == 0)
    {
        fixture.prepareData(state.range(0));
        allStorage.emplace<Storage>();

        task::syncWait([&]() -> task::Task<void> {
            co_await std::visit(
                [&](auto& storage) -> task::Task<void> {
                    setCapacityForMRU(storage);
                    co_await storage2::writeSome(
                        storage, std::ranges::views::zip(fixture.allKeys, fixture.allValues));
                },
                allStorage);
        }());
    }

    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        co_await std::visit(
            [&](auto& storage) -> task::Task<void> {
                int i = (state.range(0) / state.threads()) * state.thread_index();
                for (auto const& it : state)
                {
                    auto value = co_await storage2::readOne(storage,
                        fixture.allKeys[(i + fixture.allKeys.size()) % fixture.allKeys.size()]);

                    ++i;
                }
                co_return;
            },
            allStorage);

        co_return;
    }(state));
}

template <class Storage>
static void prepareReadSomeStorage(int64_t count)
{
    fixture.prepareData(count);
    allStorage.emplace<Storage>();
    task::syncWait([&]() -> task::Task<void> {
        co_await std::visit(
            [&](auto& storage) -> task::Task<void> {
                setCapacityForMRU(storage);
                co_await storage2::writeSome(
                    storage, std::ranges::views::zip(fixture.allKeys, fixture.allValues));
            },
            allStorage);
    }());
}

template <class Storage, bool move>
static void readSomeVector(benchmark::State& state)
{
    prepareReadSomeStorage<Storage>(state.range(0));
    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        co_await std::visit(
            [&](auto& storage) -> task::Task<void> {
                for (auto const& it : state)
                {
                    state.PauseTiming();
                    auto keys = fixture.allKeys;
                    state.ResumeTiming();
                    if constexpr (move)
                    {
                        auto values = co_await storage2::readSome(storage, std::move(keys));
                        benchmark::DoNotOptimize(values);
                    }
                    else
                    {
                        auto values = co_await storage2::readSome(storage, keys);
                        benchmark::DoNotOptimize(values);
                    }
                }
            },
            allStorage);
    }(state));
}

template <class Storage, size_t N, bool move>
static void readSomeArray(benchmark::State& state)
{
    prepareReadSomeStorage<Storage>(N);
    std::array<Key, N> sourceKeys;
    std::ranges::copy(fixture.allKeys, sourceKeys.begin());
    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        co_await std::visit(
            [&](auto& storage) -> task::Task<void> {
                for (auto const& it : state)
                {
                    state.PauseTiming();
                    auto keys = sourceKeys;
                    state.ResumeTiming();
                    if constexpr (move)
                    {
                        auto values = co_await storage2::readSome(storage, std::move(keys));
                        benchmark::DoNotOptimize(values);
                    }
                    else
                    {
                        auto values = co_await storage2::readSome(storage, keys);
                        benchmark::DoNotOptimize(values);
                    }
                }
            },
            allStorage);
    }(state));
}

template <class Storage>
static void readSomeView(benchmark::State& state)
{
    prepareReadSomeStorage<Storage>(state.range(0));
    auto keys = fixture.allKeys |
                std::ranges::views::transform([](Key const& key) { return StateKeyView{key}; });
    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        co_await std::visit(
            [&](auto& storage) -> task::Task<void> {
                for (auto const& it : state)
                {
                    auto values = co_await storage2::readSome(storage, keys);
                    benchmark::DoNotOptimize(values);
                }
            },
            allStorage);
    }(state));
}

template <class Storage>
static void write(benchmark::State& state)
{
    if (state.thread_index() == 0)
    {
        fixture.prepareData(1000 * 10000);
        allStorage.emplace<Storage>();
    }

    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        co_await std::visit(
            [&](auto& storage) -> task::Task<void> {
                setCapacityForMRU(storage);

                auto i = 100 * 10000 * state.thread_index();
                for (auto const& it : state)
                {
                    auto index = (i + fixture.allKeys.size()) % fixture.allKeys.size();
                    co_await storage2::writeOne(
                        storage, fixture.allKeys[index], fixture.allValues[index]);
                    ++i;
                }
                co_return;
            },
            allStorage);

        co_return;
    }(state));
}

struct StateKeyHash
{
    static size_t hash(const StateKey& key) { return std::hash<StateKey>{}(key); }
    static bool equal(const StateKey& lhs, const StateKey& rhs) { return lhs == rhs; }
};
tbb::concurrent_hash_map<Key, storage::Entry, StateKeyHash> tbbHashMap;
static void readTBBHashMap(benchmark::State& state)
{
    if (state.thread_index() == 0)
    {
        fixture.prepareData(state.range(0));
        tbbHashMap.clear();

        for (auto&& [key, value] : std::ranges::views::zip(fixture.allKeys, fixture.allValues))
        {
            tbbHashMap.emplace(key, value);
        }
    }

    int i = (tbbHashMap.size() / state.threads()) * state.thread_index();
    for (auto const& _ : state)
    {
        decltype(tbbHashMap)::const_accessor it;
        tbbHashMap.find(it, fixture.allKeys[(i + fixture.allKeys.size()) % fixture.allKeys.size()]);
        ++i;
    }
}

tbb::concurrent_unordered_map<Key, storage::Entry, std::hash<StateKey>, std::equal_to<>>
    tbbUnorderedMap;
static void readTBBUnorderedMap(benchmark::State& state)
{
    if (state.thread_index() == 0)
    {
        fixture.prepareData(state.range(0));
        tbbUnorderedMap.clear();

        for (auto&& [key, value] : std::ranges::views::zip(fixture.allKeys, fixture.allValues))
        {
            tbbUnorderedMap.emplace(key, value);
        }
    }

    int i = (tbbUnorderedMap.size() / state.threads()) * state.thread_index();
    for (auto const& _ : state)
    {
        [[maybe_unused]] auto it = tbbUnorderedMap.find(
            fixture.allKeys[(i + fixture.allKeys.size()) % fixture.allKeys.size()]);
        ++i;
    }
}

tbb::concurrent_map<Key, storage::Entry> tbbMap;
static void readTBBMap(benchmark::State& state)
{
    if (state.thread_index() == 0)
    {
        fixture.prepareData(state.range(0));
        tbbMap.clear();

        for (auto&& [key, value] : std::ranges::views::zip(fixture.allKeys, fixture.allValues))
        {
            tbbMap.emplace(key, value);
        }
    }

    int i = (tbbMap.size() / state.threads()) * state.thread_index();
    for (auto const& _ : state)
    {
        [[maybe_unused]] auto it =
            tbbMap.find(fixture.allKeys[(i + fixture.allKeys.size()) % fixture.allKeys.size()]);
        ++i;
    }
}

BENCHMARK(readTBBHashMap)->Arg(100000)->Arg(1000000)->Threads(1)->Threads(8);
BENCHMARK(readTBBUnorderedMap)->Arg(100000)->Arg(1000000)->Threads(1)->Threads(8);
BENCHMARK(readTBBMap)->Arg(100000)->Arg(1000000)->Threads(1)->Threads(8);
BENCHMARK(read<MemoryStorage<Key, storage::Entry, memory_storage::Attribute(ORDERED)>>)
    ->Arg(100000)
    ->Arg(1000000);
BENCHMARK(read<MemoryStorage<Key, storage::Entry, ORDERED | CONCURRENT>>)
    ->Arg(100000)
    ->Arg(1000000)
    ->Threads(1)
    ->Threads(8);
BENCHMARK(
    read<MemoryStorage<Key, storage::Entry, memory_storage::Attribute(ORDERED | CONCURRENT | LRU)>>)
    ->Arg(100000)
    ->Arg(1000000)
    ->Threads(1)
    ->Threads(8);
BENCHMARK(read<MemoryStorage<Key, storage::Entry>>)->Arg(100000)->Arg(1000000);
BENCHMARK(read<MemoryStorage<Key, storage::Entry, memory_storage::Attribute(CONCURRENT)>>)
    ->Arg(100000)
    ->Arg(1000000)
    ->Threads(1)
    ->Threads(8);

BENCHMARK(write<MemoryStorage<Key, storage::Entry, memory_storage::Attribute(ORDERED)>>);
BENCHMARK(
    write<MemoryStorage<Key, storage::Entry, memory_storage::Attribute(ORDERED | CONCURRENT)>>)
    ->Threads(1)
    ->Threads(8);
BENCHMARK(write<MemoryStorage<Key, storage::Entry>>);
BENCHMARK(write<MemoryStorage<Key, storage::Entry, CONCURRENT>>)->Threads(1)->Threads(8);
BENCHMARK(read<MemoryStorage<Key, storage::Entry, CONCURRENT | LRU>>)
    ->Arg(100000)
    ->Arg(1000000)
    ->Threads(1)
    ->Threads(8);

using OrderedReadSomeStorage = MemoryStorage<Key, storage::Entry, ORDERED>;
using UnorderedReadSomeStorage = MemoryStorage<Key, storage::Entry>;
BENCHMARK(readSomeVector<OrderedReadSomeStorage, true>)->Arg(1000)->Arg(100000);
BENCHMARK(readSomeVector<OrderedReadSomeStorage, false>)->Arg(1000)->Arg(100000);
BENCHMARK(readSomeVector<UnorderedReadSomeStorage, true>)->Arg(1000)->Arg(100000);
BENCHMARK(readSomeVector<UnorderedReadSomeStorage, false>)->Arg(1000)->Arg(100000);
BENCHMARK(readSomeView<OrderedReadSomeStorage>)->Arg(1000)->Arg(100000);
BENCHMARK(readSomeView<UnorderedReadSomeStorage>)->Arg(1000)->Arg(100000);
BENCHMARK(readSomeArray<OrderedReadSomeStorage, 1024, true>);
BENCHMARK(readSomeArray<OrderedReadSomeStorage, 1024, false>);
BENCHMARK(readSomeArray<OrderedReadSomeStorage, 8192, true>);
BENCHMARK(readSomeArray<OrderedReadSomeStorage, 8192, false>);

BENCHMARK_MAIN();