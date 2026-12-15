#include "TrivialCheckpointStorage.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-task/Wait.h"
#include "bcos-transaction-scheduler/ReadWriteSetStorage.h"
#include <fmt/format.h>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <optional>
#include <range/v3/view/enumerate.hpp>
#include <ranges>
#include <semaphore>
#include <variant>

using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace bcos::scheduler_v1;
using namespace std::string_view_literals;

class TestMultiLayerStorageFixture
{
public:
    using MutableStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    using BackendStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::CONCURRENT),
        std::hash<StateKey>>;
    using CheckpointBackend = TrivialCheckpointStorage<StateKey, StateValue, BackendStorage>;

    TestMultiLayerStorageFixture()
      : checkpointBackend(backendStorage), multiLayerStorage(checkpointBackend)
    {}

    BackendStorage backendStorage;
    CheckpointBackend checkpointBackend;
    MultiLayerStorage<MutableStorage, void, CheckpointBackend> multiLayerStorage;
};

BOOST_FIXTURE_TEST_SUITE(TestMultiLayerStorage, TestMultiLayerStorageFixture)

BOOST_AUTO_TEST_CASE(noMutable)
{
    task::syncWait([this]() -> task::Task<void> {
        auto view = multiLayerStorage.fork();
        storage::Entry entry;
        BOOST_CHECK_THROW(co_await storage2::writeOne(
                              view, StateKey{"test_table"sv, "test_key"sv}, std::move(entry)),
            NotExistsMutableStorageError);

        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(readWriteMutable)
{
    task::syncWait([this]() -> task::Task<void> {
        auto view = std::make_optional(multiLayerStorage.fork());
        view->newMutable();
        StateKey key{"test_table"sv, "test_key"sv};

        storage::Entry entry;
        entry.set("Hello world!");
        co_await storage2::writeOne(*view, key, entry);

        std::ranges::single_view keyViews(key);
        auto values = co_await storage2::readSome(*view, keyViews);

        BOOST_REQUIRE(values[0].has_value());
        BOOST_CHECK_EQUAL(values[0]->get(), entry.get());
        BOOST_CHECK_NO_THROW(multiLayerStorage.pushView(std::move(*view)));

        auto view2 = multiLayerStorage.fork();
        BOOST_CHECK_THROW(
            co_await storage2::writeOne(view2, key, entry), NotExistsMutableStorageError);

        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(merge)
{
    task::syncWait([this]() -> task::Task<void> {
        auto view = std::make_optional(multiLayerStorage.fork());
        view->newMutable();
        auto toKey = std::ranges::views::transform(
            [](int num) { return StateKey{"test_table"sv, fmt::format("key: {}", num)}; });
        auto toValue = std::ranges::views::transform([](int num) {
            storage::Entry entry;
            entry.set(fmt::format("value: {}", num));
            return entry;
        });

        co_await storage2::writeSome(
            *view, std::ranges::views::zip(std::ranges::iota_view<int, int>(0, 100) | toKey,
                       std::ranges::iota_view<int, int>(0, 100) | toValue));

        BOOST_CHECK_THROW(
            co_await multiLayerStorage.mergeBackStorage(), NotExistsImmutableStorageError);

        multiLayerStorage.pushView(std::move(*view));
        co_await multiLayerStorage.mergeBackStorage();

        auto view2 = multiLayerStorage.fork();
        auto keys = std::ranges::iota_view<int, int>(0, 100) | toKey;
        auto values = co_await storage2::readSome(view2, keys);

        for (auto&& [index, value] : ::ranges::views::enumerate(values))
        {
            BOOST_REQUIRE(value.has_value());
            BOOST_CHECK_EQUAL(value->get(), fmt::format("value: {}", index));
        }
        BOOST_CHECK_EQUAL(std::ranges::size(values), 100);

        auto view3 = multiLayerStorage.fork();
        view3.newMutable();
        co_await storage2::removeSome(view3, std::ranges::iota_view<int, int>(20, 30) | toKey);
        multiLayerStorage.pushView(std::move(view3));
        co_await multiLayerStorage.mergeBackStorage();

        auto values2 = co_await storage2::readSome(view3, keys);
        for (auto&& [index, value] : ::ranges::views::enumerate(values2))
        {
            if (index >= 20 && index < 30)
            {
                BOOST_CHECK(!value);
            }
            else
            {
                BOOST_CHECK(value);
            }
        }

        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(mergeViewPersistsToBackend)
{
    task::syncWait([this]() -> task::Task<void> {
        auto view = std::make_optional(multiLayerStorage.fork());
        view->newMutable();
        StateKey key{"test_table"sv, "test_key"sv};
        storage::Entry entry;
        entry.set("Hello mergeView!");
        co_await storage2::writeOne(*view, key, entry);

        // mergeView 落盘：先入栈再合并最旧层 → backend（m_latestBackend）
        co_await multiLayerStorage.mergeView(std::move(*view));

        // 数据经 backend 层读到——证明已落盘,非仅内存层栈
        // （merge 后栈空,fork() 读等价 backend 读;直接 latestBackend() 最严格）
        auto backendRead = co_await storage2::readOne(multiLayerStorage.latestBackend(), key);
        BOOST_REQUIRE(backendRead.has_value());
        BOOST_CHECK_EQUAL(backendRead->get(), entry.get());

        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(committedSnapshotIsPointInTime)
{
    task::syncWait([this]() -> task::Task<void> {
        StateKey const key{"test_table"sv, "snapshot_key"sv};
        StateKey const added{"test_table"sv, "added_after_snapshot"sv};
        auto initial = multiLayerStorage.fork();
        initial.newMutable();
        co_await storage2::writeOne(initial, key, storage::Entry{"old"});
        multiLayerStorage.pushView(std::move(initial));
        co_await multiLayerStorage.mergeBackStorage();

        auto before = multiLayerStorage.forkCommittedSnapshot();
        auto next = multiLayerStorage.fork();
        next.newMutable();
        co_await storage2::writeOne(next, key, storage::Entry{"new"});
        co_await storage2::writeOne(next, added, storage::Entry{"added"});
        multiLayerStorage.pushView(std::move(next));
        co_await multiLayerStorage.mergeBackStorage();

        auto during = multiLayerStorage.forkCommittedSnapshot(&before);
        auto after = multiLayerStorage.forkCommittedSnapshot();
        auto const beforeRows = co_await storage2::readSome(before, std::array{key, added});
        auto const duringRows = co_await storage2::readSome(during, std::array{key, added});
        auto const afterRows = co_await storage2::readSome(after, std::array{key, added});
        BOOST_REQUIRE(beforeRows[0] && duringRows[0] && afterRows[0] && afterRows[1]);
        BOOST_CHECK_EQUAL(beforeRows[0]->get(), "old");
        BOOST_CHECK(!beforeRows[1]);
        BOOST_CHECK_EQUAL(duringRows[0]->get(), "old");
        BOOST_CHECK(!duringRows[1]);
        BOOST_CHECK_EQUAL(afterRows[0]->get(), "new");
        BOOST_CHECK_EQUAL(afterRows[1]->get(), "added");
    }());
}

BOOST_AUTO_TEST_CASE(committedSnapshotCopiesDerivedBackend)
{
    struct DerivedBackend : BackendStorage
    {
        DerivedBackend() = default;

        int generation = 0;
        int snapshotGeneration() const { return generation; }
    };

    static_assert(
        !std::same_as<decltype(std::declval<DerivedBackend&>().readSnapshot()), DerivedBackend>);
    DerivedBackend backend;
    TrivialCheckpointStorage<StateKey, StateValue, DerivedBackend> checkpointBackend(backend);
    MultiLayerStorage<MutableStorage, void, decltype(checkpointBackend)> multiLayerStorage(
        checkpointBackend);

    task::syncWait([&]() -> task::Task<void> {
        StateKey const key{"test_table"sv, "derived_snapshot_key"sv};
        StateKey const added{"test_table"sv, "derived_added_after_snapshot"sv};
        backend.generation = 7;
        co_await storage2::writeOne(backend, key, storage::Entry{"old"});
        auto before = multiLayerStorage.forkCommittedSnapshot();

        backend.generation = 8;
        co_await storage2::writeOne(backend, key, storage::Entry{"new"});
        co_await storage2::writeOne(backend, added, storage::Entry{"added"});
        auto pinned = multiLayerStorage.forkCommittedSnapshot(&before);
        auto after = multiLayerStorage.forkCommittedSnapshot();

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
        BOOST_CHECK_EQUAL(before.backendStorageRef().snapshotGeneration(), 7);
        BOOST_CHECK_EQUAL(pinned.backendStorageRef().snapshotGeneration(), 7);
        BOOST_CHECK_EQUAL(after.backendStorageRef().snapshotGeneration(), 8);
    }());
}

BOOST_AUTO_TEST_CASE(committedSnapshotWaitsForMultiBucketMerge)
{
    using namespace std::chrono_literals;
    using ConcurrentStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::CONCURRENT |
                                  memory_storage::LOGICAL_DELETION),
        std::hash<StateKey>>;
    constexpr unsigned bucketCount = 8;

    struct MergeControl
    {
        std::binary_semaphore mergePaused{0};
        std::binary_semaphore resumeMerge{0};
        std::atomic<bool> mergeInProgress{false};
        std::atomic<bool> copiedDuringMerge{false};
    };

    struct ControlledBackend : ConcurrentStorage
    {
        ControlledBackend(unsigned buckets, MergeControl& control)
          : ConcurrentStorage(buckets), m_control(&control)
        {}
        ControlledBackend(ControlledBackend const& other)
          : ConcurrentStorage(other), m_control(other.m_control)
        {
            if (m_control->mergeInProgress.load())
            {
                m_control->copiedDuringMerge.store(true);
            }
        }
        ControlledBackend(ControlledBackend&&) noexcept = default;

        task::Task<void> merge(ConcurrentStorage& fromStorage)
        {
            ConcurrentStorage deferred(static_cast<unsigned>(this->m_buckets.size()));
            for (auto index = deferred.m_buckets.size() / 2; index < deferred.m_buckets.size();
                ++index)
            {
                ConcurrentStorage::Lock lock(fromStorage.m_buckets[index].mutex, true);
                fromStorage.m_buckets[index].container.swap(deferred.m_buckets[index].container);
            }

            m_control->mergeInProgress.store(true);
            co_await ConcurrentStorage::merge(fromStorage);
            m_control->mergePaused.release();
            m_control->resumeMerge.acquire();
            co_await ConcurrentStorage::merge(deferred);
            m_control->mergeInProgress.store(false);
            co_return;
        }

        MergeControl* m_control;
    };

    MergeControl control;
    ControlledBackend backendStorage(bucketCount, control);
    TrivialCheckpointStorage<StateKey, StateValue, ControlledBackend> checkpointBackend(
        backendStorage);
    MultiLayerStorage<ConcurrentStorage, void, decltype(checkpointBackend)> multiLayerStorage(
        checkpointBackend);

    auto keyInBucket = [&](unsigned bucket, std::string_view prefix) {
        for (unsigned index = 0;; ++index)
        {
            StateKey key{"test_table"sv, fmt::format("{}:{}", prefix, index)};
            if (backendStorage.getBucketIndex(key) == bucket)
            {
                return key;
            }
        }
    };
    auto const updatedKey = keyInBucket(1, "updated");
    auto const removedKey = keyInBucket(3, "removed");
    auto const deferredKey = keyInBucket(6, "deferred");

    task::syncWait([&]() -> task::Task<void> {
        co_await storage2::writeOne(backendStorage, updatedKey, storage::Entry{"old-updated"});
        co_await storage2::writeOne(backendStorage, removedKey, storage::Entry{"old-removed"});
        co_await storage2::writeOne(backendStorage, deferredKey, storage::Entry{"old-deferred"});
    }());
    auto before = multiLayerStorage.forkCommittedSnapshot();

    task::syncWait([&]() -> task::Task<void> {
        auto next = multiLayerStorage.fork();
        next.newMutable(bucketCount);
        co_await storage2::writeOne(next, updatedKey, storage::Entry{"new-updated"});
        co_await storage2::removeOne(next, removedKey);
        co_await storage2::writeOne(next, deferredKey, storage::Entry{"new-deferred"});
        multiLayerStorage.pushView(std::move(next));
    }());

    auto mergeFuture = std::async(
        std::launch::async, [&] { task::syncWait(multiLayerStorage.mergeBackStorage()); });
    control.mergePaused.acquire();
    auto const partialRows = task::syncWait(
        storage2::readSome(backendStorage, std::array{updatedKey, removedKey, deferredKey}));
    auto const observedPartialMerge = partialRows[0] && partialRows[0]->get() == "new-updated" &&
                                      !partialRows[1] && partialRows[2] &&
                                      partialRows[2]->get() == "old-deferred";

    std::promise<void> snapshotStarted;
    auto snapshotStartedFuture = snapshotStarted.get_future();
    auto snapshotFuture = std::async(std::launch::async, [&] {
        snapshotStarted.set_value();
        return multiLayerStorage.forkCommittedSnapshot();
    });
    snapshotStartedFuture.wait();
    auto const snapshotBlocked = snapshotFuture.wait_for(50ms) == std::future_status::timeout;

    control.resumeMerge.release();
    mergeFuture.get();
    auto during = snapshotFuture.get();

    BOOST_CHECK(observedPartialMerge);
    BOOST_CHECK(snapshotBlocked);
    BOOST_CHECK(!control.copiedDuringMerge.load());
    auto const keys = std::array{updatedKey, removedKey, deferredKey};
    auto const beforeRows = task::syncWait(storage2::readSome(before, keys));
    auto const duringRows = task::syncWait(storage2::readSome(during, keys));
    auto const backendRows = task::syncWait(storage2::readSome(backendStorage, keys));
    BOOST_REQUIRE(beforeRows[0] && beforeRows[1] && beforeRows[2]);
    BOOST_CHECK_EQUAL(beforeRows[0]->get(), "old-updated");
    BOOST_CHECK_EQUAL(beforeRows[1]->get(), "old-removed");
    BOOST_CHECK_EQUAL(beforeRows[2]->get(), "old-deferred");
    BOOST_REQUIRE(duringRows[0] && !duringRows[1] && duringRows[2]);
    BOOST_CHECK_EQUAL(duringRows[0]->get(), "new-updated");
    BOOST_CHECK_EQUAL(duringRows[2]->get(), "new-deferred");
    BOOST_REQUIRE(backendRows[0] && !backendRows[1] && backendRows[2]);
    BOOST_CHECK_EQUAL(backendRows[0]->get(), "new-updated");
    BOOST_CHECK_EQUAL(backendRows[2]->get(), "new-deferred");

    task::syncWait(storage2::writeOne(backendStorage, updatedKey, storage::Entry{"later"}));
    auto const stableRows = task::syncWait(storage2::readSome(during, keys));
    BOOST_REQUIRE(stableRows[0] && !stableRows[1] && stableRows[2]);
    BOOST_CHECK_EQUAL(stableRows[0]->get(), "new-updated");
    BOOST_CHECK_EQUAL(stableRows[2]->get(), "new-deferred");
}

BOOST_AUTO_TEST_CASE(mergeViewNoMutableIsNoop)
{
    task::syncWait([this]() -> task::Task<void> {
        auto view = multiLayerStorage.fork();  // 未 newMutable → m_mutableStorage 为空
        BOOST_CHECK_NO_THROW(co_await multiLayerStorage.mergeView(std::move(view)));
        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(mergeViewMergesOldestLayer)
{
    // 审查修正（spec §4）：mergeBackStorage 合并最旧层（FIFO,MultiLayerStorage.h:570）。
    // 验证前置条件"push 前栈空才立即落盘"与栈积压时最近层留存的 one-block lag 语义。
    // ⚠️ 相对 brief 补一行：fork() 只把当前栈拷贝进 view 的 immutable storages，
    //    写 mutable 不会入栈——须先 pushView(v1) 使栈为 [v1]，mergeView(v2) 后才
    //    有「最旧层 v1 落 backend、最近层 v2 留内存」的 one-block lag 可断言。
    task::syncWait([this]() -> task::Task<void> {
        auto v1 = std::make_optional(multiLayerStorage.fork());
        v1->newMutable();
        StateKey k1{"test_table"sv, "k1"sv};
        storage::Entry e1;
        e1.set("v1");
        co_await storage2::writeOne(*v1, k1, e1);
        multiLayerStorage.pushView(std::move(*v1));  // 入栈 → 栈 [v1]

        auto v2 = std::make_optional(multiLayerStorage.fork());
        v2->newMutable();
        StateKey k2{"test_table"sv, "k2"sv};
        storage::Entry e2;
        e2.set("v2");
        co_await storage2::writeOne(*v2, k2, e2);

        // 栈为 [v2, v1]（push_front 次序）。mergeView(v2) → push v2 后 merge 最旧层 v1。
        co_await multiLayerStorage.mergeView(std::move(*v2));

        // 最旧层 v1 落 backend；v2 仍在内存前端,未落（one-block lag）
        auto r1 = co_await storage2::readOne(multiLayerStorage.latestBackend(), k1);
        BOOST_REQUIRE(r1.has_value());
        BOOST_CHECK_EQUAL(r1->get(), e1.get());
        auto r2 = co_await storage2::readOne(multiLayerStorage.latestBackend(), k2);
        BOOST_CHECK(!r2.has_value());  // v2 未落

        co_return;
    }());
}

BOOST_AUTO_TEST_CASE(rangeMulti)
{
    using MutableStorage = memory_storage::MemoryStorage<int, int,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    using BackendStorage = memory_storage::MemoryStorage<int, int,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LRU)>;
    using CheckpointBackend = TrivialCheckpointStorage<int, int, BackendStorage>;

    task::syncWait([]() -> task::Task<void> {
        BackendStorage backendStorage;
        CheckpointBackend checkpointBackend(backendStorage);
        co_await storage2::writeSome(backendStorage,
            std::ranges::views::zip(std::ranges::views::iota(0, 4), std::ranges::views::repeat(0)));

        MultiLayerStorage<MutableStorage, void, CheckpointBackend> myMultiLayerStorage(
            checkpointBackend);

        auto view1 = myMultiLayerStorage.fork();
        view1.newMutable();
        co_await storage2::writeSome(view1,
            std::ranges::views::zip(std::ranges::views::iota(2, 6), std::ranges::views::repeat(1)));
        co_await storage2::removeOne(view1, 2);
        myMultiLayerStorage.pushView(std::move(view1));

        auto view2 = myMultiLayerStorage.fork();
        view2.newMutable();
        co_await storage2::writeSome(view2,
            std::ranges::views::zip(std::ranges::views::iota(4, 8), std::ranges::views::repeat(2)));

        auto resultList = co_await storage2::readSome(view2, std::ranges::views::iota(0, 8));
        auto vecList = resultList | std::ranges::views::transform([](auto input) {
            return input.value_or(-1);
        }) | std::ranges::to<std::vector>();
        BOOST_CHECK_EQUAL(resultList.size(), 8);
        auto expectList = std::vector<int>({0, 0, -1, 1, 2, 2, 2, 2});
        BOOST_CHECK_EQUAL_COLLECTIONS(
            vecList.begin(), vecList.end(), expectList.begin(), expectList.end());

        auto range = co_await storage2::range(view2);
        auto i = 0;
        std::vector<int> vecList2;
        while (auto keyValue = co_await range.next())
        {
            auto& [key, value] = *keyValue;
            if (auto* ptr = std::get_if<int>(std::addressof(value)))
            {
                std::cout << fmt::format("key: {}, value: {}\n", key, *ptr);
                BOOST_CHECK_EQUAL(key, i);
                vecList2.emplace_back(*ptr);
            }
            else
            {
                vecList2.emplace_back(-1);
            }
            ++i;
        }
        BOOST_CHECK_EQUAL_COLLECTIONS(
            vecList2.begin(), vecList2.end(), expectList.begin(), expectList.end());

        ReadWriteSetStorage<decltype(view2)> readWriteSetStorage(view2);
        auto range2 = co_await storage2::range(readWriteSetStorage);
    }());
}

BOOST_AUTO_TEST_CASE(deletedEntry)
{
    task::syncWait([this]() -> task::Task<void> {
        auto view = multiLayerStorage.fork();
        view.newMutable();
        StateKey key{"test_table"sv, "test_key"sv};

        storage::Entry entry;
        entry.set("Hello world!");
        co_await storage2::writeOne(view, key, entry);
        StateKey key2{"test_table"sv, "test_key2"sv};
        co_await storage2::writeOne(view, key2, entry);

        multiLayerStorage.pushView(std::move(view));

        auto view2 = multiLayerStorage.fork();
        view2.newMutable();
        co_await storage2::removeOne(view2, key);

        BOOST_CHECK(!co_await storage2::existsOne(view2, key));

        auto values = co_await storage2::readSome(view2, std::ranges::views::single(key));
        BOOST_CHECK(!values[0]);

        auto range = co_await storage2::range(view2);
        auto keyValue = co_await range.next();
        BOOST_CHECK(keyValue);
        BOOST_CHECK_EQUAL(std::get<0>(*keyValue), key);
        BOOST_CHECK(std::holds_alternative<DELETED_TYPE>(std::get<1>(*keyValue)));
        keyValue = co_await range.next();
        BOOST_CHECK(keyValue);
        BOOST_CHECK_EQUAL(std::get<0>(*keyValue), key2);
    }());
}

// BYPASS_MULTILAYER: readOneRaw stops at the first layer that exists and
// returns NOT_EXISTS without falling through. The untagged overload walks
// the full chain (mutable → immutable → cache → backend) and only returns
// NOT_EXISTS when no layer holds the key.
BOOST_AUTO_TEST_CASE(bypassMultiLayerReadOneRaw)
{
    task::syncWait([this]() -> task::Task<void> {
        // Pre-populate the backend with a key
        StateKey backendKey{"test_table"sv, "backend_key"sv};
        storage::Entry backendEntry;
        backendEntry.set("backend_value");
        co_await storage2::writeOne(backendStorage, backendKey, backendEntry);

        // Fork a view with a mutable layer holding a different key
        auto view = multiLayerStorage.fork();
        view.newMutable();
        StateKey mutableKey{"test_table"sv, "mutable_key"sv};
        storage::Entry mutableEntry;
        mutableEntry.set("mutable_value");
        co_await storage2::writeOne(view, mutableKey, mutableEntry);

        // Both paths agree on a key present in the mutable layer
        auto mutableByBypass = co_await view.readOneRaw(mutableKey, storage2::BYPASS_MULTILAYER);
        BOOST_CHECK(std::holds_alternative<storage::Entry>(mutableByBypass));
        BOOST_CHECK_EQUAL(std::get<storage::Entry>(mutableByBypass).get(), "mutable_value"sv);

        auto mutableByNormal = co_await view.readOneRaw(mutableKey);
        BOOST_CHECK(std::holds_alternative<storage::Entry>(mutableByNormal));
        BOOST_CHECK_EQUAL(std::get<storage::Entry>(mutableByNormal).get(), "mutable_value"sv);

        // Divergence on a key that only exists in the backend:
        // BYPASS_MULTILAYER → NOT_EXISTS (stops at mutable, unconditional co_return)
        auto backendByBypass = co_await view.readOneRaw(backendKey, storage2::BYPASS_MULTILAYER);
        BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(backendByBypass));

        // No tag → falls through the full chain, reaches backend
        auto backendByNormal = co_await view.readOneRaw(backendKey);
        BOOST_CHECK(std::holds_alternative<storage::Entry>(backendByNormal));
        BOOST_CHECK_EQUAL(std::get<storage::Entry>(backendByNormal).get(), "backend_value"sv);

        co_return;
    }());
}

// Same layer-resolution test for the batch path (readSomeRaw).
BOOST_AUTO_TEST_CASE(bypassMultiLayerReadSomeRaw)
{
    task::syncWait([this]() -> task::Task<void> {
        StateKey backendKey{"test_table"sv, "backend_key"sv};
        storage::Entry backendEntry;
        backendEntry.set("backend_value");
        co_await storage2::writeOne(backendStorage, backendKey, backendEntry);

        auto view = multiLayerStorage.fork();
        view.newMutable();
        StateKey mutableKey{"test_table"sv, "mutable_key"sv};
        storage::Entry mutableEntry;
        mutableEntry.set("mutable_value");
        co_await storage2::writeOne(view, mutableKey, mutableEntry);

        // BYPASS_MULTILAYER: backend-only key → NOT_EXISTS
        auto bypassValues = co_await view.readSomeRaw(
            std::vector{mutableKey, backendKey}, storage2::BYPASS_MULTILAYER);
        BOOST_CHECK(std::holds_alternative<storage::Entry>(bypassValues[0]));
        BOOST_CHECK_EQUAL(std::get<storage::Entry>(bypassValues[0]).get(), "mutable_value"sv);
        BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(bypassValues[1]));

        // No tag: backend-only key → resolved from backend
        auto normalValues = co_await view.readSomeRaw(std::vector{mutableKey, backendKey});
        BOOST_CHECK(std::holds_alternative<storage::Entry>(normalValues[0]));
        BOOST_CHECK_EQUAL(std::get<storage::Entry>(normalValues[0]).get(), "mutable_value"sv);
        BOOST_CHECK(std::holds_alternative<storage::Entry>(normalValues[1]));
        BOOST_CHECK_EQUAL(std::get<storage::Entry>(normalValues[1]).get(), "backend_value"sv);

        co_return;
    }());
}

// BYPASS_READ_SET composed with BYPASS_MULTILAYER: the two tags travel
// together and each layer picks the one it cares about.
BOOST_AUTO_TEST_CASE(composedTagsReadOneRaw)
{
    task::syncWait([this]() -> task::Task<void> {
        StateKey backendKey{"test_table"sv, "backend_key"sv};
        storage::Entry backendEntry;
        backendEntry.set("backend_value");
        co_await storage2::writeOne(backendStorage, backendKey, backendEntry);

        auto view = multiLayerStorage.fork();
        view.newMutable();

        // Both tags together: BYPASS_MULTILAYER determines layer resolution
        // (topmost-only), BYPASS_READ_SET is irrelevant to this View but
        // forwarded to lower layers.
        auto result = co_await view.readOneRaw(
            backendKey, storage2::BYPASS_READ_SET, storage2::BYPASS_MULTILAYER);
        BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(result));

        co_return;
    }());
}

// Regression: Rollbackable pre-image capture through MultiLayerStorage.
//
// Rollbackable::storeOldValues / writeOne capture the pre-image of a key
// before writing, so rollback can restore the old value.  On base the read
// used DIRECT (= topmost-layer-only): a key whose value exists only in the
// backend (from an earlier block) and is first-written inside the current
// mutable layer captures NOT_EXISTS.  Rollback then erases the key from
// the mutable layer → the key does NOT appear in the block delta.
//
// Without BYPASS_MULTILAYER the pre-image resolves via the full layer
// chain and captures the backend value.  Rollback writes that value back
// → a same-value row appears in the block delta → XOR state root changes.
// The trigger is any tx with a reverted frame touching a pre-existing slot.
//
// This test asserts that BYPASS_READ_SET | BYPASS_MULTILAYER delivers
// NOT_EXISTS (the old DIRECT behaviour), while the untagged overload
// resolves through the full chain — so the divergence is visible and the
// tag composition works as designed.
BOOST_AUTO_TEST_CASE(preImageCaptureBypassMultiLayerRegression)
{
    task::syncWait([this]() -> task::Task<void> {
        // Simulate a key that exists in the backend from a previous block
        StateKey key{"test_table"sv, "preimage_key"sv};
        storage::Entry backendEntry;
        backendEntry.set("value_from_previous_block");
        co_await storage2::writeOne(backendStorage, key, backendEntry);

        // Fork a new view with a mutable layer (new transaction frame).
        // The key has NOT been written in this frame yet.
        auto view = multiLayerStorage.fork();
        view.newMutable();

        // Pre-image capture with BYPASS_READ_SET | BYPASS_MULTILAYER:
        // BYPASS_MULTILAYER → stops at mutable layer → NOT_EXISTS.
        // This is the old DIRECT behaviour and must NOT change.
        auto bypassResult =
            co_await view.readOneRaw(key, storage2::BYPASS_READ_SET, storage2::BYPASS_MULTILAYER);
        BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(bypassResult));

        // Untagged read: walks the full chain → reaches the backend.
        auto normalResult = co_await view.readOneRaw(key);
        BOOST_CHECK(std::holds_alternative<storage::Entry>(normalResult));
        BOOST_CHECK_EQUAL(
            std::get<storage::Entry>(normalResult).get(), "value_from_previous_block"sv);

        // Verify the batch path as well (storeOldValues uses readSomeRaw)
        auto bypassBatch = co_await view.readSomeRaw(
            std::vector{key}, storage2::BYPASS_READ_SET, storage2::BYPASS_MULTILAYER);
        BOOST_CHECK_EQUAL(bypassBatch.size(), 1u);
        BOOST_CHECK(std::holds_alternative<storage2::NOT_EXISTS_TYPE>(bypassBatch[0]));

        auto normalBatch = co_await view.readSomeRaw(std::vector{key});
        BOOST_CHECK_EQUAL(normalBatch.size(), 1u);
        BOOST_CHECK(std::holds_alternative<storage::Entry>(normalBatch[0]));
        BOOST_CHECK_EQUAL(
            std::get<storage::Entry>(normalBatch[0]).get(), "value_from_previous_block"sv);

        co_return;
    }());
}

BOOST_AUTO_TEST_SUITE_END()