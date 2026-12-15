#include "StorageTreeTestUtils.h"
#include "TrivialCheckpointStorage.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/VersionedMultiLayerStorage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-task/Wait.h"
#include <fmt/format.h>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <coroutine>
#include <future>
#include <memory>
#include <semaphore>
#include <thread>

using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace std::string_view_literals;

namespace versioned_storage_test
{
using MutableStorage = memory_storage::MemoryStorage<StateKey, StateValue,
    memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
using BackendStorage = memory_storage::MemoryStorage<StateKey, StateValue,
    memory_storage::Attribute(memory_storage::ORDERED | memory_storage::CONCURRENT),
    std::hash<StateKey>>;

BOOST_AUTO_TEST_SUITE(TestVersionedMultiLayerStorage)

BOOST_AUTO_TEST_CASE(finalizedViewIsPointInTime)
{
    BackendStorage backend;
    TrivialCheckpointStorage<StateKey, StateValue, BackendStorage> checkpoint(backend);
    VersionedMultiLayerStorage<MutableStorage, void, decltype(checkpoint)> storage(checkpoint);

    StateKey const key{"test_table"sv, "snapshot_key"sv};
    StateKey const added{"test_table"sv, "added_after_snapshot"sv};
    auto initial = storage.finalizedView();
    initial.newMutable();
    task::syncWait(storage2::writeOne(initial, key, storage::Entry{"old"}));
    bcos::test::finalizeTreeLayer(storage, initial);
    auto before = storage.finalizedView();

    auto next = storage.finalizedView();
    next.newMutable();
    task::syncWait(storage2::writeOne(next, key, storage::Entry{"new"}));
    task::syncWait(storage2::writeOne(next, added, storage::Entry{"added"}));
    bcos::test::finalizeTreeLayer(storage, next);
    auto after = storage.finalizedView();

    auto const beforeRows = task::syncWait(storage2::readSome(before, std::array{key, added}));
    auto const afterRows = task::syncWait(storage2::readSome(after, std::array{key, added}));
    BOOST_REQUIRE(beforeRows[0] && afterRows[0] && afterRows[1]);
    BOOST_CHECK_EQUAL(beforeRows[0]->get(), "old");
    BOOST_CHECK(!beforeRows[1]);
    BOOST_CHECK_EQUAL(afterRows[0]->get(), "new");
    BOOST_CHECK_EQUAL(afterRows[1]->get(), "added");
}

BOOST_AUTO_TEST_CASE(finalizedViewCopiesDerivedBackend)
{
    struct DerivedBackend : BackendStorage
    {
        int generation = 0;
        int snapshotGeneration() const { return generation; }
    };

    static_assert(
        !std::same_as<decltype(std::declval<DerivedBackend&>().readSnapshot()), DerivedBackend>);
    DerivedBackend backend;
    TrivialCheckpointStorage<StateKey, StateValue, DerivedBackend> checkpoint(backend);
    VersionedMultiLayerStorage<MutableStorage, void, decltype(checkpoint)> storage(checkpoint);

    task::syncWait([&]() -> task::Task<void> {
        StateKey const key{"test_table"sv, "derived_snapshot_key"sv};
        StateKey const added{"test_table"sv, "derived_added_after_snapshot"sv};
        backend.generation = 7;
        co_await storage2::writeOne(backend, key, storage::Entry{"old"});
        auto before = storage.finalizedView();

        backend.generation = 8;
        co_await storage2::writeOne(backend, key, storage::Entry{"new"});
        co_await storage2::writeOne(backend, added, storage::Entry{"added"});
        auto after = storage.finalizedView();

        auto const beforeRows = co_await storage2::readSome(before, std::array{key, added});
        auto const afterRows = co_await storage2::readSome(after, std::array{key, added});
        BOOST_REQUIRE(beforeRows[0] && afterRows[0] && afterRows[1]);
        BOOST_CHECK_EQUAL(beforeRows[0]->get(), "old");
        BOOST_CHECK(!beforeRows[1]);
        BOOST_CHECK_EQUAL(afterRows[0]->get(), "new");
        BOOST_CHECK_EQUAL(afterRows[1]->get(), "added");
        BOOST_CHECK_EQUAL(before.backendStorageRef().snapshotGeneration(), 7);
        BOOST_CHECK_EQUAL(after.backendStorageRef().snapshotGeneration(), 8);
    }());
}

BOOST_AUTO_TEST_CASE(finalizeCanResumeOnAnotherThread)
{
    struct ThreadSwitchState
    {
        std::thread::id threadId;
        std::binary_semaphore returned{0};
    };

    // Switch while finalizeUpTo() is in a layer range(), after it has acquired the outer
    // finalization semaphore and before it enters mergeFinalized(). This verifies cross-thread
    // semaphore release without releasing the base class's thread-affine std::mutex elsewhere.
    struct ThreadSwitchMutableStorage : MutableStorage
    {
        using Base = MutableStorage;
        using Base::Base;
        explicit ThreadSwitchMutableStorage(ThreadSwitchState& state) : m_state(&state) {}

        struct SwitchToNewThread
        {
            ThreadSwitchState* state;

            static bool await_ready() noexcept { return false; }
            void await_suspend(std::coroutine_handle<> handle)
            {
                auto* statePtr = state;
                std::thread([handle, statePtr] {
                    statePtr->threadId = std::this_thread::get_id();
                    handle.resume();
                    statePtr->returned.release();
                }).detach();
            }
            static void await_resume() noexcept {}
        };

        task::Task<Base::Iterator> range()
        {
            co_await SwitchToNewThread{m_state};
            co_return co_await Base::range();
        }

        ThreadSwitchState* m_state;
    };

    ThreadSwitchState switchState;
    BackendStorage backend;
    TrivialCheckpointStorage<StateKey, StateValue, BackendStorage> checkpoint(backend);
    VersionedMultiLayerStorage<ThreadSwitchMutableStorage, void, decltype(checkpoint)> storage(
        checkpoint);
    auto next = storage.finalizedView();
    next.m_mutableStorage = std::make_shared<ThreadSwitchMutableStorage>(switchState);
    StateKey const key{"test_table"sv, "cross_thread_finalize"sv};
    task::syncWait(storage2::writeOne(next, key, storage::Entry{"committed"}));
    auto const nodeId = bcos::test::attachTreeLayer(storage, next);
    auto const callerThread = std::this_thread::get_id();

    BOOST_CHECK_NO_THROW(task::syncWait(storage.finalizeUpTo(nodeId)));
    switchState.returned.acquire();
    BOOST_CHECK(switchState.threadId != callerThread);
    BOOST_CHECK_NO_THROW(storage.forkMutable(storage.finalizedTip()));
    auto committed = task::syncWait(storage2::readOne(storage.latestBackend(), key));
    BOOST_REQUIRE(committed);
    BOOST_CHECK_EQUAL(committed->get(), "committed");
}

BOOST_AUTO_TEST_CASE(finalizedViewWaitsForMultiBucketMerge)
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
    ControlledBackend backend(bucketCount, control);
    TrivialCheckpointStorage<StateKey, StateValue, ControlledBackend> checkpoint(backend);
    VersionedMultiLayerStorage<ConcurrentStorage, void, decltype(checkpoint)> storage(checkpoint);

    auto keyInBucket = [&](unsigned bucket, std::string_view prefix) {
        for (unsigned index = 0;; ++index)
        {
            StateKey key{"test_table"sv, fmt::format("{}:{}", prefix, index)};
            if (backend.getBucketIndex(key) == bucket)
            {
                return key;
            }
        }
    };
    auto const updatedKey = keyInBucket(1, "updated");
    auto const removedKey = keyInBucket(3, "removed");
    auto const deferredKey = keyInBucket(6, "deferred");

    task::syncWait([&]() -> task::Task<void> {
        co_await storage2::writeOne(backend, updatedKey, storage::Entry{"old-updated"});
        co_await storage2::writeOne(backend, removedKey, storage::Entry{"old-removed"});
        co_await storage2::writeOne(backend, deferredKey, storage::Entry{"old-deferred"});
    }());
    auto before = storage.finalizedView();
    auto next = storage.finalizedView();
    next.newMutable(bucketCount);
    task::syncWait([&]() -> task::Task<void> {
        co_await storage2::writeOne(next, updatedKey, storage::Entry{"new-updated"});
        co_await storage2::removeOne(next, removedKey);
        co_await storage2::writeOne(next, deferredKey, storage::Entry{"new-deferred"});
    }());
    auto const nodeId = bcos::test::attachTreeLayer(storage, next);

    auto mergeFuture =
        std::async(std::launch::async, [&] { task::syncWait(storage.finalizeUpTo(nodeId)); });
    control.mergePaused.acquire();
    auto const partialRows = task::syncWait(
        storage2::readSome(backend, std::array{updatedKey, removedKey, deferredKey}));
    auto const observedPartialMerge = partialRows[0] && partialRows[0]->get() == "new-updated" &&
                                      !partialRows[1] && partialRows[2] &&
                                      partialRows[2]->get() == "old-deferred";

    std::promise<void> snapshotStarted;
    auto snapshotStartedFuture = snapshotStarted.get_future();
    auto snapshotFuture = std::async(std::launch::async, [&] {
        snapshotStarted.set_value();
        return storage.finalizedView();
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
    auto const backendRows = task::syncWait(storage2::readSome(backend, keys));
    BOOST_REQUIRE(beforeRows[0] && beforeRows[1] && beforeRows[2]);
    BOOST_CHECK_EQUAL(beforeRows[0]->get(), "old-updated");
    BOOST_CHECK_EQUAL(beforeRows[1]->get(), "old-removed");
    BOOST_CHECK_EQUAL(beforeRows[2]->get(), "old-deferred");
    BOOST_REQUIRE(duringRows[0] && duringRows[1] && duringRows[2]);
    BOOST_CHECK_EQUAL(duringRows[0]->get(), "old-updated");
    BOOST_CHECK_EQUAL(duringRows[1]->get(), "old-removed");
    BOOST_CHECK_EQUAL(duringRows[2]->get(), "old-deferred");
    BOOST_REQUIRE(backendRows[0] && !backendRows[1] && backendRows[2]);
    BOOST_CHECK_EQUAL(backendRows[0]->get(), "new-updated");
    BOOST_CHECK_EQUAL(backendRows[2]->get(), "new-deferred");

    task::syncWait(storage2::writeOne(backend, updatedKey, storage::Entry{"later"}));
    auto const stableRows = task::syncWait(storage2::readSome(during, keys));
    BOOST_REQUIRE(stableRows[0] && stableRows[1] && stableRows[2]);
    BOOST_CHECK_EQUAL(stableRows[0]->get(), "old-updated");
    BOOST_CHECK_EQUAL(stableRows[1]->get(), "old-removed");
    BOOST_CHECK_EQUAL(stableRows[2]->get(), "old-deferred");
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace versioned_storage_test
