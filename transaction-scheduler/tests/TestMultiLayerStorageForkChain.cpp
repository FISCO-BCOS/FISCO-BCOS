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
 * @file TestMultiLayerStorageForkChain.cpp
 * @brief MultiLayerStorage::forkChain — explicit ancestor-chain views (unfinalized window)
 */

#include "TrivialCheckpointStorage.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-task/Wait.h"
#include <boost/test/unit_test.hpp>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace std::string_view_literals;

namespace
{
class ForkChainFixture
{
public:
    using MutableStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    using BackendStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::CONCURRENT),
        std::hash<StateKey>>;
    using CheckpointBackend = TrivialCheckpointStorage<StateKey, StateValue, BackendStorage>;
    using MLS = MultiLayerStorage<MutableStorage, void, CheckpointBackend>;

    ForkChainFixture() : checkpointBackend(backendStorage), multiLayerStorage(checkpointBackend) {}

    /// A layer holding exactly one row: key -> value.
    std::shared_ptr<MutableStorage> layerWith(std::string_view key, std::string_view value)
    {
        auto layer = std::make_shared<MutableStorage>();
        storage::Entry entry;
        entry.set(std::string(value));
        task::syncWait(storage2::writeOne(*layer, StateKey{"t"sv, key}, std::move(entry)));
        return layer;
    }

    std::optional<std::string> readRow(auto& view, std::string_view key)
    {
        auto entry = task::syncWait(storage2::readOne(view, StateKeyView{"t"sv, key}));
        if (!entry)
        {
            return std::nullopt;
        }
        return std::string(entry->get());
    }

    BackendStorage backendStorage;
    CheckpointBackend checkpointBackend;
    MLS multiLayerStorage;
};

struct FailingBackendStorage : ForkChainFixture::BackendStorage
{
    using Base = ForkChainFixture::BackendStorage;
    using Base::Base;

    template <class... FromStorages>
    task::Task<void> merge(FromStorages&... fromStorages)
    {
        ++mergeCalls;
        if (mergeCalls == failOnMergeCall)
        {
            BOOST_THROW_EXCEPTION(std::runtime_error("injected finalized merge failure"));
        }
        co_await Base::merge(fromStorages...);
    }

    int mergeCalls = 0;
    int failOnMergeCall = 0;
};

class FailingFinalizeFixture
{
public:
    using MutableStorage = ForkChainFixture::MutableStorage;
    using BackendStorage = FailingBackendStorage;
    using CheckpointBackend = TrivialCheckpointStorage<StateKey, StateValue, BackendStorage>;
    using MLS = MultiLayerStorage<MutableStorage, void, CheckpointBackend>;

    FailingFinalizeFixture()
      : checkpointBackend(backendStorage), multiLayerStorage(checkpointBackend)
    {}

    std::shared_ptr<MutableStorage> layerWith(std::string_view key, std::string_view value)
    {
        auto layer = std::make_shared<MutableStorage>();
        storage::Entry entry;
        entry.set(std::string(value));
        task::syncWait(storage2::writeOne(*layer, StateKey{"t"sv, key}, std::move(entry)));
        return layer;
    }

    std::optional<std::string> readRow(auto& view, std::string_view key)
    {
        auto entry = task::syncWait(storage2::readOne(view, StateKeyView{"t"sv, key}));
        if (!entry)
        {
            return std::nullopt;
        }
        return std::string(entry->get());
    }

    BackendStorage backendStorage;
    CheckpointBackend checkpointBackend;
    MLS multiLayerStorage;
};
}  // namespace

BOOST_FIXTURE_TEST_SUITE(TestMultiLayerStorageForkChain, ForkChainFixture)

// layers = [B1, B2] (oldest first): the newest layer wins on a shared key, an older layer
// is read through where the newer one is silent, and the backend sits under both.
BOOST_AUTO_TEST_CASE(layerOrderNewestWins)
{
    {
        auto seed = multiLayerStorage.fork();
        seed.newMutable();
        storage::Entry entry;
        entry.set(std::string("backend"));
        task::syncWait(storage2::writeOne(seed, StateKey{"t"sv, "k"sv}, std::move(entry)));
        storage::Entry only;
        only.set(std::string("backend-only"));
        task::syncWait(storage2::writeOne(seed, StateKey{"t"sv, "b"sv}, std::move(only)));
        storage::Entry shadowed;
        shadowed.set(std::string("backend-x"));
        task::syncWait(storage2::writeOne(seed, StateKey{"t"sv, "x"sv}, std::move(shadowed)));
        task::syncWait(multiLayerStorage.mergeView(std::move(seed)));
    }
    auto b1 = layerWith("k"sv, "b1"sv);
    auto b2 = layerWith("k"sv, "b2"sv);
    auto b1Only = layerWith("x"sv, "b1x"sv);

    auto view = multiLayerStorage.forkChain({b1Only, b1, b2});
    BOOST_CHECK_EQUAL(readRow(view, "k"sv).value_or("<none>"), "b2");
    BOOST_CHECK_EQUAL(readRow(view, "x"sv).value_or("<none>"), "b1x");
    BOOST_CHECK_EQUAL(readRow(view, "b"sv).value_or("<none>"), "backend-only");

    // Reversed order flips the winner: the caller owns the ordering.
    auto reversed = multiLayerStorage.forkChain({b2, b1});
    BOOST_CHECK_EQUAL(readRow(reversed, "k"sv).value_or("<none>"), "b1");

    // A null entry is skipped rather than dereferenced.
    auto withNull = multiLayerStorage.forkChain({b1, nullptr, b2});
    BOOST_CHECK_EQUAL(readRow(withNull, "k"sv).value_or("<none>"), "b2");
}

// Two sibling chains over the same parent: each chain's view sees its own layer and the
// shared parent, never the sibling's writes. The anonymous deque (pushView) is ignored.
BOOST_AUTO_TEST_CASE(siblingLayerInvisibleAndDequeIgnored)
{
    auto parent = layerWith("p"sv, "parent"sv);
    auto siblingA = layerWith("s"sv, "a"sv);
    auto siblingB = layerWith("s"sv, "b"sv);

    // Something queued on the anonymous deque must not leak into forkChain views.
    {
        auto queued = multiLayerStorage.fork();
        queued.newMutable();
        storage::Entry entry;
        entry.set(std::string("queued"));
        task::syncWait(storage2::writeOne(queued, StateKey{"t"sv, "q"sv}, std::move(entry)));
        multiLayerStorage.pushView(std::move(queued));
    }

    auto viewA = multiLayerStorage.forkChain({parent, siblingA});
    auto viewB = multiLayerStorage.forkChain({parent, siblingB});
    BOOST_CHECK_EQUAL(readRow(viewA, "s"sv).value_or("<none>"), "a");
    BOOST_CHECK_EQUAL(readRow(viewB, "s"sv).value_or("<none>"), "b");
    BOOST_CHECK_EQUAL(readRow(viewA, "p"sv).value_or("<none>"), "parent");
    BOOST_CHECK_EQUAL(readRow(viewB, "p"sv).value_or("<none>"), "parent");
    BOOST_CHECK(!readRow(viewA, "q"sv).has_value());
    BOOST_CHECK(!readRow(viewB, "q"sv).has_value());
    // fork() still sees the deque — forkChain is a different plane, not a replacement.
    auto plain = multiLayerStorage.fork();
    BOOST_CHECK_EQUAL(readRow(plain, "q"sv).value_or("<none>"), "queued");
    multiLayerStorage.popFrontStorage();

    // An empty chain is the committed plane.
    auto committed = multiLayerStorage.forkChain({});
    BOOST_CHECK(!readRow(committed, "s"sv).has_value());
    BOOST_CHECK(!readRow(committed, "p"sv).has_value());

    // Writes on top of a chain view land in its own mutable, not in the chain's layers.
    auto viewC = multiLayerStorage.forkChain({parent, siblingA});
    viewC.newMutable();
    storage::Entry entry;
    entry.set(std::string("c"));
    task::syncWait(storage2::writeOne(viewC, StateKey{"t"sv, "s"sv}, std::move(entry)));
    BOOST_CHECK_EQUAL(readRow(viewC, "s"sv).value_or("<none>"), "c");
    BOOST_CHECK_EQUAL(readRow(viewA, "s"sv).value_or("<none>"), "a");
}

BOOST_AUTO_TEST_CASE(treeSiblingViewsStayIsolated)
{
    auto const finalized = h256(100);
    auto const a = h256(101);
    auto const a2 = h256(102);
    auto const b = h256(103);
    multiLayerStorage.initializeFinalized(finalized);

    multiLayerStorage.attach(a, finalized, {layerWith("shared", "a")});
    multiLayerStorage.attach(a2, a, {layerWith("shared", "a2"), layerWith("a2-only", "yes")});
    multiLayerStorage.attach(b, finalized, {layerWith("shared", "b")});

    auto viewA = multiLayerStorage.viewAt(a).value();
    auto viewA2 = multiLayerStorage.viewAt(a2).value();
    auto viewB = multiLayerStorage.viewAt(b).value();
    BOOST_CHECK_EQUAL(readRow(viewA, "shared").value(), "a");
    BOOST_CHECK_EQUAL(readRow(viewA2, "shared").value(), "a2");
    BOOST_CHECK_EQUAL(readRow(viewA2, "a2-only").value(), "yes");
    BOOST_CHECK_EQUAL(readRow(viewB, "shared").value(), "b");
    BOOST_CHECK(!readRow(viewB, "a2-only").has_value());

    auto finalizedView = multiLayerStorage.finalizedView();
    BOOST_CHECK(!readRow(finalizedView, "shared").has_value());
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "shared").has_value());

    multiLayerStorage.attach(a, finalized, {layerWith("shared", "a")});
    BOOST_CHECK_THROW(
        multiLayerStorage.attach(a, a2, {layerWith("shared", "other")}), StorageNodeConflictError);
}

BOOST_AUTO_TEST_CASE(treeFinalizeUsesExactPathAndPrunesLosers)
{
    auto const finalized = h256(110);
    auto const a = h256(111);
    auto const a2 = h256(112);
    auto const a3 = h256(113);
    auto const b = h256(114);
    multiLayerStorage.initializeFinalized(finalized);

    multiLayerStorage.attach(a, finalized, {layerWith("shared", "a")});
    multiLayerStorage.attach(a2, a, {layerWith("shared", "a2"), layerWith("a2-only", "yes")});
    multiLayerStorage.attach(a3, a2, {layerWith("a3-only", "retained")});
    multiLayerStorage.attach(b, finalized, {layerWith("shared", "b"), layerWith("b-only", "drop")});

    auto report = task::syncWait(multiLayerStorage.finalizeUpTo(a2));
    BOOST_REQUIRE_EQUAL(report.finalized.size(), 2U);
    BOOST_CHECK_EQUAL(report.finalized[0], a);
    BOOST_CHECK_EQUAL(report.finalized[1], a2);
    BOOST_CHECK_EQUAL(report.finalizedTip, a2);
    BOOST_REQUIRE_EQUAL(report.pruned.size(), 1U);
    BOOST_CHECK_EQUAL(report.pruned.front(), b);

    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "shared").value(), "a2");
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "a2-only").value(), "yes");
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "b-only").has_value());
    BOOST_CHECK(!multiLayerStorage.contains(a));
    BOOST_CHECK(!multiLayerStorage.contains(b));
    BOOST_CHECK(multiLayerStorage.contains(a2));
    BOOST_CHECK(multiLayerStorage.contains(a3));

    auto descendant = multiLayerStorage.viewAt(a3).value();
    BOOST_CHECK_EQUAL(readRow(descendant, "shared").value(), "a2");
    BOOST_CHECK_EQUAL(readRow(descendant, "a3-only").value(), "retained");
}

BOOST_AUTO_TEST_CASE(treeNodeLayersKeepTheirOrderOnReadAndFinalize)
{
    auto const finalized = h256(120);
    auto const a = h256(121);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(
        a, finalized, {layerWith("shared", "state"), layerWith("shared", "ledger")});

    auto view = multiLayerStorage.viewAt(a).value();
    BOOST_CHECK_EQUAL(readRow(view, "shared").value(), "ledger");
    task::syncWait(multiLayerStorage.finalizeUpTo(a));
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "shared").value(), "ledger");
}

BOOST_AUTO_TEST_CASE(treeAppendLayerAffectsOnlyNewViews)
{
    auto const finalized = h256(125);
    auto const a = h256(126);
    auto const a2 = h256(127);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(a, finalized, {layerWith("shared", "state")});
    multiLayerStorage.attach(a2, a, {layerWith("a2", "child")});
    auto const path = multiLayerStorage.pathTo(a2);
    BOOST_REQUIRE_EQUAL(path.size(), 2U);
    BOOST_CHECK_EQUAL(path[0], a);
    BOOST_CHECK_EQUAL(path[1], a2);

    auto before = multiLayerStorage.viewAt(a).value();
    multiLayerStorage.appendLayer(a, layerWith("shared", "finalized-metadata"));
    BOOST_CHECK_EQUAL(readRow(before, "shared").value(), "state");
    auto after = multiLayerStorage.viewAt(a).value();
    BOOST_CHECK_EQUAL(readRow(after, "shared").value(), "finalized-metadata");
    task::syncWait(multiLayerStorage.finalizeUpTo(a));
    BOOST_CHECK_EQUAL(
        readRow(multiLayerStorage.latestBackend(), "shared").value(), "finalized-metadata");
}

BOOST_AUTO_TEST_CASE(treeDiscardHonoursPins)
{
    auto const finalized = h256(130);
    auto const a = h256(131);
    auto const a2 = h256(132);
    auto const b = h256(133);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(a, finalized, {layerWith("a", "1")});
    multiLayerStorage.attach(a2, a, {layerWith("a2", "1")});
    multiLayerStorage.attach(b, finalized, {layerWith("b", "1")});

    BOOST_CHECK_THROW(multiLayerStorage.discardLeaf(a), StorageNodeConflictError);
    auto lease = multiLayerStorage.pin(b);
    BOOST_CHECK_THROW(multiLayerStorage.discardBranch(b), PinnedStorageNodeError);
    lease.reset();
    auto discarded = multiLayerStorage.discardBranch(b);
    BOOST_REQUIRE_EQUAL(discarded.size(), 1U);
    BOOST_CHECK_EQUAL(discarded.front(), b);
    BOOST_CHECK(!multiLayerStorage.viewAt(b).has_value());

    auto execution = multiLayerStorage.forkMutable(a);
    BOOST_CHECK_THROW(multiLayerStorage.discardBranch(a), PinnedStorageNodeError);
    execution.lease.reset();
    execution.view = multiLayerStorage.viewAt(a).value();
    discarded = multiLayerStorage.discardBranch(a);
    BOOST_CHECK_EQUAL(discarded.size(), 2U);
}

BOOST_AUTO_TEST_CASE(treeRejectsStaleExecutionParent)
{
    auto const finalized = h256(140);
    auto const a = h256(141);
    auto const b = h256(142);
    multiLayerStorage.initializeFinalized(finalized);
    auto execution = multiLayerStorage.forkMutable(finalized);

    multiLayerStorage.attach(a, finalized, {layerWith("a", "1")});
    task::syncWait(multiLayerStorage.finalizeUpTo(a));
    BOOST_CHECK_THROW(
        multiLayerStorage.attach(b, finalized, {layerWith("b", "1")}, execution.parentGeneration),
        StaleStorageParentError);
    BOOST_CHECK(!multiLayerStorage.contains(b));
}

BOOST_FIXTURE_TEST_CASE(treeFailedFinalizeKeepsTreeForRetry, FailingFinalizeFixture)
{
    auto const finalized = h256(150);
    auto const a = h256(151);
    auto const b = h256(152);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(a, finalized, {layerWith("a", "landed")});
    multiLayerStorage.attach(b, finalized, {layerWith("b", "cached")});
    backendStorage.failOnMergeCall = 1;

    BOOST_CHECK_THROW(task::syncWait(multiLayerStorage.finalizeUpTo(a)), std::runtime_error);
    BOOST_CHECK_EQUAL(multiLayerStorage.finalizedTip(), finalized);
    BOOST_CHECK(multiLayerStorage.contains(a));
    BOOST_CHECK(multiLayerStorage.contains(b));
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "a").has_value());

    auto report = task::syncWait(multiLayerStorage.finalizeUpTo(a));
    BOOST_REQUIRE_EQUAL(report.finalized.size(), 1U);
    BOOST_CHECK_EQUAL(report.finalized.front(), a);
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "a").value(), "landed");
    BOOST_CHECK(!multiLayerStorage.contains(b));
}

BOOST_FIXTURE_TEST_CASE(treeFinalizeResumesAfterSuccessfulPrefix, FailingFinalizeFixture)
{
    auto const finalized = h256(160);
    auto const a = h256(161);
    auto const a2 = h256(162);
    auto const b = h256(163);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(a, finalized, {layerWith("shared", "a")});
    multiLayerStorage.attach(a2, a, {layerWith("shared", "a2")});
    multiLayerStorage.attach(b, finalized, {layerWith("shared", "b")});
    backendStorage.failOnMergeCall = 2;

    BOOST_CHECK_THROW(task::syncWait(multiLayerStorage.finalizeUpTo(a2)), std::runtime_error);
    BOOST_CHECK_EQUAL(multiLayerStorage.finalizedTip(), a);
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "shared").value(), "a");
    BOOST_CHECK(multiLayerStorage.contains(a));
    BOOST_CHECK(multiLayerStorage.contains(a2));
    BOOST_CHECK(!multiLayerStorage.contains(b));

    auto report = task::syncWait(multiLayerStorage.finalizeUpTo(a2));
    BOOST_REQUIRE_EQUAL(report.finalized.size(), 1U);
    BOOST_CHECK_EQUAL(report.finalized.front(), a2);
    BOOST_CHECK_EQUAL(report.finalizedTip, a2);
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "shared").value(), "a2");
    BOOST_CHECK(!multiLayerStorage.contains(b));
}

BOOST_AUTO_TEST_SUITE_END()
