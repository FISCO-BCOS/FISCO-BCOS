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
 * @file TestVersionedMultiLayerStorageForkChain.cpp
 * @brief VersionedMultiLayerStorage::viewAt — versioned tree-node views
 */

#include "StorageTreeTestUtils.h"
#include "TrivialCheckpointStorage.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/storage2/VersionedMultiLayerStorage.h"
#include "bcos-framework/testutils/faker/FakeBlock.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-rlp-protocol/EthBlockHeader.h"
#include "bcos-task/Wait.h"
#include "bcos-transaction-scheduler/StorageChainViews.h"
#include <boost/test/unit_test.hpp>
#include <cstdint>
#include <memory>
#include <optional>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace std::string_view_literals;

struct PublicationFailureNodeId
{
    uint64_t value = 0;
    bool operator==(PublicationFailureNodeId const&) const = default;
};

inline std::ostream& operator<<(std::ostream& out, PublicationFailureNodeId const& id)
{
    return out << id.value;
}

struct PublicationHashState
{
    static inline int failAt = 0;
    static inline int calls = 0;

    static void arm(int call) noexcept
    {
        calls = 0;
        failAt = call;
    }
    static void disarm() noexcept { failAt = 0; }
};

namespace std
{
template <>
struct hash<PublicationFailureNodeId>
{
    size_t operator()(PublicationFailureNodeId const& id) const
    {
        auto const call = ++PublicationHashState::calls;
        if (PublicationHashState::failAt > 0 && call == PublicationHashState::failAt)
        {
            throw std::runtime_error("injected finalization preparation failure");
        }
        return std::hash<uint64_t>{}(id.value);
    }
};
}  // namespace std

namespace
{
class VersionedForkChainFixture
{
public:
    using MutableStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    using BackendStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::CONCURRENT),
        std::hash<StateKey>>;
    using CheckpointBackend = TrivialCheckpointStorage<StateKey, StateValue, BackendStorage>;
    using MLS = VersionedMultiLayerStorage<MutableStorage, void, CheckpointBackend>;

    VersionedForkChainFixture()
      : checkpointBackend(backendStorage), multiLayerStorage(checkpointBackend)
    {}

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
    protocol::BlockFactory::Ptr blockFactory =
        bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
};

struct FailingBackendStorage : VersionedForkChainFixture::BackendStorage
{
    using Base = VersionedForkChainFixture::BackendStorage;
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

class VersionedFailingFinalizeFixture
{
public:
    using MutableStorage = VersionedForkChainFixture::MutableStorage;
    using BackendStorage = FailingBackendStorage;
    using CheckpointBackend = TrivialCheckpointStorage<StateKey, StateValue, BackendStorage>;
    using MLS = VersionedMultiLayerStorage<MutableStorage, void, CheckpointBackend>;

    VersionedFailingFinalizeFixture()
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

struct ArmingBackendStorage : VersionedForkChainFixture::BackendStorage
{
    using Base = VersionedForkChainFixture::BackendStorage;
    using Base::Base;

    template <class... FromStorages>
    task::Task<void> merge(FromStorages&... fromStorages)
    {
        ++mergeCalls;
        co_await Base::merge(fromStorages...);
    }

    int mergeCalls = 0;
};

class VersionedPreparationFixture
{
public:
    using MutableStorage = VersionedForkChainFixture::MutableStorage;
    using BackendStorage = ArmingBackendStorage;
    using CheckpointBackend =
        TrivialCheckpointStorage<StateKey, StateValue, BackendStorage, PublicationFailureNodeId>;
    using MLS = VersionedMultiLayerStorage<MutableStorage, void, CheckpointBackend>;

    VersionedPreparationFixture()
      : checkpointBackend(backendStorage), multiLayerStorage(checkpointBackend)
    {}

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

task::Task<h256> writeEthHeader(VersionedForkChainFixture::BackendStorage& storage,
    protocol::BlockFactory& blockFactory, protocol::BlockNumber number,
    bcos::crypto::HashType const& parentHash)
{
    protocol::EthBlockHeaderData ethHeader;
    ethHeader.number = number;
    ethHeader.timestamp = 1600000000 + number;
    ethHeader.parentInfo = {number - 1, parentHash};
    ethHeader.uncleHash = protocol::c_emptyOmmersHash;
    ethHeader.stateRoot = h256(1);
    ethHeader.txsRoot = h256(1);
    ethHeader.receiptsRoot = h256(1);
    ethHeader.gasLimit = 30000000;
    ethHeader.baseFee = bcos::u256(1);
    ethHeader.withdrawalsHash = h256(1);

    bcos::bytes rlp;
    bcos::codec::rlp::encode(rlp, ethHeader);
    auto header = blockFactory.blockHeaderFactory()->createBlockHeader();
    protocol::EthBlockHeader::toTarsHeader(header, bcos::bytesConstRef(rlp.data(), rlp.size()));
    bcos::bytes encoded;
    header->encode(encoded);
    storage::Entry entry;
    entry.set(std::move(encoded));
    co_await storage2::writeOne(storage,
        StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(number)}, std::move(entry));
    co_return protocol::ethHeaderHash(ethHeader);
}
}  // namespace

BOOST_FIXTURE_TEST_SUITE(TestVersionedMultiLayerStorageForkChain, VersionedForkChainFixture)

// layers = [B1, B2] (oldest first): the newest layer wins on a shared key, an older layer
// is read through where the newer one is silent, and the backend sits under both.
BOOST_AUTO_TEST_CASE(layerOrderNewestWins)
{
    auto const finalized = h256(10);
    auto const ordered = h256(11);
    auto const reversed = h256(12);
    auto const withNull = h256(13);
    multiLayerStorage.initializeFinalized(finalized);
    {
        auto seed = multiLayerStorage.finalizedView();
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
        bcos::test::finalizeTreeLayer(multiLayerStorage, seed);
    }
    auto const backendTip = multiLayerStorage.finalizedTip();
    auto b1 = layerWith("k"sv, "b1"sv);
    auto b2 = layerWith("k"sv, "b2"sv);
    auto b1Only = layerWith("x"sv, "b1x"sv);

    multiLayerStorage.attach(ordered, backendTip, {b1Only, b1, b2});
    auto view = multiLayerStorage.viewAt(ordered).value();
    BOOST_CHECK_EQUAL(readRow(view, "k"sv).value_or("<none>"), "b2");
    BOOST_CHECK_EQUAL(readRow(view, "x"sv).value_or("<none>"), "b1x");
    BOOST_CHECK_EQUAL(readRow(view, "b"sv).value_or("<none>"), "backend-only");

    multiLayerStorage.attach(reversed, backendTip, {b2, b1});
    auto reversedView = multiLayerStorage.viewAt(reversed).value();
    BOOST_CHECK_EQUAL(readRow(reversedView, "k"sv).value_or("<none>"), "b1");

    multiLayerStorage.attach(withNull, backendTip, {b1, nullptr, b2});
    auto nullView = multiLayerStorage.viewAt(withNull).value();
    BOOST_CHECK_EQUAL(readRow(nullView, "k"sv).value_or("<none>"), "b2");
}

BOOST_AUTO_TEST_CASE(siblingLayersStayIsolated)
{
    auto const finalized = h256(20);
    auto const parentId = h256(21);
    auto const a = h256(22);
    auto const b = h256(23);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(parentId, finalized, {layerWith("p"sv, "parent"sv)});
    multiLayerStorage.attach(a, parentId, {layerWith("s"sv, "a"sv)});
    multiLayerStorage.attach(b, parentId, {layerWith("s"sv, "b"sv)});

    auto viewA = multiLayerStorage.viewAt(a).value();
    auto viewB = multiLayerStorage.viewAt(b).value();
    BOOST_CHECK_EQUAL(readRow(viewA, "s"sv).value_or("<none>"), "a");
    BOOST_CHECK_EQUAL(readRow(viewB, "s"sv).value_or("<none>"), "b");
    BOOST_CHECK_EQUAL(readRow(viewA, "p"sv).value_or("<none>"), "parent");
    BOOST_CHECK_EQUAL(readRow(viewB, "p"sv).value_or("<none>"), "parent");

    auto committed = multiLayerStorage.finalizedView();
    BOOST_CHECK(!readRow(committed, "s"sv).has_value());
    BOOST_CHECK(!readRow(committed, "p"sv).has_value());

    auto viewC = multiLayerStorage.viewAt(a).value();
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

    auto retired = multiLayerStorage.viewAt(b).value();
    BOOST_CHECK_EQUAL(readRow(retired, "b-only").value(), "drop");
    BOOST_REQUIRE(multiLayerStorage.layersAt(b).has_value());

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

BOOST_AUTO_TEST_CASE(treeDiscardKeepsExistingViewsUsable)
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
    auto discarded = multiLayerStorage.discardBranch(b);
    BOOST_REQUIRE_EQUAL(discarded.size(), 1U);
    BOOST_CHECK_EQUAL(discarded.front(), b);
    BOOST_CHECK(!multiLayerStorage.viewAt(b).has_value());

    auto execution = multiLayerStorage.forkMutable(a);
    auto descendant = multiLayerStorage.viewAt(a2).value();
    discarded = multiLayerStorage.discardBranch(a);
    BOOST_CHECK_EQUAL(discarded.size(), 2U);
    BOOST_CHECK(!multiLayerStorage.viewAt(a).has_value());
    BOOST_CHECK_EQUAL(readRow(execution.view, "a").value(), "1");
    BOOST_CHECK_EQUAL(readRow(descendant, "a").value(), "1");
    BOOST_CHECK_EQUAL(readRow(descendant, "a2").value(), "1");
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

BOOST_AUTO_TEST_CASE(treeAppendLayerRejectsStaleExecutionParent)
{
    auto const finalized = h256(170);
    auto const a = h256(171);
    auto const b = h256(172);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(a, finalized, {layerWith("shared", "state")});

    auto execution = multiLayerStorage.forkMutable(a);
    multiLayerStorage.appendLayer(a, layerWith("shared", "finalized-metadata"));
    BOOST_CHECK_THROW(
        multiLayerStorage.attach(b, a, {layerWith("b", "1")}, execution.parentGeneration),
        StaleStorageParentError);
    BOOST_CHECK(!multiLayerStorage.contains(b));
}

BOOST_AUTO_TEST_CASE(treeFinalizeKeepsBranchesPrunedAtDifferentDepths)
{
    auto const finalized = h256(180);
    auto const a = h256(181);
    auto const a2 = h256(182);
    auto const b = h256(183);
    auto const c = h256(184);
    task::syncWait(
        storage2::writeOne(backendStorage, StateKey{"t"sv, "base"sv}, storage::Entry{"base"}));
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(a, finalized, {layerWith("base", "a"), layerWith("a-only", "a")});
    multiLayerStorage.attach(a2, a, {layerWith("a2-only", "a2")});
    multiLayerStorage.attach(b, finalized, {layerWith("b-only", "b")});
    multiLayerStorage.attach(c, a, {layerWith("c-only", "c")});

    auto report = task::syncWait(multiLayerStorage.finalizeUpTo(a2));
    BOOST_REQUIRE_EQUAL(report.pruned.size(), 2U);
    BOOST_CHECK_EQUAL(report.pruned[0], b);
    BOOST_CHECK_EQUAL(report.pruned[1], c);
    BOOST_REQUIRE(multiLayerStorage.layersAt(b).has_value());
    BOOST_REQUIRE(multiLayerStorage.layersAt(c).has_value());

    auto retiredB = multiLayerStorage.viewAt(b).value();
    auto retiredC = multiLayerStorage.viewAt(c).value();
    BOOST_CHECK_EQUAL(readRow(retiredB, "base").value_or("<none>"), "base");
    BOOST_CHECK_EQUAL(readRow(retiredB, "b-only").value_or("<none>"), "b");
    BOOST_CHECK_EQUAL(readRow(retiredC, "base").value_or("<none>"), "a");
    BOOST_CHECK_EQUAL(readRow(retiredC, "a-only").value_or("<none>"), "a");
    BOOST_CHECK_EQUAL(readRow(retiredC, "c-only").value_or("<none>"), "c");
    BOOST_CHECK(!multiLayerStorage.viewAt(a).has_value());
}

BOOST_AUTO_TEST_CASE(treeDiscardBranchRemovesInternalChildIndexes)
{
    auto const finalized = h256(190);
    auto const a = h256(191);
    auto const b = h256(192);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(a, finalized, {layerWith("a", "1")});
    multiLayerStorage.attach(b, a, {layerWith("b", "1")});

    auto discarded = multiLayerStorage.discardBranch(a);
    BOOST_REQUIRE_EQUAL(discarded.size(), 2U);
    multiLayerStorage.attach(a, finalized, {layerWith("a", "reattached")});
    BOOST_CHECK_NO_THROW(multiLayerStorage.discardLeaf(a));
    BOOST_CHECK(!multiLayerStorage.contains(a));
}

BOOST_AUTO_TEST_CASE(treeFinalizeHoldsTargetById)
{
    using MLS = VersionedForkChainFixture::MLS;
    static_assert(std::is_same_v<decltype(&MLS::finalizeUpTo),
        task::Task<MLS::FinalizationReport> (MLS::*)(MLS::NodeId)>);

    auto const finalized = h256(200);
    auto const target = h256(201);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(target, finalized, {layerWith("target", "landed")});

    // Task is lazy: the temporary argument dies when this statement ends, while the finalization
    // runs later. The coroutine frame must own the target.
    auto pending = multiLayerStorage.finalizeUpTo(h256(201));
    BOOST_CHECK_EQUAL(multiLayerStorage.finalizedTip(), finalized);

    auto report = task::syncWait(std::move(pending));
    BOOST_REQUIRE_EQUAL(report.finalized.size(), 1U);
    BOOST_CHECK_EQUAL(report.finalized.front(), target);
    BOOST_CHECK_EQUAL(report.finalizedTip, target);
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "target").value(), "landed");
}

BOOST_AUTO_TEST_CASE(treeFinalizationPreparationFailureDoesNotWrite)
{
    PublicationFailureNodeId const finalized{1};
    PublicationFailureNodeId const target{2};
    StateKey const key{"t"sv, "prep"sv};

    // Inject a failure into each NodeId hash call that precedes the durable merge. Any failure
    // must leave the segment unwritten, the tip in place, and the generation unchanged. A
    // post-merge publication lookup would make mergeCalls() != 0 and fail this test.
    for (int failAt = 1; failAt < 1024; ++failAt)
    {
        VersionedPreparationFixture fixture;
        fixture.multiLayerStorage.initializeFinalized(finalized);
        auto layer = std::make_shared<VersionedPreparationFixture::MutableStorage>();
        task::syncWait(storage2::writeOne(*layer, key, storage::Entry{"prepared"}));
        fixture.multiLayerStorage.attach(target, finalized, {layer});
        auto const generation = fixture.multiLayerStorage.generation();

        PublicationHashState::arm(failAt);
        try
        {
            auto report = task::syncWait(fixture.multiLayerStorage.finalizeUpTo(target));
            PublicationHashState::disarm();
            BOOST_CHECK_EQUAL(fixture.backendStorage.mergeCalls, 1);
            BOOST_CHECK_EQUAL(report.finalizedTip, target);
            auto committed = fixture.readRow(fixture.multiLayerStorage.latestBackend(), "prep");
            BOOST_REQUIRE(committed.has_value());
            BOOST_CHECK_EQUAL(committed.value(), "prepared");
            return;
        }
        catch (std::runtime_error const&)
        {
            PublicationHashState::disarm();
            BOOST_CHECK_EQUAL(fixture.backendStorage.mergeCalls, 0);
            BOOST_CHECK_EQUAL(fixture.multiLayerStorage.finalizedTip(), finalized);
            BOOST_CHECK(fixture.multiLayerStorage.contains(target));
            BOOST_CHECK_EQUAL(fixture.multiLayerStorage.generation(), generation);
            auto committed = fixture.multiLayerStorage.finalizedView();
            BOOST_CHECK(!fixture.readRow(committed, "prep").has_value());
            BOOST_CHECK(
                !fixture.readRow(fixture.multiLayerStorage.latestBackend(), "prep").has_value());
        }
    }
    BOOST_FAIL("no successful finalization iteration");
}

BOOST_FIXTURE_TEST_CASE(treeFailedFinalizeKeepsTreeForRetry, VersionedFailingFinalizeFixture)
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

BOOST_FIXTURE_TEST_CASE(treeFinalizeResumesAfterSuccessfulPrefix, VersionedFailingFinalizeFixture)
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


using TreeTestLayerPtr = std::shared_ptr<VersionedForkChainFixture::MutableStorage>;

BOOST_AUTO_TEST_CASE(treeBootstrapOnlyInitializesOnce)
{
    auto const root = h256(700);
    auto const other = h256(701);
    auto const first = multiLayerStorage.tryInitializeFinalized(root);
    BOOST_REQUIRE(first.has_value());
    BOOST_CHECK(!multiLayerStorage.tryInitializeFinalized(other).has_value());
    BOOST_CHECK_NO_THROW(multiLayerStorage.initializeFinalized(root));
    BOOST_CHECK_THROW(multiLayerStorage.initializeFinalized(other), StorageTreeInitializedError);
    BOOST_CHECK_EQUAL(multiLayerStorage.finalizedTip(), root);

    VersionedForkChainFixture fresh;
    fresh.multiLayerStorage.attach(h256(702), fresh.multiLayerStorage.finalizedTip(), {});
    BOOST_CHECK_THROW(
        fresh.multiLayerStorage.tryInitializeFinalized(root), StorageTreeInitializedError);
    BOOST_CHECK(fresh.multiLayerStorage.finalizedTip() != root);
}

BOOST_AUTO_TEST_CASE(treeAttachFailureRollsBackBothIndexesAndRetries)
{
    bool attachedWithoutFailure = false;
    for (int failAt = 1; failAt < 1024 && !attachedWithoutFailure; ++failAt)
    {
        VersionedPreparationFixture fixture;
        PublicationFailureNodeId const root{900};
        PublicationFailureNodeId const parent{901};
        PublicationFailureNodeId const target{902};
        fixture.multiLayerStorage.initializeFinalized(root);
        fixture.multiLayerStorage.attach(parent, root, {});

        PublicationHashState::arm(failAt);
        try
        {
            fixture.multiLayerStorage.attach(target, parent, {});
            PublicationHashState::disarm();
            attachedWithoutFailure = true;
        }
        catch (std::runtime_error const&)
        {
            PublicationHashState::disarm();
            BOOST_CHECK(!fixture.multiLayerStorage.contains(target));
            BOOST_CHECK(!fixture.multiLayerStorage.layersAt(target).has_value());
            BOOST_CHECK_THROW(
                fixture.multiLayerStorage.pathTo(target), InvalidStorageFinalizationError);
            BOOST_REQUIRE(fixture.multiLayerStorage.contains(parent));

            BOOST_CHECK_NO_THROW(fixture.multiLayerStorage.attach(target, parent, {}));
            auto discarded = fixture.multiLayerStorage.discardBranch(parent);
            BOOST_CHECK_EQUAL(discarded.size(), 2U);

            fixture.multiLayerStorage.attach(parent, root, {});
            fixture.multiLayerStorage.attach(target, parent, {});
            auto report = task::syncWait(fixture.multiLayerStorage.finalizeUpTo(target));
            BOOST_CHECK_EQUAL(report.finalizedTip, target);
        }
    }
    BOOST_CHECK(attachedWithoutFailure);
}

BOOST_AUTO_TEST_CASE(treeHooksFinalizeMergesExtraLayersAndKeepsAllPrunedBranches)
{
    auto const root = h256(500);
    auto const a = h256(501);
    auto const a2 = h256(502);
    auto const b = h256(503);
    auto const c = h256(504);
    multiLayerStorage.initializeFinalized(root);
    multiLayerStorage.attach(a, root, {layerWith("ka", "a")});
    multiLayerStorage.attach(a2, a, {layerWith("ka2", "a2")});
    multiLayerStorage.attach(b, root, {layerWith("kb", "b")});
    multiLayerStorage.attach(c, a, {layerWith("kc", "c")});

    auto extraLayer = layerWith("extraA", "extra");
    std::vector<h256> prepared;
    std::vector<h256> doneIds;
    std::vector<h256> doneTips;
    prepared.reserve(4);
    doneIds.reserve(4);
    doneTips.reserve(4);
    auto prepare = [&](h256 const& id) -> task::Task<std::vector<TreeTestLayerPtr>> {
        prepared.push_back(id);
        if (id == a)
        {
            co_return std::vector<TreeTestLayerPtr>{extraLayer};
        }
        co_return std::vector<TreeTestLayerPtr>{};
    };
    auto done = [&](h256 const& id, std::vector<h256> const&) noexcept {
        doneIds.push_back(id);
        doneTips.push_back(multiLayerStorage.finalizedTip());
    };

    auto report = task::syncWait(multiLayerStorage.finalizeUpToWithHooks(a2, prepare, done));
    BOOST_REQUIRE_EQUAL(report.finalized.size(), 2U);
    BOOST_REQUIRE_EQUAL(doneIds.size(), 2U);
    BOOST_CHECK(doneIds[0] == a);
    BOOST_CHECK(doneIds[1] == a2);
    BOOST_CHECK(doneTips[0] == a);
    BOOST_CHECK(doneTips[1] == a2);
    BOOST_CHECK(prepared.size() == 2U);

    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "ka").value_or("<none>"), "a");
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "ka2").value_or("<none>"), "a2");
    BOOST_CHECK_EQUAL(
        readRow(multiLayerStorage.latestBackend(), "extraA").value_or("<none>"), "extra");
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "kb").has_value());
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "kc").has_value());

    // Both branches pruned along the path stay readable through one retirement window.
    BOOST_REQUIRE(multiLayerStorage.viewAt(b).has_value());
    BOOST_REQUIRE(multiLayerStorage.viewAt(c).has_value());
    BOOST_CHECK(!multiLayerStorage.activeViewSnapshot(b).has_value());
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 0U);
}

BOOST_AUTO_TEST_CASE(treeHooksDoneMatchesCheckedConstOverload)
{
    struct DoneOverloads
    {
        int* calls;
        void operator()(h256 const&, std::vector<h256>&) { BOOST_FAIL("non-const overload"); }
        void operator()(h256 const&, std::vector<h256> const&) noexcept { ++*calls; }
    };

    auto const root = h256(510);
    auto const target = h256(511);
    multiLayerStorage.initializeFinalized(root);
    multiLayerStorage.attach(target, root, {});
    auto prepare = [&](h256 const&) -> task::Task<std::vector<TreeTestLayerPtr>> {
        co_return std::vector<TreeTestLayerPtr>{};
    };
    int calls = 0;
    auto done = DoneOverloads{&calls};
    auto report = task::syncWait(multiLayerStorage.finalizeUpToWithHooks(target, prepare, done));
    BOOST_CHECK_EQUAL(report.finalizedTip, target);
    BOOST_CHECK_EQUAL(calls, 1);
}

BOOST_FIXTURE_TEST_CASE(treeHookExtrasStayOffTreeOnFailure, VersionedFailingFinalizeFixture)
{
    auto const finalized = h256(170);
    auto const target = h256(171);
    multiLayerStorage.initializeFinalized(finalized);
    multiLayerStorage.attach(target, finalized, {layerWith("base", "base")});
    auto extra = layerWith("prune", "pruned");

    int prepareCalls = 0;
    int doneCalls = 0;
    auto prepare = [&](h256 const&) -> task::Task<std::vector<TreeTestLayerPtr>> {
        ++prepareCalls;
        co_return std::vector<TreeTestLayerPtr>{extra};
    };
    auto done = [&](h256 const&, std::vector<h256> const&) noexcept { ++doneCalls; };

    backendStorage.failOnMergeCall = 1;
    BOOST_CHECK_THROW(
        task::syncWait(multiLayerStorage.finalizeUpToWithHooks(target, prepare, done)),
        std::runtime_error);
    BOOST_CHECK_EQUAL(doneCalls, 0);
    BOOST_CHECK_EQUAL(multiLayerStorage.finalizedTip(), finalized);
    BOOST_REQUIRE(multiLayerStorage.contains(target));
    auto attached = multiLayerStorage.layersAt(target);
    BOOST_REQUIRE(attached.has_value());
    BOOST_CHECK_EQUAL(attached->size(), 1U);
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "prune").has_value());
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "base").has_value());

    auto retried = task::syncWait(multiLayerStorage.finalizeUpToWithHooks(target, prepare, done));
    BOOST_REQUIRE_EQUAL(retried.finalized.size(), 1U);
    BOOST_CHECK_EQUAL(prepareCalls, 2);
    BOOST_CHECK_EQUAL(doneCalls, 1);
    BOOST_CHECK_EQUAL(
        readRow(multiLayerStorage.latestBackend(), "base").value_or("<none>"), "base");
    BOOST_CHECK_EQUAL(
        readRow(multiLayerStorage.latestBackend(), "prune").value_or("<none>"), "pruned");
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 0U);
}

BOOST_AUTO_TEST_CASE(treeRollbackFinalizedPublishesRootAndRejectsStale)
{
    auto const root = h256(810);
    auto const target = h256(809);
    multiLayerStorage.initializeFinalized(root);
    auto stale = multiLayerStorage.finalizedViewSnapshot();
    BOOST_REQUIRE(stale.has_value());

    auto candidate = h256(812);
    multiLayerStorage.attach(candidate, root, {layerWith("cand", "1")});
    auto batch = layerWith("rollback", "landed");
    BOOST_CHECK_THROW(task::syncWait(multiLayerStorage.rollbackFinalized(
                          *batch, target, stale->root, stale->generation)),
        StorageTreeInitializedError);
    BOOST_CHECK_EQUAL(multiLayerStorage.discardBranch(candidate).size(), 1U);

    // discardBranch bumped the generation, so the earlier snapshot can no longer roll back.
    BOOST_CHECK_THROW(task::syncWait(multiLayerStorage.rollbackFinalized(
                          *batch, target, stale->root, stale->generation)),
        StaleStorageParentError);
    BOOST_CHECK(!readRow(multiLayerStorage.latestBackend(), "rollback").has_value());

    auto current = multiLayerStorage.finalizedViewSnapshot();
    BOOST_REQUIRE(current.has_value());
    auto op =
        multiLayerStorage.rollbackFinalized(*batch, target, current->root, current->generation);
    task::syncWait(std::move(op));
    BOOST_CHECK_EQUAL(multiLayerStorage.finalizedTip(), target);
    BOOST_CHECK_EQUAL(readRow(multiLayerStorage.latestBackend(), "rollback").value(), "landed");
    auto after = multiLayerStorage.finalizedViewSnapshot();
    BOOST_REQUIRE(after.has_value());
    BOOST_CHECK(after->root == target);
}

BOOST_AUTO_TEST_CASE(treeBootstrapRejectsSurvivingCanonicalSuccessor)
{
    auto const root = task::syncWait(writeEthHeader(backendStorage, *blockFactory, 0, h256{}));
    auto const successor = task::syncWait(writeEthHeader(backendStorage, *blockFactory, 1, root));
    auto writeHash = [&](protocol::BlockNumber number, h256 const& hash) {
        storage::Entry hashEntry;
        hashEntry.set(hash.asBytes());
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_NUMBER_2_HASH, std::to_string(number)}, std::move(hashEntry)));
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_HASH_2_NUMBER,
                std::string_view(reinterpret_cast<char const*>(hash.data()), hash.size())},
            storage::Entry{std::to_string(number)}));
    };
    task::syncWait(storage2::writeOne(backendStorage,
        StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER}, storage::Entry{"0"}));
    writeHash(0, root);
    writeHash(1, successor);

    auto preSnap = multiLayerStorage.finalizedViewSnapshot();
    BOOST_REQUIRE(preSnap.has_value());
    BOOST_CHECK(!task::syncWait(
        scheduler_v1::viewAtParentSnapshot(multiLayerStorage, *blockFactory, root, 0)));
    auto postSnap = multiLayerStorage.finalizedViewSnapshot();
    BOOST_REQUIRE(postSnap.has_value());
    BOOST_CHECK(!postSnap->rootInitialized);
    BOOST_CHECK_EQUAL(postSnap->generation, preSnap->generation);

    task::syncWait(
        storage2::removeOne(backendStorage, StateKey{ledger::SYS_NUMBER_2_HASH, std::string("1")}));
    BOOST_CHECK(!task::syncWait(
        scheduler_v1::viewAtParentSnapshot(multiLayerStorage, *blockFactory, root, 0)));
    postSnap = multiLayerStorage.finalizedViewSnapshot();
    BOOST_REQUIRE(postSnap.has_value());
    BOOST_CHECK(!postSnap->rootInitialized);
    BOOST_CHECK_EQUAL(postSnap->generation, preSnap->generation);

    task::syncWait(storage2::removeOne(
        backendStorage, StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::string("1")}));
    auto parent = task::syncWait(
        scheduler_v1::viewAtParentSnapshot(multiLayerStorage, *blockFactory, root, 0));
    BOOST_REQUIRE(parent.has_value());
    BOOST_CHECK(parent->rootInitialized);
    BOOST_CHECK(parent->root == root);
}

BOOST_AUTO_TEST_CASE(treeActiveParentLookupExcludesRetiredBranches)
{
    auto const root = h256(770);
    auto const a = h256(771);
    auto const b = h256(773);
    multiLayerStorage.initializeFinalized(root);
    auto layerA = layerWith("shared", "a");
    task::syncWait(storage2::writeOne(*layerA,
        StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER}, storage::Entry{"1"}));
    multiLayerStorage.attach(a, root, {layerA});
    multiLayerStorage.attach(b, root, {layerWith("shared", "b")});

    auto parent =
        task::syncWait(scheduler_v1::viewAtParentSnapshot(multiLayerStorage, *blockFactory, a, 1));
    BOOST_REQUIRE(parent.has_value());
    BOOST_CHECK_EQUAL(readRow(parent->view, "shared").value(), "a");
    // Active view current_number mismatch with supplied parent height is also rejected.
    BOOST_CHECK(
        !task::syncWait(scheduler_v1::viewAtParentSnapshot(multiLayerStorage, *blockFactory, a, 2))
            .has_value());

    task::syncWait(multiLayerStorage.finalizeUpTo(b));
    BOOST_CHECK(multiLayerStorage.viewAt(a).has_value());
    BOOST_CHECK(!multiLayerStorage.activeViewSnapshot(a).has_value());
    BOOST_CHECK(
        !task::syncWait(scheduler_v1::viewAtParentSnapshot(multiLayerStorage, *blockFactory, a, 1))
            .has_value());
}

BOOST_AUTO_TEST_SUITE_END()
