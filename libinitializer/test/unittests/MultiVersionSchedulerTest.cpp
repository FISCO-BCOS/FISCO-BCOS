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
 * @file MultiVersionSchedulerTest.cpp
 * @brief Slot selection of MultiVersionScheduler with an unwired OP slot.
 */
#include "libinitializer/MultiVersionScheduler.h"
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-framework/ledger/AccountTableName.h>
#include <bcos-framework/testutils/ScopedNodeAddressTableMode.h>
#include <bcos-tars-protocol/protocol/BlockHeaderFactoryImpl.h>
#include <boost/test/unit_test.hpp>
#include <array>
#include <memory>

using namespace bcos;
using namespace bcos::scheduler_v1;

namespace
{
/// Records which forwarded call reached this slot.
class RecordingScheduler : public bcos::scheduler::SchedulerInterface
{
public:
    explicit RecordingScheduler(int tag) : m_tag(tag) {}

    int m_tag;
    int m_callAtBlockCount = 0;
    int m_adoptCount = 0;
    int m_stopCount = 0;

    void executeBlock(bcos::protocol::Block::Ptr, bool,
        std::function<void(bcos::Error::Ptr, bcos::protocol::BlockHeader::Ptr, bool)>) override
    {}
    void commitBlock(bcos::protocol::BlockHeader::Ptr,
        std::function<void(bcos::Error::Ptr, bcos::ledger::LedgerConfig::Ptr)>) override
    {}
    void status(std::function<void(Error::Ptr, bcos::protocol::Session::ConstPtr)>) override {}
    void call(protocol::Transaction::Ptr,
        std::function<void(Error::Ptr, protocol::TransactionReceipt::Ptr)>) override
    {}
    void callAtBlock(protocol::Transaction::Ptr, protocol::BlockNumber,
        std::function<void(Error::Ptr, protocol::TransactionReceipt::Ptr)>) override
    {
        ++m_callAtBlockCount;
    }
    void adoptProbeAsPending(bcos::protocol::Block::Ptr,
        std::function<void(bcos::Error::Ptr, bcos::protocol::BlockHeader::Ptr, bool)>) override
    {
        ++m_adoptCount;
    }
    std::optional<UnfinalizedBlock> unfinalizedBlock(bcos::crypto::HashType const&) const override
    {
        ++m_windowLookupCount;
        return UnfinalizedBlock{.number = 42, .hash = {}, .parentHash = {}, .header = nullptr};
    }
    bcos::protocol::BlockHeader::ConstPtr unfinalizedAnnouncedHeader(
        bcos::crypto::HashType const&) const override
    {
        ++m_announcedHeaderCount;
        return m_announcedHeader;
    }
    void finalizeUpTo(
        bcos::crypto::HashType const&, std::function<void(Error::Ptr)> callback) override
    {
        ++m_finalizeCount;
        callback(nullptr);
    }
    mutable int m_windowLookupCount = 0;
    mutable int m_announcedHeaderCount = 0;
    int m_finalizeCount = 0;
    bcos::protocol::BlockHeader::ConstPtr m_announcedHeader;
    void stop() override { ++m_stopCount; }
    void reset(std::function<void(Error::Ptr)>) override {}
    void getCode(std::string_view, std::function<void(Error::Ptr, bcos::bytes)>) override {}
    void getABI(std::string_view, std::function<void(Error::Ptr, std::string)>) override {}
    task::Task<std::optional<bcos::storage::Entry>> getPendingStorageAt(
        std::string_view, std::string_view, bcos::protocol::BlockNumber) override
    {
        co_return std::nullopt;
    }
    void preExecuteBlock(bcos::protocol::Block::Ptr, bool, std::function<void(Error::Ptr)>) override
    {}
};

struct Fixture
{
    std::array<std::shared_ptr<RecordingScheduler>, 4> slots{
        std::make_shared<RecordingScheduler>(0), std::make_shared<RecordingScheduler>(1),
        std::make_shared<RecordingScheduler>(2), std::make_shared<RecordingScheduler>(3)};

    /// @param wireOpSlot false leaves slot 3 null, the shape of a non-OP node.
    std::shared_ptr<MultiVersionScheduler> make(bool wireOpSlot)
    {
        return std::make_shared<MultiVersionScheduler>(
            std::to_array<bcos::scheduler::SchedulerInterface::Ptr>({slots[0], slots[1], slots[2],
                wireOpSlot ? bcos::scheduler::SchedulerInterface::Ptr(slots[3]) : nullptr}),
            std::make_shared<ledger::LedgerConfigState>());
    }
};
}  // namespace

BOOST_FIXTURE_TEST_SUITE(MultiVersionSchedulerTest, Fixture)

// From 3.18.0 a governance tx naming executor_version=3 is refused by SystemConfigPrecompiled
// (OP mode is a genesis property), so this path is the second line of defence: it still has to
// hold for a build that did not wire an in-range slot and for replay of a pre-3.18.0 block that
// already wrote such a value. It must not throw -- the runtime callers catch-and-log and would
// then stop advancing the chain.
BOOST_AUTO_TEST_CASE(setVersionKeepsCurrentIndexOnUnwiredSlot)
{
    auto scheduler = make(false);
    scheduler->setVersion(ETHEREUM_EXECUTOR_VERSION, {});
    BOOST_CHECK_NO_THROW(scheduler->setVersion(OPSTACK_EXECUTOR_VERSION, {}));

    scheduler->callAtBlock(nullptr, 0, {});
    BOOST_CHECK_EQUAL(slots[2]->m_callAtBlockCount, 1);
    BOOST_CHECK_EQUAL(slots[3]->m_callAtBlockCount, 0);
}

BOOST_AUTO_TEST_CASE(setVersionSelectsWiredOpSlot)
{
    auto scheduler = make(true);
    scheduler->setVersion(OPSTACK_EXECUTOR_VERSION, {});

    scheduler->callAtBlock(nullptr, 0, {});
    BOOST_CHECK_EQUAL(slots[3]->m_callAtBlockCount, 1);
}

// The Eth/OP lanes are mode-aware (account::ethLaneAccountTableName), so switching INTO
// them is honoured on a Binary-layout node exactly as on a Hex node — executor selection
// stays a pure function of the on-chain config, identical on both sides of a
// mixed-encoding network.
BOOST_AUTO_TEST_CASE(setVersionSwitchesToEthOpLanesInBinaryMode)
{
    namespace account = ledger::account;
    {
        bcos::test::ScopedNodeAddressTableMode const modeGuard(account::AddressTableMode::Binary);
        auto scheduler = make(true);
        BOOST_CHECK_NO_THROW(scheduler->setVersion(ETHEREUM_EXECUTOR_VERSION, {}));
        scheduler->callAtBlock(nullptr, 0, {});
        BOOST_CHECK_EQUAL(slots[2]->m_callAtBlockCount, 1);

        BOOST_CHECK_NO_THROW(scheduler->setVersion(OPSTACK_EXECUTOR_VERSION, {}));
        scheduler->callAtBlock(nullptr, 0, {});
        BOOST_CHECK_EQUAL(slots[3]->m_callAtBlockCount, 1);
    }

    // Hex mode: the same switch proceeds.
    bcos::test::ScopedNodeAddressTableMode const modeGuard(account::AddressTableMode::Hex);
    Fixture hexFixture;
    auto scheduler = hexFixture.make(true);
    scheduler->setVersion(ETHEREUM_EXECUTOR_VERSION, {});
    scheduler->callAtBlock(nullptr, 0, {});
    BOOST_CHECK_EQUAL(hexFixture.slots[2]->m_callAtBlockCount, 1);
}

// Slot 0 (the legacy bcos-executor) is hex-only, so on a Binary-layout node setVersion(0)
// is refused at runtime: it must NOT throw (the runtime callers are commit callbacks that
// catch-and-log a throw and would then stop advancing the chain) and must keep the current
// index — the boot-time refusal lives in resolveNodeAddressTableMode instead.
BOOST_AUTO_TEST_CASE(setVersionKeepsCurrentIndexOnLane0InBinaryMode)
{
    namespace account = ledger::account;
    bcos::test::ScopedNodeAddressTableMode const modeGuard(account::AddressTableMode::Binary);
    auto scheduler = make(true);
    scheduler->setVersion(ETHEREUM_EXECUTOR_VERSION, {});
    BOOST_CHECK_NO_THROW(scheduler->setVersion(0, {}));

    scheduler->callAtBlock(nullptr, 0, {});
    BOOST_CHECK_EQUAL(slots[2]->m_callAtBlockCount, 1);
    BOOST_CHECK_EQUAL(slots[0]->m_callAtBlockCount, 0);
}

// On a Hex-layout node the same switch selects slot 0 as before.
BOOST_AUTO_TEST_CASE(setVersionSelectsLane0InHexMode)
{
    namespace account = ledger::account;
    bcos::test::ScopedNodeAddressTableMode const modeGuard(account::AddressTableMode::Hex);
    auto scheduler = make(true);
    BOOST_CHECK_NO_THROW(scheduler->setVersion(0, {}));

    scheduler->callAtBlock(nullptr, 0, {});
    BOOST_CHECK_EQUAL(slots[0]->m_callAtBlockCount, 1);
}

// Above the array: saturate down to the newest NON-NULL slot, not to the empty one.
BOOST_AUTO_TEST_CASE(setVersionSaturatesToNewestWiredSlot)
{
    auto unwired = make(false);
    unwired->setVersion(99, {});
    unwired->callAtBlock(nullptr, 0, {});
    BOOST_CHECK_EQUAL(slots[2]->m_callAtBlockCount, 1);

    Fixture other;
    auto wired = other.make(true);
    wired->setVersion(99, {});
    wired->callAtBlock(nullptr, 0, {});
    BOOST_CHECK_EQUAL(other.slots[3]->m_callAtBlockCount, 1);
}

BOOST_AUTO_TEST_CASE(schedulerAccessorThrowsOnUnwiredSlot)
{
    auto scheduler = make(false);
    BOOST_CHECK_THROW(scheduler->scheduler(OPSTACK_EXECUTOR_VERSION), ExecutorVersionNotSupported);
    BOOST_CHECK_THROW(scheduler->scheduler(-1), ExecutorVersionNotSupported);
    BOOST_CHECK_THROW(scheduler->scheduler(99), ExecutorVersionNotSupported);
    BOOST_CHECK_NO_THROW(scheduler->scheduler(ETHEREUM_EXECUTOR_VERSION));
}

// Without the forwarders these would hit SchedulerInterface's defaults (call / executeBlock)
// instead of the selected scheduler's own implementation.
BOOST_AUTO_TEST_CASE(callAtBlockAndAdoptProbeReachSelectedScheduler)
{
    auto scheduler = make(true);
    scheduler->setVersion(OPSTACK_EXECUTOR_VERSION, {});

    scheduler->callAtBlock(nullptr, 7, {});
    scheduler->adoptProbeAsPending(nullptr, {});
    BOOST_CHECK_EQUAL(slots[3]->m_callAtBlockCount, 1);
    BOOST_CHECK_EQUAL(slots[3]->m_adoptCount, 1);
    BOOST_CHECK_EQUAL(slots[2]->m_callAtBlockCount, 0);
    BOOST_CHECK_EQUAL(slots[2]->m_adoptCount, 0);

    // Unfinalized-window hooks: without the forwarders the defaults answer nullopt / nullptr /
    // error and the OP engine would never see OpScheduler's window through this wrapper.
    auto cryptoSuite = std::make_shared<bcos::crypto::CryptoSuite>(
        std::make_shared<bcos::crypto::Keccak256>(), nullptr, nullptr);
    auto headerFactory = std::make_shared<bcostars::protocol::BlockHeaderFactoryImpl>(cryptoSuite);
    auto expectedHeader = headerFactory->createBlockHeader();
    slots[3]->m_announcedHeader = expectedHeader;

    auto entry = scheduler->unfinalizedBlock(bcos::crypto::HashType{});
    BOOST_REQUIRE(entry.has_value());
    BOOST_CHECK_EQUAL(entry->number, 42);
    auto announced = scheduler->unfinalizedAnnouncedHeader(bcos::crypto::HashType{});
    BOOST_CHECK_EQUAL(announced.get(), expectedHeader.get());
    bool finalized = false;
    scheduler->finalizeUpTo(
        bcos::crypto::HashType{}, [&](bcos::Error::Ptr e) { finalized = e == nullptr; });
    BOOST_CHECK(finalized);
    BOOST_CHECK_EQUAL(slots[3]->m_windowLookupCount, 1);
    BOOST_CHECK_EQUAL(slots[3]->m_announcedHeaderCount, 1);
    BOOST_CHECK_EQUAL(slots[3]->m_finalizeCount, 1);
    BOOST_CHECK_EQUAL(slots[2]->m_windowLookupCount, 0);
    BOOST_CHECK_EQUAL(slots[2]->m_announcedHeaderCount, 0);
    BOOST_CHECK_EQUAL(slots[2]->m_finalizeCount, 0);
}

BOOST_AUTO_TEST_CASE(schedulerWithoutWindowRejectsFinalization)
{
    auto& scheduler = *slots[2];
    h256 const hash(1);
    BOOST_CHECK(!scheduler.SchedulerInterface::unfinalizedBlock(hash));
    BOOST_CHECK(scheduler.SchedulerInterface::unfinalizedAnnouncedHeader(hash) == nullptr);
    Error::Ptr error;
    scheduler.SchedulerInterface::finalizeUpTo(
        hash, [&](Error::Ptr result) { error = std::move(result); });
    BOOST_REQUIRE(error);
    BOOST_CHECK_EQUAL(error->errorCode(), bcos::scheduler::SchedulerError::InvalidStatus);
}

// The shutdown sweep reaches every WIRED slot and tolerates the unwired one. Initializer
// publishes a null slot for a lane this node did not wire -- the normal shape of slot 3 on a
// non-OP node -- and calling through that null pointer is a virtual call on address 0, on the
// shutdown path, before the observer teardown the sweep exists to protect. The inactive wired
// slots still have to be stopped: each holds the shared MPT commit observer and stop() is what
// detaches it.
BOOST_AUTO_TEST_CASE(stopSweepsEveryWiredSlotAndSkipsTheUnwiredOne)
{
    auto wired = make(true);
    wired->stop();
    BOOST_CHECK_EQUAL(slots[0]->m_stopCount, 1);
    BOOST_CHECK_EQUAL(slots[1]->m_stopCount, 1);
    BOOST_CHECK_EQUAL(slots[2]->m_stopCount, 1);
    BOOST_CHECK_EQUAL(slots[3]->m_stopCount, 1);

    Fixture nonOpNode;  // a non-OP node: slot 3 is null
    auto unwired = nonOpNode.make(false);
    unwired->stop();
    BOOST_CHECK_EQUAL(nonOpNode.slots[0]->m_stopCount, 1);
    BOOST_CHECK_EQUAL(nonOpNode.slots[1]->m_stopCount, 1);
    BOOST_CHECK_EQUAL(nonOpNode.slots[2]->m_stopCount, 1);
    BOOST_CHECK_EQUAL(nonOpNode.slots[3]->m_stopCount, 0);
}

BOOST_AUTO_TEST_SUITE_END()
