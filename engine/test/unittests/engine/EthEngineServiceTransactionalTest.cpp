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
 *
 * @file EthEngineServiceTransactionalTest.cpp
 * @brief Transactional (retry/commit) tests for EthEngineService
 */

#include "engine/bcos-engine/EngineServiceImpl.h"
#include "engine/bcos-engine/EngineTracker.h"
#include "engine/bcos-engine/EthEngineService.h"
#include "engine/bcos-engine/PayloadCache.h"
#include "engine/test/unittests/engine/EthServiceStubs.h"

#include <bcos-concepts/ByteBuffer.h>
#include <bcos-framework/ledger/LedgerConfig.h>
#include <bcos-framework/ledger/LedgerConfigState.h>
#include <bcos-framework/ledger/LedgerTypeDef.h>
#include <bcos-framework/storage/Entry.h>
#include <bcos-framework/storage/Serialize.h>
#include <bcos-framework/storage2/MemoryStorage.h>
#include <bcos-framework/storage2/MultiLayerStorage.h>
#include <bcos-framework/testutils/faker/FakeBlock.h>
#include <bcos-framework/testutils/faker/FakeLedger.h>
#include <bcos-ledger/LedgerMethods.h>
#include <bcos-mempool/MemPoolImpl.h>
#include <bcos-task/Wait.h>
#include <evmc/evmc.h>
#include <boost/test/unit_test.hpp>
#include <magic_enum/magic_enum.hpp>

#include <atomic>
#include <functional>
#include <thread>
#include <vector>

using namespace bcos;
using namespace bcos::engine;
using namespace bcos::txpool;

namespace eth_tx_test
{

using namespace bcos::engine::eth_test;

struct GateMergeStorage
{
    using ViewType = RealGlobalStateStorage::ViewType;
    using MutableStorage = RealGlobalStateStorage::MutableStorage;
    using FinalizationReport = RealGlobalStateStorage::FinalizationReport;

    RealGlobalStateBackendStorage backendStorage;
    RealGlobalCheckpointBackend checkpointBackend{backendStorage};
    RealGlobalStateStorage inner{checkpointBackend};
    std::shared_ptr<std::atomic<bool>> mergeGate = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> mergeStarted = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> pushViewGate = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<bool>> pushViewStarted = std::make_shared<std::atomic<bool>>(false);
    std::shared_ptr<std::atomic<bool>> throwOnMerge = std::make_shared<std::atomic<bool>>(false);
    // Landed merges only: incremented after the gate and the throw check.
    std::atomic<unsigned> mergeCount{0};
    // Mirror of the inner MultiLayerStorage deque depth: +1 per pushView, -1 per
    // landed deque-consuming merge (bare and extra overloads), unchanged on the
    // NotExistsImmutableStorageError empty-deque throw. The drain contract of
    // commit_drains_every_queued_layer asserts this reaches zero.
    std::atomic<int> queuedDepth{0};

    ViewType fork() { return inner.fork(); }
    ViewType forkCommitted() { return inner.forkCommitted(); }
    bool contains(bcos::h256 const& id) { return inner.contains(id); }
    bool empty() { return inner.empty(); }
    std::size_t size() { return inner.size(); }
    bcos::h256 finalizedTip() { return inner.finalizedTip(); }
    void initializeFinalized(bcos::h256 const& id) { inner.initializeFinalized(id); }
    std::optional<ViewType> viewAt(bcos::h256 const& id) { return inner.viewAt(id); }
    ViewType finalizedView() { return inner.finalizedView(); }

    void attach(bcos::h256 const& id, bcos::h256 const& parent,
        std::vector<RealGlobalStateStorage::LayerPtr> layers,
        std::optional<uint64_t> expectedParentGeneration = std::nullopt)
    {
        inner.attach(id, parent, std::move(layers), expectedParentGeneration);
        queuedDepth.store(static_cast<int>(inner.size()));
    }

    std::vector<bcos::h256> pathTo(bcos::h256 const& target) { return inner.pathTo(target); }
    void appendLayer(bcos::h256 const& id, RealGlobalStateStorage::LayerPtr layer)
    {
        inner.appendLayer(id, std::move(layer));
    }

    task::Task<RealGlobalStateStorage::FinalizationReport> finalizeUpTo(bcos::h256 const& target)
    {
        mergeStarted->store(true, std::memory_order_release);
        while (!mergeGate->load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        if (throwOnMerge->load())
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"merge failed"});
        }
        auto report = co_await inner.finalizeUpTo(target);
        mergeCount += static_cast<unsigned>(report.finalized.size());
        queuedDepth.store(static_cast<int>(inner.size()));
        co_return report;
    }

    std::vector<bcos::h256> discardLeaf(bcos::h256 const& id)
    {
        auto discarded = inner.discardLeaf(id);
        queuedDepth.store(static_cast<int>(inner.size()));
        return discarded;
    }

    std::vector<bcos::h256> discardBranch(bcos::h256 const& id)
    {
        auto discarded = inner.discardBranch(id);
        queuedDepth.store(static_cast<int>(inner.size()));
        return discarded;
    }

    void pushView(ViewType view)
    {
        pushViewStarted->store(true, std::memory_order_release);
        while (!pushViewGate->load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        inner.pushView(std::move(view));
        ++queuedDepth;
    }

    task::Task<std::shared_ptr<MutableStorage>> mergeBackStorage()
    {
        mergeStarted->store(true, std::memory_order_release);
        while (!mergeGate->load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        if (throwOnMerge->load())
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"merge failed"});
        }
        try
        {
            auto landed = co_await inner.mergeBackStorage();
            ++mergeCount;
            --queuedDepth;
            co_return landed;
        }
        catch (bcos::storage2::NotExistsImmutableStorageError const&)
        {
            // Empty deque: nothing was consumed, depth unchanged; rethrow so a
            // drain loop can tell the difference between landed and empty.
            throw;
        }
    }

    task::Task<std::shared_ptr<MutableStorage>> mergeBackStorage(MutableStorage& extra)
    {
        mergeStarted->store(true, std::memory_order_release);
        while (!mergeGate->load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        if (throwOnMerge->load())
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"merge failed"});
        }
        try
        {
            auto landed = co_await inner.mergeBackStorage(extra);
            ++mergeCount;
            --queuedDepth;
            co_return landed;
        }
        catch (bcos::storage2::NotExistsImmutableStorageError const&)
        {
            throw;
        }
    }

    task::Task<void> mergeToBackends(MutableStorage& extra)
    {
        mergeStarted->store(true, std::memory_order_release);
        while (!mergeGate->load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        if (throwOnMerge->load())
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"merge failed"});
        }
        co_await inner.mergeToBackends(extra);
        ++mergeCount;
    }
};

struct ArtifactNode
{
    int value = 0;
};

struct ThrowingArtifactsMap
{
    std::unordered_map<PayloadID, ArtifactNode> inner;
    bool throwOnAssign = false;

    struct AssignProxy
    {
        ArtifactNode& slot;
        bool& throwFlag;
        AssignProxy(ArtifactNode& s, bool& f) : slot(s), throwFlag(f) {}
        AssignProxy& operator=(ArtifactNode&&)
        {
            if (throwFlag)
            {
                throw std::runtime_error{"artifact assign failed"};
            }
            slot.value = 1;
            return *this;
        }
    };

    AssignProxy operator[](PayloadID const& id) { return AssignProxy(inner[id], throwOnAssign); }

    void erase(PayloadID const& id) { inner.erase(id); }
};

BuiltPayloadPtr makeEntry(PayloadID const& id)
{
    auto entry = std::make_shared<BuiltPayload>();
    entry->version = 3;
    entry->executionPayload.blockNumber = static_cast<bcos::protocol::BlockNumber>(id.size());
    return entry;
}

struct CommitCleanup
{
    std::vector<std::thread*> threads;
    std::vector<std::shared_ptr<std::atomic<bool>>> gates;

    ~CommitCleanup()
    {
        for (auto const& gate : gates)
        {
            if (gate)
            {
                gate->store(true, std::memory_order_release);
            }
        }
        for (auto* thread : threads)
        {
            if (thread != nullptr && thread->joinable())
            {
                thread->join();
            }
        }
    }
};

bool waitUntil(std::chrono::steady_clock::duration timeout, auto&& predicate)
{
    auto const deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate())
        {
            return true;
        }
        std::this_thread::yield();
    }
    return predicate();
}

class GatedFakeLedger : public bcos::test::FakeLedger
{
public:
    using FakeLedger::FakeLedger;

    std::atomic<bool> prewriteStarted{false};
    std::shared_ptr<std::atomic<bool>> prewriteGate = std::make_shared<std::atomic<bool>>(false);

    task::Task<std::string> prewriteBlock(bcos::storage::StorageInterface::Ptr storage,
        bcos::protocol::ConstTransactionsPtr blockTxs, bcos::protocol::Block::ConstPtr block,
        bool writeTxsAndReceipts, std::optional<bcos::crypto::HashType> blockHashOverride,
        bool writeNonces) override
    {
        (void)storage;
        (void)blockTxs;
        (void)block;
        (void)writeTxsAndReceipts;
        (void)blockHashOverride;
        (void)writeNonces;
        prewriteStarted.store(true, std::memory_order_release);
        // Keep the first prewrite on the commit thread (spin/yield) so task::syncWait can resume
        // without a cross-thread handle.resume() deadlock.
        while (!prewriteGate->load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        co_return std::string{};
    }
};

// A ledger stub whose prewrite actually persists the row the fail-closed guard
// reads (SYS_HASH_2_NUMBER), the way the real Ledger::prewriteBlock does.
// The commit path's own persist — not a hand-written row — must feed the guard.
class PersistingFakeLedger : public bcos::test::FakeLedger
{
public:
    PersistingFakeLedger(bcos::protocol::BlockFactory::Ptr blockFactory, size_t blockNumber,
        size_t txsSize, size_t sealerSize, std::vector<bcos::bytes> sealerList = {})
      : FakeLedger(blockFactory, blockNumber, txsSize, sealerSize, std::move(sealerList)),
        m_blockFactory(std::move(blockFactory))
    {}

    bcos::protocol::BlockFactory::Ptr m_blockFactory;
    std::atomic<unsigned> prewriteCount{0};

    task::Task<std::string> prewriteBlock(bcos::storage::StorageInterface::Ptr storage,
        bcos::protocol::ConstTransactionsPtr transactions, bcos::protocol::Block::ConstPtr block,
        bool writeTxsAndReceipts, std::optional<bcos::crypto::HashType> blockHashOverride,
        bool writeNonces) override
    {
        (void)writeTxsAndReceipts;
        (void)blockHashOverride;
        (void)writeNonces;
        if (block && m_blockFactory)
        {
            auto const header = block->blockHeader();
            auto rows = ledger::buildPrewriteBlockRows(block, transactions, *m_blockFactory,
                blockHashOverride.value_or(header->hash()), writeNonces);
            for (auto& [key, entry] : rows.rows)
            {
                auto const [table, rowKey] = executor_v1::StateKeyView{key}.get();
                storage->asyncSetRow(
                    std::string(table), std::string(rowKey), std::move(entry), [](auto&&) {});
            }
        }
        else if (block)
        {
            auto const header = block->blockHeader();
            bcos::storage::Entry hash2NumberEntry;
            hash2NumberEntry.set(std::to_string(header->number()));
            storage->asyncSetRow(ledger::SYS_HASH_2_NUMBER,
                bcos::concepts::bytebuffer::toView(header->hash()), std::move(hash2NumberEntry),
                [](auto&&) {});
        }
        ++prewriteCount;
        co_return std::string{};
    }
};

template <class ViewType>
struct ThrowingPayloadArtifactsMap
{
    std::unordered_map<PayloadID, EthPayloadArtifacts<ViewType>> inner;
    bool throwOnAssign = false;

    struct AssignProxy
    {
        EthPayloadArtifacts<ViewType>& slot;
        bool& throwFlag;
        AssignProxy(EthPayloadArtifacts<ViewType>& s, bool& f) : slot(s), throwFlag(f) {}
        AssignProxy& operator=(EthPayloadArtifacts<ViewType>&& other)
        {
            if (throwFlag)
            {
                throw std::runtime_error{"artifact assign failed"};
            }
            slot = std::move(other);
            return *this;
        }
    };

    AssignProxy operator[](PayloadID const& id) { return AssignProxy(inner[id], throwOnAssign); }

    void erase(PayloadID const& id) { inner.erase(id); }

    ThrowingPayloadArtifactsMap duplicate() const { return *this; }
};

template <class ViewType>
struct ThrowingClearArtifactStore
{
    std::unordered_map<PayloadID, EthPayloadArtifacts<ViewType>> inner;
    bool throwOnClear = false;

    void clear()
    {
        if (throwOnClear)
        {
            throw std::runtime_error{"artifacts clear failed"};
        }
        inner.clear();
    }
};

PayloadAttributes makeAttrs(std::uint64_t timestamp)
{
    PayloadAttributes attrs;
    attrs.timestamp = timestamp;
    attrs.prevRandao = h256(std::string(64, '1'));
    attrs.suggestedFeeRecipient = Address(std::string(40, '2'));
    attrs.withdrawals = std::vector<WithdrawalV1>{};
    attrs.parentBeaconBlockRoot = h256(std::string(64, '3'));
    return attrs;
}

}  // namespace eth_tx_test

namespace eth_tx_test
{

BOOST_AUTO_TEST_SUITE(EthEngineServiceTransactionalTest)

using namespace eth_tx_test;

BOOST_AUTO_TEST_CASE(payload_cache_put_and_retain_only_is_atomic)
{
    PayloadCache cache;
    for (std::uint64_t i = 0; i < 3; ++i)
    {
        auto entry = makeEntry("0x0" + std::to_string(i));
        cache.put("0x0" + std::to_string(i), h256(i + 1), entry);
    }
    BOOST_REQUIRE(cache.find("0x00"));
    BOOST_REQUIRE(cache.find("0x01"));

    auto retained = makeEntry("0xretained");
    cache.putAndRetainOnly("0xretained", h256(99), retained);

    BOOST_CHECK(!cache.find("0x00"));
    BOOST_CHECK(!cache.find("0x01"));
    BOOST_REQUIRE(cache.find("0xretained"));
    BOOST_CHECK_EQUAL(*cache.payloadIdForHash(h256(99)), "0xretained");
}

BOOST_AUTO_TEST_CASE(payload_cache_publish_from_restores_snapshot)
{
    PayloadCache cache;
    cache.put("0x01", h256(1), makeEntry("0x01"));
    auto snapshot = cache.duplicate();
    cache.put("0x02", h256(2), makeEntry("0x02"));
    BOOST_REQUIRE(cache.find("0x02"));

    cache.publishFrom(std::move(snapshot));
    BOOST_REQUIRE(cache.find("0x01"));
    BOOST_CHECK(!cache.find("0x02"));
}

BOOST_AUTO_TEST_CASE(publish_built_payload_rolls_back_cache_and_artifacts_on_throw)
{
    EngineTracker tracker;
    auto guard = tracker.lockExclusive();
    guard.putPayload("0xexisting", h256(1), makeEntry("0xexisting"));

    ThrowingArtifactsMap artifacts;
    artifacts.inner.emplace("0xexisting", ArtifactNode{.value = 42});
    artifacts.throwOnAssign = true;

    PayloadID newId = "0xnew";
    BOOST_CHECK_THROW(publishBuiltPayload(guard, artifacts, newId, h256(2), makeEntry(newId),
                          ArtifactNode{.value = 7}),
        std::runtime_error);

    BOOST_REQUIRE(guard.findPayload("0xexisting"));
    BOOST_CHECK(!guard.findPayload(newId));
    BOOST_CHECK_EQUAL(artifacts.inner.at("0xexisting").value, 42);
    BOOST_CHECK(!artifacts.inner.contains(newId));
}

BOOST_AUTO_TEST_CASE(publish_built_payload_restores_fifo_evicted_on_artifacts_throw)
{
    EngineTracker tracker;
    auto guard = tracker.lockExclusive();

    // PayloadCache::put FIFO cap is 64. Fill it, then a 65th put evicts the oldest.
    constexpr std::size_t c_maxEntries = 64;
    for (std::size_t i = 0; i < c_maxEntries; ++i)
    {
        auto id = "0x" + std::to_string(i);
        guard.putPayload(id, h256(i + 1), makeEntry(id));
    }
    BOOST_REQUIRE(guard.findPayload("0x0"));

    ThrowingArtifactsMap artifacts;
    artifacts.throwOnAssign = true;
    PayloadID newId = "0xnew";
    BOOST_CHECK_THROW(publishBuiltPayload(guard, artifacts, newId, h256(100), makeEntry(newId),
                          ArtifactNode{.value = 7}),
        std::runtime_error);

    BOOST_CHECK(!guard.findPayload(newId));
    BOOST_CHECK(!artifacts.inner.contains(newId));
    // Failed publish restores the pre-put snapshot, including the FIFO victim.
    BOOST_REQUIRE(guard.findPayload("0x0"));
    BOOST_REQUIRE(guard.findPayload("0x1"));
}

BOOST_AUTO_TEST_CASE(payload_cache_erase_removes_id_hash_and_order)
{
    PayloadCache cache;
    cache.put("0xkeep", h256(1), makeEntry("0xkeep"));
    cache.put("0xdrop", h256(2), makeEntry("0xdrop"));
    cache.erase("0xdrop");

    BOOST_REQUIRE(cache.find("0xkeep"));
    BOOST_CHECK(!cache.find("0xdrop"));
    BOOST_CHECK(!cache.payloadIdForHash(h256(2)).has_value());
    BOOST_CHECK_EQUAL(*cache.payloadIdForHash(h256(1)), "0xkeep");

    // A later put must not evict `keep` as if `drop` were still in FIFO order.
    for (std::size_t i = 0; i < 63; ++i)
    {
        auto id = "0xf" + std::to_string(i);
        cache.put(id, h256(10 + i), makeEntry(id));
    }
    BOOST_REQUIRE(cache.find("0xkeep"));
}

BOOST_AUTO_TEST_CASE(publish_built_payload_preserves_prior_generic_artifact)
{
    EngineTracker tracker;
    ThrowingPayloadArtifactsMap<RealGlobalStateStorage::ViewType> artifacts;
    GateMergeStorage storage;
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto guard = tracker.lockExclusive();

    PayloadID keepId = "0xkeep";
    auto header = blockFactory->blockHeaderFactory()->createBlockHeader();
    header->setTimestamp(424242);
    EthPayloadArtifacts<RealGlobalStateStorage::ViewType> staged{
        .view = std::make_shared<RealGlobalStateStorage::ViewType>(storage.fork()),
        .header = std::move(header),
        .receipts = {},
    };
    publishBuiltPayload(guard, artifacts, keepId, h256(1), makeEntry(keepId), std::move(staged));

    artifacts.throwOnAssign = true;
    PayloadID failingId = "0xfailing";
    BOOST_CHECK_THROW(
        publishBuiltPayload(guard, artifacts, failingId, h256(99), makeEntry(failingId),
            EthPayloadArtifacts<RealGlobalStateStorage::ViewType>{}),
        std::runtime_error);

    BOOST_REQUIRE(guard.findPayload(keepId));
    BOOST_CHECK(!guard.findPayload(failingId));
    BOOST_REQUIRE(artifacts.inner.contains(keepId));
    BOOST_CHECK_EQUAL(artifacts.inner.at(keepId).header->timestamp(), 424242);
}

BOOST_AUTO_TEST_CASE(commit_retained_payload_rolls_back_on_artifacts_clear_throw)
{
    EngineTracker tracker;
    ThrowingClearArtifactStore<RealGlobalStateStorage::ViewType> artifacts;
    auto guard = tracker.lockExclusive();
    guard.putPayload("0xkeep", h256(1), makeEntry("0xkeep"));
    GateMergeStorage storage;
    auto header = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite())
                      ->blockHeaderFactory()
                      ->createBlockHeader();
    header->setTimestamp(515151);
    artifacts.inner.emplace(
        "0xkeep", EthPayloadArtifacts<RealGlobalStateStorage::ViewType>{
                      .view = std::make_shared<RealGlobalStateStorage::ViewType>(storage.fork()),
                      .header = std::move(header),
                      .receipts = {},
                  });

    artifacts.throwOnClear = true;
    BOOST_CHECK_THROW(bcos::engine::detail::commitRetainedPayload(
                          guard, artifacts, "0xcommit", h256(2), makeEntry("0xcommit")),
        std::runtime_error);

    BOOST_REQUIRE(guard.findPayload("0xkeep"));
    BOOST_CHECK(!guard.findPayload("0xcommit"));
    BOOST_REQUIRE(artifacts.inner.contains("0xkeep"));
    BOOST_CHECK_EQUAL(artifacts.inner.at("0xkeep").header->timestamp(), 515151);
}

BOOST_AUTO_TEST_CASE(commit_merge_failure_leaves_cache_and_artifacts)
{
    GateMergeStorage storage;
    MemPoolImpl memPool;
    StubExecutor executor;
    StubScheduler scheduler;
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger = std::make_shared<bcos::test::FakeLedger>(blockFactory, 20, 10, 10);

    using Service = EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
    Service service(memPool, storage, executor, scheduler, blockFactory, ledger);

    auto forkchoice = makeForkchoiceState();
    seedForkchoiceStorage(storage, forkchoice);

    PayloadAttributes attrs = makeAttrs(1'700'000'000'000ULL);
    auto build = task::syncWait(service.updateForkchoice(forkchoice, &attrs, 3));
    BOOST_REQUIRE(build.payloadId.has_value());
    auto payload = task::syncWait(service.getPayload(*build.payloadId, 3));

    storage.throwOnMerge->store(true);
    storage.mergeGate->store(true);

    NewPayloadRequest request;
    request.executionPayload = payload->executionPayload;
    request.parentBeaconBlockRoot = attrs.parentBeaconBlockRoot;

    BOOST_CHECK_THROW(task::syncWait(service.newPayload(request, 3)), std::runtime_error);
    BOOST_CHECK_NO_THROW(task::syncWait(service.getPayload(*build.payloadId, 3)));

    storage.throwOnMerge->store(false);
    // The retryable-commit contract: the retained artifact means the durable write
    // never succeeded, so the retry lands the prewritten rows and answers the
    // idempotent VALID — a terminal-Syncing retry would strand a fully built block
    // forever (the bug the retryable-commit fix removed). Terminal SYNCING stays
    // reserved for the mid-persist-death guard (no artifact, no ledger row), which
    // 81f6576fb made visible via warnSyncingRateLimited.
    auto retryStatus = task::syncWait(service.newPayload(request, 3));
    BOOST_CHECK_EQUAL(
        static_cast<int>(retryStatus.status), static_cast<int>(PayloadValidationStatus::Valid));
}

BOOST_AUTO_TEST_CASE(commit_drains_every_queued_layer)
{
    // A residual layer from an abandoned payload must not survive a later commit:
    // MultiLayerStorage pushes to the front and merges the back, so one merge per
    // push makes any residual queued layer permanent — the newest block's state
    // would stay in memory while the service answers VALID, and would be lost on
    // restart. newPayload must drain the deque in both landing branches; this
    // test pins the invariant that the queue is EMPTY once a commit returns.
    GateMergeStorage storage;
    MemPoolImpl memPool;
    StubExecutor executor;
    StubScheduler scheduler;
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger = std::make_shared<PersistingFakeLedger>(blockFactory, 20, 10, 10);

    using Service = EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
    Service service(memPool, storage, executor, scheduler, blockFactory, ledger);

    auto forkchoice = makeForkchoiceState();
    seedForkchoiceStorage(storage, forkchoice);

    // Payload N: build, then let the commit fail mid-merge (throwOnMerge), then
    // abandon it — the CL never retries. Its view layer stays queued.
    PayloadAttributes attrsN = makeAttrs(1'700'000'000'000ULL);
    auto buildN = task::syncWait(service.updateForkchoice(forkchoice, &attrsN, 3));
    BOOST_REQUIRE(buildN.payloadId.has_value());
    auto payloadN = task::syncWait(service.getPayload(*buildN.payloadId, 3));

    storage.throwOnMerge->store(true);
    storage.mergeGate->store(true);

    NewPayloadRequest requestN;
    requestN.executionPayload = payloadN->executionPayload;
    requestN.parentBeaconBlockRoot = attrsN.parentBeaconBlockRoot;
    BOOST_CHECK_THROW(task::syncWait(service.newPayload(requestN, 3)), std::runtime_error);
    BOOST_CHECK_EQUAL(storage.queuedDepth.load(), 1);

    // Payload N+1: a fresh FCU at the same head with different attributes. The
    // commit lands N+1's prewritten rows (together with the residual layer, FIFO)
    // and then DRAINS the deque — N+1's own state layer must reach the backend,
    // not linger in memory behind a VALID answer.
    storage.throwOnMerge->store(false);
    PayloadAttributes attrsN1 = makeAttrs(1'700'000'001'000ULL);
    auto buildN1 = task::syncWait(service.updateForkchoice(forkchoice, &attrsN1, 3));
    BOOST_REQUIRE(buildN1.payloadId.has_value());
    BOOST_REQUIRE(*buildN1.payloadId != *buildN.payloadId);
    auto payloadN1 = task::syncWait(service.getPayload(*buildN1.payloadId, 3));

    NewPayloadRequest requestN1;
    requestN1.executionPayload = payloadN1->executionPayload;
    requestN1.parentBeaconBlockRoot = attrsN1.parentBeaconBlockRoot;
    auto statusN1 = task::syncWait(service.newPayload(requestN1, 3));
    BOOST_CHECK_EQUAL(
        static_cast<int>(statusN1.status), static_cast<int>(PayloadValidationStatus::Valid));
    BOOST_CHECK_MESSAGE(storage.queuedDepth.load() == 0,
        "a residual queued layer survived the commit — the newest payload's state is "
        "in-memory only and would be lost on restart (depth " +
            std::to_string(storage.queuedDepth.load()) + ")");
}

BOOST_AUTO_TEST_CASE(commit_retry_without_ledger_drains_after_failed_merge)
{
    // no-ledger path used to skip drain when the retry had nothing to
    // push (view already reset). The queued layer then survived a VALID answer.
    auto run = [](auto& service, GateMergeStorage& storage) {
        auto forkchoice = makeForkchoiceState();
        seedForkchoiceStorage(storage, forkchoice);

        PayloadAttributes attrs = makeAttrs(1'700'000'000'000ULL);
        auto build = task::syncWait(service.updateForkchoice(forkchoice, &attrs, 3));
        BOOST_REQUIRE(build.payloadId.has_value());
        auto payload = task::syncWait(service.getPayload(*build.payloadId, 3));

        storage.throwOnMerge->store(true);
        storage.mergeGate->store(true);

        NewPayloadRequest request;
        request.executionPayload = payload->executionPayload;
        request.parentBeaconBlockRoot = attrs.parentBeaconBlockRoot;
        BOOST_CHECK_THROW(task::syncWait(service.newPayload(request, 3)), std::runtime_error);
        BOOST_CHECK_EQUAL(storage.queuedDepth.load(), 1);
        BOOST_CHECK_EQUAL(storage.mergeCount.load(), 0u);

        storage.throwOnMerge->store(false);
        auto retryStatus = task::syncWait(service.newPayload(request, 3));
        BOOST_CHECK_EQUAL(
            static_cast<int>(retryStatus.status), static_cast<int>(PayloadValidationStatus::Valid));
        BOOST_CHECK_MESSAGE(storage.queuedDepth.load() == 0,
            "retry after a failed no-ledger drain must still merge; depth " +
                std::to_string(storage.queuedDepth.load()));
        BOOST_CHECK_GE(storage.mergeCount.load(), 1u);
    };

    {
        GateMergeStorage storage;
        MemPoolImpl memPool;
        StubExecutor executor;
        StubScheduler scheduler;
        auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
        using Service =
            EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
        Service service(memPool, storage, executor, scheduler, blockFactory);
        run(service, storage);
    }
    {
        GateMergeStorage storage;
        MemPoolImpl memPool;
        StubExecutor executor;
        StubScheduler scheduler;
        auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
        using Service =
            EngineServiceImpl<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
        Service service(memPool, storage, executor, scheduler, blockFactory);
        run(service, storage);
    }
}

BOOST_AUTO_TEST_CASE(duplicate_new_payload_does_not_drain_a_foreign_layer)
{
    // A duplicate newPayload whose artifact was consumed by its own successful commit owns no
    // queued state, so it must not drain the deque. MultiLayerStorage merges the OLDEST layer,
    // so draining there would land another block's in-flight state before that block's ledger
    // rows are written — and would surface that merge's error inside an unrelated duplicate.
    // commit_retry_without_ledger_drains_after_failed_merge pins the other side of the
    // predicate: a block that still owns a queued layer DOES drain.
    auto run = [](auto& service, GateMergeStorage& storage) {
        auto forkchoice = makeForkchoiceState();
        seedForkchoiceStorage(storage, forkchoice);
        storage.mergeGate->store(true);

        // M: built and committed successfully; its artifact is consumed.
        PayloadAttributes attrsM = makeAttrs(1'700'000'000'000ULL);
        auto buildM = task::syncWait(service.updateForkchoice(forkchoice, &attrsM, 3));
        BOOST_REQUIRE(buildM.payloadId.has_value());
        auto payloadM = task::syncWait(service.getPayload(*buildM.payloadId, 3));
        NewPayloadRequest requestM;
        requestM.executionPayload = payloadM->executionPayload;
        requestM.parentBeaconBlockRoot = attrsM.parentBeaconBlockRoot;
        auto statusM = task::syncWait(service.newPayload(requestM, 3));
        BOOST_CHECK_EQUAL(
            static_cast<int>(statusM.status), static_cast<int>(PayloadValidationStatus::Valid));
        BOOST_CHECK_EQUAL(storage.queuedDepth.load(), 0);

        // N builds on the newly finalized M rather than reusing M's parent context.
        forkchoice.headBlockHash = requestM.executionPayload.blockHash;
        PayloadAttributes attrsN = makeAttrs(1'700'000'001'000ULL);
        auto buildN = task::syncWait(service.updateForkchoice(forkchoice, &attrsN, 3));
        BOOST_REQUIRE(buildN.payloadId.has_value());
        auto payloadN = task::syncWait(service.getPayload(*buildN.payloadId, 3));
        NewPayloadRequest requestN;
        requestN.executionPayload = payloadN->executionPayload;
        requestN.parentBeaconBlockRoot = attrsN.parentBeaconBlockRoot;
        storage.throwOnMerge->store(true);
        BOOST_CHECK_THROW(task::syncWait(service.newPayload(requestN, 3)), std::runtime_error);
        storage.throwOnMerge->store(false);
        BOOST_CHECK_EQUAL(storage.queuedDepth.load(), 1);

        // The duplicate of M owns nothing: N's queued layer must survive untouched.
        auto dupStatus = task::syncWait(service.newPayload(requestM, 3));
        BOOST_CHECK_EQUAL(
            static_cast<int>(dupStatus.status), static_cast<int>(PayloadValidationStatus::Valid));
        BOOST_CHECK_MESSAGE(storage.queuedDepth.load() == 1,
            "a no-op duplicate drained another block's queued layer (depth " +
                std::to_string(storage.queuedDepth.load()) + ")");
    };

    {
        GateMergeStorage storage;
        MemPoolImpl memPool;
        StubExecutor executor;
        StubScheduler scheduler;
        auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
        auto ledger = std::make_shared<PersistingFakeLedger>(blockFactory, 20, 10, 10);
        using Service =
            EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
        Service service(memPool, storage, executor, scheduler, blockFactory, ledger);
        run(service, storage);
    }
    {
        GateMergeStorage storage;
        MemPoolImpl memPool;
        StubExecutor executor;
        StubScheduler scheduler;
        auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
        auto ledger = std::make_shared<PersistingFakeLedger>(blockFactory, 20, 10, 10);
        using Service =
            EngineServiceImpl<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
        Service service(memPool, storage, executor, scheduler, blockFactory, ledger);
        run(service, storage);
    }
}

BOOST_AUTO_TEST_CASE(commit_retry_valid_when_ledger_row_exists)
{
    GateMergeStorage storage;
    MemPoolImpl memPool;
    StubExecutor executor;
    StubScheduler scheduler;
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger = std::make_shared<PersistingFakeLedger>(blockFactory, 20, 10, 10);

    using Service = EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
    Service service(memPool, storage, executor, scheduler, blockFactory, ledger);

    auto forkchoice = makeForkchoiceState();
    seedForkchoiceStorage(storage, forkchoice);

    PayloadAttributes attrs = makeAttrs(1'700'000'001'000ULL);
    auto build = task::syncWait(service.updateForkchoice(forkchoice, &attrs, 3));
    BOOST_REQUIRE(build.payloadId.has_value());
    auto payload = task::syncWait(service.getPayload(*build.payloadId, 3));

    storage.mergeGate->store(true);

    NewPayloadRequest request;
    request.executionPayload = payload->executionPayload;
    request.parentBeaconBlockRoot = attrs.parentBeaconBlockRoot;

    auto firstStatus = task::syncWait(service.newPayload(request, 3));
    BOOST_CHECK_EQUAL(
        static_cast<int>(firstStatus.status), static_cast<int>(PayloadValidationStatus::Valid));

    // The commit path's own persist — the prewrite the ledger stub lands through the
    // merge — must have written the row the fail-closed guard reads. A hand-written
    // row proves nothing about the service.
    BOOST_CHECK_EQUAL(ledger->prewriteCount.load(), 1u);
    BOOST_CHECK_EQUAL(storage.mergeCount.load(), 1u);
    auto checkView = storage.fork();
    auto persistedNumber = task::syncWait(bcos::ledger::getBlockNumber(
        checkView, request.executionPayload.blockHash, bcos::ledger::fromStorage));
    BOOST_REQUIRE_MESSAGE(persistedNumber.has_value(),
        "the commit path's own persist must write the SYS_HASH_2_NUMBER row");
    BOOST_CHECK_EQUAL(*persistedNumber, request.executionPayload.blockNumber);

    // The retry is a pure no-op VALID: artifacts consumed on success, the ledger row
    // proves the persist — no second prewrite and no second merge (no double commit).
    auto retryStatus = task::syncWait(service.newPayload(request, 3));
    BOOST_CHECK_EQUAL(
        static_cast<int>(retryStatus.status), static_cast<int>(PayloadValidationStatus::Valid));
    BOOST_CHECK_EQUAL(ledger->prewriteCount.load(), 1u);
    BOOST_CHECK_EQUAL(storage.mergeCount.load(), 1u);
}

BOOST_AUTO_TEST_CASE(commit_releases_exclusive_guard_during_merge)
{
    GateMergeStorage legacyStorage;
    GateMergeStorage newStorage;
    MemPoolImpl legacyMemPool;
    MemPoolImpl newMemPool;
    StubExecutor legacyExecutor;
    StubExecutor newExecutor;
    StubScheduler legacyScheduler;
    StubScheduler newScheduler;
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());

    using LegacyService =
        EngineServiceImpl<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
    using NewService = EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;

    LegacyService legacy(
        legacyMemPool, legacyStorage, legacyExecutor, legacyScheduler, blockFactory);
    NewService fresh(newMemPool, newStorage, newExecutor, newScheduler, blockFactory);

    auto forkchoice = makeForkchoiceState();
    seedForkchoiceStorage(legacyStorage, forkchoice);
    seedForkchoiceStorage(newStorage, forkchoice);

    PayloadAttributes attrs = makeAttrs(1'700'000'001'000ULL);
    auto legacyBuild = task::syncWait(legacy.updateForkchoice(forkchoice, &attrs, 3));
    auto newBuild = task::syncWait(fresh.updateForkchoice(forkchoice, &attrs, 3));
    BOOST_REQUIRE(legacyBuild.payloadId.has_value());
    BOOST_REQUIRE(newBuild.payloadId.has_value());

    auto legacyPayload = task::syncWait(legacy.getPayload(*legacyBuild.payloadId, 3));
    auto newPayload = task::syncWait(fresh.getPayload(*newBuild.payloadId, 3));

    NewPayloadRequest legacyRequest;
    legacyRequest.executionPayload = legacyPayload->executionPayload;
    legacyRequest.parentBeaconBlockRoot = attrs.parentBeaconBlockRoot;
    NewPayloadRequest newRequest;
    newRequest.executionPayload = newPayload->executionPayload;
    newRequest.parentBeaconBlockRoot = attrs.parentBeaconBlockRoot;

    legacyStorage.mergeGate->store(false, std::memory_order_release);
    newStorage.mergeGate->store(false, std::memory_order_release);

    std::atomic<bool> legacyProbeFinished{false};
    std::atomic<bool> newProbeFinished{false};
    bool mergeStarted = false;
    bool probesFinishedDuringMerge = false;

    std::thread legacyThread([&] {
        try
        {
            task::syncWait(legacy.newPayload(legacyRequest, 3));
        }
        catch (...)
        {}
    });
    std::thread newThread([&] {
        try
        {
            task::syncWait(fresh.newPayload(newRequest, 3));
        }
        catch (...)
        {}
    });

    mergeStarted = waitUntil(std::chrono::seconds(3), [&] {
        return legacyStorage.mergeStarted->load(std::memory_order_acquire) &&
               newStorage.mergeStarted->load(std::memory_order_acquire);
    });

    std::thread legacyProbe;
    std::thread newProbe;
    if (mergeStarted)
    {
        legacyProbe = std::thread([&] {
            task::syncWait(legacy.getPayload(*legacyBuild.payloadId, 3));
            legacyProbeFinished.store(true, std::memory_order_release);
        });
        newProbe = std::thread([&] {
            task::syncWait(fresh.getPayload(*newBuild.payloadId, 3));
            newProbeFinished.store(true, std::memory_order_release);
        });

        CommitCleanup cleanup{
            .threads = {&legacyThread, &newThread, &legacyProbe, &newProbe},
            .gates = {legacyStorage.mergeGate, newStorage.mergeGate},
        };

        // Both paths release the tracker lock before gated merge, so getPayload proceeds.
        probesFinishedDuringMerge = waitUntil(std::chrono::seconds(3), [&] {
            return legacyProbeFinished.load(std::memory_order_acquire) &&
                   newProbeFinished.load(std::memory_order_acquire);
        });
    }
    else
    {
        CommitCleanup cleanup{
            .threads = {&legacyThread, &newThread},
            .gates = {legacyStorage.mergeGate, newStorage.mergeGate},
        };
    }

    BOOST_CHECK(mergeStarted);
    BOOST_CHECK(probesFinishedDuringMerge);
}

BOOST_AUTO_TEST_CASE(commit_releases_exclusive_guard_during_prewrite)
{
    GateMergeStorage storage;
    MemPoolImpl memPool;
    StubExecutor executor;
    StubScheduler scheduler;
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger = std::make_shared<GatedFakeLedger>(blockFactory, 20, 10, 10);

    using Service = EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
    Service service(memPool, storage, executor, scheduler, blockFactory, ledger);

    auto forkchoice = makeForkchoiceState();
    seedForkchoiceStorage(storage, forkchoice);

    PayloadAttributes attrs = makeAttrs(1'700'000'002'000ULL);
    auto build = task::syncWait(service.updateForkchoice(forkchoice, &attrs, 3));
    BOOST_REQUIRE(build.payloadId.has_value());
    auto payload = task::syncWait(service.getPayload(*build.payloadId, 3));

    NewPayloadRequest request;
    request.executionPayload = payload->executionPayload;
    request.parentBeaconBlockRoot = attrs.parentBeaconBlockRoot;

    storage.mergeGate->store(false, std::memory_order_release);

    std::atomic<bool> probeFinished{false};
    bool prewriteStarted = false;
    bool probeFinishedDuringPrewrite = false;

    std::thread commitThread([&] {
        try
        {
            task::syncWait(service.newPayload(request, 3));
        }
        catch (...)
        {}
    });

    prewriteStarted = waitUntil(std::chrono::seconds(3),
        [&] { return ledger->prewriteStarted.load(std::memory_order_acquire); });

    std::thread probeThread;
    if (prewriteStarted)
    {
        probeThread = std::thread([&] {
            task::syncWait(service.getPayload(*build.payloadId, 3));
            probeFinished.store(true, std::memory_order_release);
        });

        CommitCleanup cleanup{
            .threads = {&commitThread, &probeThread},
            .gates = {ledger->prewriteGate, storage.mergeGate},
        };

        // newPayload no longer holds exclusive across prewrite; getPayload must proceed.
        probeFinishedDuringPrewrite = waitUntil(
            std::chrono::seconds(3), [&] { return probeFinished.load(std::memory_order_acquire); });
    }
    else
    {
        CommitCleanup cleanup{
            .threads = {&commitThread},
            .gates = {ledger->prewriteGate, storage.mergeGate},
        };
    }

    BOOST_CHECK(prewriteStarted);
    BOOST_CHECK(probeFinishedDuringPrewrite);
}

BOOST_AUTO_TEST_CASE(gate_merge_storage_push_view_gate_blocks_until_opened)
{
    // pushViewGate / pushViewStarted must be driven, not dead fixture fields.
    GateMergeStorage storage;
    storage.pushViewGate->store(false);
    std::atomic<bool> finished{false};
    std::thread pusher([&] {
        storage.pushView(storage.fork());
        finished.store(true, std::memory_order_release);
    });
    while (!storage.pushViewStarted->load(std::memory_order_acquire))
    {
        std::this_thread::yield();
    }
    BOOST_CHECK(!finished.load(std::memory_order_acquire));
    storage.pushViewGate->store(true, std::memory_order_release);
    pusher.join();
    BOOST_CHECK(finished.load(std::memory_order_acquire));
}

BOOST_AUTO_TEST_CASE(engine_tracker_bounded_put_fifo_evicts_oldest)
{
    EngineTracker tracker;
    auto guard = tracker.lockExclusive();
    std::vector<PayloadID> ids;
    for (std::uint64_t i = 0; i < 65; ++i)
    {
        PayloadID id = "0xbounded" + std::to_string(i);
        ids.push_back(id);
        guard.putPayload(id, h256(i + 1), makeEntry(id));
    }
    BOOST_CHECK(!guard.findPayload(ids.front()));
    BOOST_REQUIRE(guard.findPayload(ids[1]));
    BOOST_REQUIRE(guard.findPayload(ids.back()));
}

// The Eth lane bypasses MultiVersionScheduler's publishing wrapper, so the engine itself must
// leave the admission holder carrying the POST-commit configuration: TxValidator reads chainId
// and features from that holder and nowhere else, and a holder left on the boot snapshot would
// admit every later transaction against stale values. Sibling of
// OpLedgerConfigRepublishTest's cases, which pin the OP lane's notifier.
BOOST_AUTO_TEST_CASE(commit_publishes_the_post_commit_configuration_into_the_holder)
{
    GateMergeStorage storage;
    MemPoolImpl memPool;
    StubExecutor executor;
    StubScheduler scheduler;
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger = std::make_shared<PersistingFakeLedger>(blockFactory, 20, 10, 10);
    ledger->setSystemConfig(bcos::ledger::SYSTEM_KEY_WEB3_CHAIN_ID, "1234");
    bcos::ledger::Features features;
    features.set(bcos::ledger::Features::Flag::feature_sharding);
    ledger->setFeatures(features);

    auto ledgerConfigState = std::make_shared<bcos::ledger::LedgerConfigState>();
    // The boot snapshot, before the engine's first commit: no chain id, no features.
    ledgerConfigState->set(std::make_shared<const bcos::ledger::LedgerConfig>());

    using Service = EthEngineService<MemPoolImpl, GateMergeStorage, StubExecutor, StubScheduler>;
    Service service(memPool, storage, executor, scheduler, blockFactory, ledger,
        static_cast<std::uint32_t>(ApiVersion::V3), nullptr, ledgerConfigState);

    auto forkchoice = makeForkchoiceState();
    seedForkchoiceStorage(storage, forkchoice);

    PayloadAttributes attrs = makeAttrs(1'700'000'001'000ULL);
    auto build = task::syncWait(service.updateForkchoice(forkchoice, &attrs, 3));
    BOOST_REQUIRE(build.payloadId.has_value());
    auto payload = task::syncWait(service.getPayload(*build.payloadId, 3));

    storage.mergeGate->store(true);

    NewPayloadRequest request;
    request.executionPayload = payload->executionPayload;
    request.parentBeaconBlockRoot = attrs.parentBeaconBlockRoot;

    auto status = task::syncWait(service.newPayload(request, 3));
    BOOST_REQUIRE_EQUAL(
        static_cast<int>(status.status), static_cast<int>(PayloadValidationStatus::Valid));

    auto published = ledgerConfigState->get();
    BOOST_REQUIRE_MESSAGE(published->chainId().has_value(),
        "the engine must republish the ledger's chain id after a commit: admission fails every "
        "EIP-155 transaction closed while the holder carries the boot snapshot");
    BOOST_CHECK(published->features().get(bcos::ledger::Features::Flag::feature_sharding));
    BOOST_CHECK_EQUAL(published->blockNumber(), ledger->blockNumber());
}

BOOST_AUTO_TEST_SUITE_END()

}  // namespace eth_tx_test
