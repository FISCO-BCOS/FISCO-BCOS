#include "../tests/StorageTreeTestUtils.h"
#include "../tests/TrivialCheckpointStorage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include <bcos-framework/storage2/MemoryStorage.h>
#include <bcos-framework/storage2/MultiLayerStorage.h>
#include <bcos-task/Wait.h>
#include <benchmark/benchmark.h>
#include <fmt/format.h>
#include <ranges>

using namespace bcos;
using namespace bcos::storage2::memory_storage;
using namespace bcos::storage2;

using namespace std::string_view_literals;

struct Fixture
{
    Fixture() : checkpointBackend(m_backendStorage), multiLayerStorage(checkpointBackend) {};

    void prepareData(int64_t count, int layer = 0)
    {
        // Write count data
        task::syncWait([this](int64_t count) -> task::Task<void> {
            auto view = multiLayerStorage.finalizedView();
            view.newMutable();
            allKeys = std::ranges::views::iota(0, count) |
                      std::ranges::views::transform([](int num) {
                          auto key = fmt::format("key: {}", num);
                          return executor_v1::StateKey{"test_table"sv, std::string_view(key)};
                      }) |
                      std::ranges::to<decltype(allKeys)>();

            auto allValues =
                std::ranges::views::iota(0, count) | std::ranges::views::transform([](int num) {
                    storage::Entry entry;
                    entry.set(fmt::format("value: {}", num));

                    return entry;
                });

            co_await storage2::writeSome(view, std::ranges::views::zip(allKeys, allValues));
            m_tip = bcos::test::finalizeTreeLayer(multiLayerStorage, view);
        }(count));

        for (auto i = 0; i < layer; ++i)
        {
            auto view = multiLayerStorage.viewAt(m_tip).value();
            view.newMutable();
            m_tip = bcos::test::attachTreeLayer(multiLayerStorage, view, {}, m_tip);
        }
    }

    using MutableStorage = MemoryStorage<executor_v1::StateKey, executor_v1::StateValue,
        Attribute(ORDERED | LOGICAL_DELETION)>;
    using BackendStorage = MemoryStorage<executor_v1::StateKey, executor_v1::StateValue,
        Attribute(ORDERED | CONCURRENT), std::hash<executor_v1::StateKey>>;
    using CheckpointBackend =
        TrivialCheckpointStorage<executor_v1::StateKey, executor_v1::StateValue, BackendStorage>;

    BackendStorage m_backendStorage;
    CheckpointBackend checkpointBackend;
    storage2::MultiLayerStorage<MutableStorage, void, CheckpointBackend> multiLayerStorage;
    std::vector<bcos::executor_v1::StateKey> allKeys;
    bcos::crypto::HashType m_tip;
};

static void read1(benchmark::State& state)
{
    auto dataCount = state.range(0);
    Fixture fixture;
    fixture.prepareData(dataCount);

    int i = 0;
    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        auto view = fixture.multiLayerStorage.viewAt(fixture.m_tip).value();
        for (auto const& it : state)
        {
            [[maybe_unused]] auto data =
                co_await storage2::readOne(view, fixture.allKeys[(i + dataCount) % dataCount]);
            ++i;
        }

        co_return;
    }(state));
}

static void read10(benchmark::State& state)
{
    auto dataCount = state.range(0);
    Fixture fixture;
    fixture.prepareData(dataCount, 10);

    int i = 0;
    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        auto view = fixture.multiLayerStorage.viewAt(fixture.m_tip).value();
        for (auto const& it : state)
        {
            [[maybe_unused]] auto data =
                co_await storage2::readOne(view, fixture.allKeys[(i + dataCount) % dataCount]);
            ++i;
        }

        co_return;
    }(state));
}

static void write1(benchmark::State& state)
{
    Fixture fixture;

    int i = 0;
    task::syncWait([&](benchmark::State& state) -> task::Task<void> {
        auto view = fixture.multiLayerStorage.finalizedView();
        view.newMutable();
        for (auto const& it : state)
        {
            storage::Entry entry;
            entry.set(fmt::format("value: {}", i));
            auto key = fmt::format("key: {}", i);
            co_await storage2::writeOne(view,
                executor_v1::StateKey{"test_table"sv, std::string_view(key)}, std::move(entry));
            ++i;
        }

        co_return;
    }(state));
}


BENCHMARK(read1)->Arg(10000)->Arg(100000)->Arg(1000000);
BENCHMARK(read10)->Arg(10000)->Arg(100000)->Arg(1000000);
BENCHMARK(write1);

BENCHMARK_MAIN();