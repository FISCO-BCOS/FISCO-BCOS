// FISCO BCOS
// SPDX-License-Identifier: Apache-2.0

#include "libinitializer/CommittedNonceReader.h"
#include "../../../transaction-scheduler/tests/StorageTreeTestUtils.h"
#include "libinitializer/GlobalStateStorageInitializer.h"
#include <bcos-framework/executor/PrecompiledTypeDef.h>
#include <bcos-framework/ledger/EVMAccount.h>
#include <bcos-framework/ledger/LedgerTypeDef.h>
#include <bcos-framework/testutils/ScopedNodeAddressTableMode.h>
#include <bcos-task/Wait.h>
#include <bcos-utilities/DataConvertUtility.h>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace bcos::test
{
namespace
{
std::atomic_uint64_t g_committedNonceReaderFixtureCounter{0};

struct CommittedNonceReaderFixture
{
    ScopedNodeAddressTableMode modeGuard{ledger::account::AddressTableMode::Hex};
    std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("committed_nonce_reader_test_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(g_committedNonceReaderFixtureCounter++));
    initializer::GlobalStateStorageInitializer::Ptr storageOwner;

    CommittedNonceReaderFixture()
    {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        storageOwner = initializer::GlobalStateStorageInitializer::build(dir.string());
    }

    ~CommittedNonceReaderFixture()
    {
        storageOwner.reset();
        std::filesystem::remove_all(dir);
    }

    void commitNonce(std::string const& table, std::string_view value)
    {
        initializer::GlobalStateMutableStorage batch;
        storage::Entry entry;
        entry.set(value);
        task::syncWait(storage2::writeOne(batch,
            executor_v1::StateKey{table, ledger::ACCOUNT_TABLE_FIELDS::NONCE}, std::move(entry)));
        task::syncWait(storageOwner->storage().mergeFinalized(batch));
    }

    void removeCommittedNonce(std::string const& table)
    {
        initializer::GlobalStateMutableStorage batch;
        task::syncWait(storage2::removeOne(
            batch, executor_v1::StateKey{table, ledger::ACCOUNT_TABLE_FIELDS::NONCE}));
        task::syncWait(storageOwner->storage().mergeFinalized(batch));
    }
};
}  // namespace

BOOST_FIXTURE_TEST_SUITE(CommittedNonceReaderTest, CommittedNonceReaderFixture)

BOOST_AUTO_TEST_CASE(nullStorageOwnerThrows)
{
    initializer::GlobalStateStorageInitializer::Ptr empty;
    BOOST_CHECK_THROW(
        initializer::makeCommittedNonceReader(empty, ledger::ETHEREUM_EXECUTOR_VERSION),
        std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(followsCommittedAdvancesIgnoresPendingAndHandlesRollbacks)
{
    auto const sender = Address::generateRandomFixedBytes().toRawString();
    auto const table = ledger::account::ethLaneAccountTableName(
        Address{sender, Address::FromBinary, Address::AcquireEqual});
    auto const read =
        initializer::makeCommittedNonceReader(storageOwner, ledger::ETHEREUM_EXECUTOR_VERSION);

    BOOST_CHECK(!task::syncWait(read(sender)).has_value());

    commitNonce(table, "10");
    auto const committed = task::syncWait(read(sender));
    BOOST_REQUIRE(committed.has_value());
    BOOST_CHECK_EQUAL(*committed, 10);
    // mergeFinalized populates the concurrent LRU cache in lockstep with the backend.
    auto const cached = task::syncWait(storageOwner->storage().readCacheLayer(
        executor_v1::StateKey{table, ledger::ACCOUNT_TABLE_FIELDS::NONCE}));
    BOOST_REQUIRE(cached.has_value());
    BOOST_CHECK_EQUAL(cached->get(), "10");

    // In-flight uncommitted writes stay invisible to finalizedView().
    auto pendingView = storageOwner->storage().finalizedView();
    pendingView.newMutable();
    storage::Entry pendingEntry;
    pendingEntry.set("15");
    task::syncWait(storage2::writeOne(pendingView,
        executor_v1::StateKey{table, ledger::ACCOUNT_TABLE_FIELDS::NONCE},
        std::move(pendingEntry)));
    bcos::test::attachTreeLayer(storageOwner->storage(), pendingView);
    auto const withPending = task::syncWait(read(sender));
    BOOST_REQUIRE(withPending.has_value());
    BOOST_CHECK_EQUAL(*withPending, 10);

    // Rollback lowering the committed nonce updates both backend and LRU cache.
    commitNonce(table, "7");
    auto const reverted = task::syncWait(read(sender));
    BOOST_REQUIRE(reverted.has_value());
    BOOST_CHECK_EQUAL(*reverted, 7);

    // Rollback deleting the account NONCE row leaves no stale LRU cache hit.
    removeCommittedNonce(table);
    BOOST_CHECK(!task::syncWait(read(sender)).has_value());
}

BOOST_AUTO_TEST_CASE(routesSystemAddressByExecutorVersion)
{
    auto const sysHex = std::string(precompiled::SYS_CONFIG_ADDRESS);
    auto const sysRaw = fromHex<std::string_view, std::string>(sysHex);
    auto const v1Table = ledger::account::accountTableName(sysHex);
    auto const v2Table = ledger::account::ethLaneAccountTableName(
        Address{sysRaw, Address::FromBinary, Address::AcquireEqual});
    BOOST_REQUIRE_NE(v1Table, v2Table);

    commitNonce(v1Table, "3");
    commitNonce(v2Table, "9");

    auto const readV1 = initializer::makeCommittedNonceReader(storageOwner, 1);
    auto const readV2 =
        initializer::makeCommittedNonceReader(storageOwner, ledger::ETHEREUM_EXECUTOR_VERSION);

    auto const v1Nonce = task::syncWait(readV1(sysRaw));
    auto const v2Nonce = task::syncWait(readV2(sysRaw));
    BOOST_REQUIRE(v1Nonce.has_value());
    BOOST_REQUIRE(v2Nonce.has_value());
    BOOST_CHECK_EQUAL(*v1Nonce, 3);
    BOOST_CHECK_EQUAL(*v2Nonce, 9);
}

BOOST_AUTO_TEST_CASE(rejectsEmptyNegativeAndMalformedNonceRows)
{
    auto const sender = Address::generateRandomFixedBytes().toRawString();
    auto const table = ledger::account::ethLaneAccountTableName(
        Address{sender, Address::FromBinary, Address::AcquireEqual});
    auto const read =
        initializer::makeCommittedNonceReader(storageOwner, ledger::ETHEREUM_EXECUTOR_VERSION);

    commitNonce(table, "0");
    auto const zeroNonce = task::syncWait(read(sender));
    BOOST_REQUIRE(zeroNonce.has_value());
    BOOST_CHECK_EQUAL(*zeroNonce, 0);

    for (std::string_view badValue : {"", "-1", "+1", "abc"})
    {
        commitNonce(table, badValue);
        BOOST_CHECK_THROW((void)task::syncWait(read(sender)), std::runtime_error);
    }
}

BOOST_AUTO_TEST_CASE(routesAddressesInBinaryAddressTableMode)
{
    ScopedNodeAddressTableMode binaryGuard{ledger::account::AddressTableMode::Binary};

    auto const ordinary = Address::generateRandomFixedBytes().toRawString();
    auto const ordinaryTable = ledger::account::ethLaneAccountTableName(
        Address{ordinary, Address::FromBinary, Address::AcquireEqual});
    BOOST_REQUIRE(ordinaryTable.starts_with(ledger::account::BINARY_TABLE_PREFIX));
    commitNonce(ordinaryTable, "42");

    auto const sysHex = std::string(precompiled::SYS_CONFIG_ADDRESS);
    auto const sysRaw = fromHex<std::string_view, std::string>(sysHex);
    auto const sysV1Table = ledger::account::accountTableName(sysHex);
    auto const sysV2Table = ledger::account::ethLaneAccountTableName(
        Address{sysRaw, Address::FromBinary, Address::AcquireEqual});
    BOOST_REQUIRE(sysV1Table.starts_with(ledger::SYS_DIRECTORY::SYS_APPS));
    BOOST_REQUIRE(sysV2Table.starts_with(ledger::account::BINARY_TABLE_PREFIX));
    commitNonce(sysV1Table, "5");
    commitNonce(sysV2Table, "11");

    auto const readV1 = initializer::makeCommittedNonceReader(storageOwner, 1);
    auto const readV2 =
        initializer::makeCommittedNonceReader(storageOwner, ledger::ETHEREUM_EXECUTOR_VERSION);

    BOOST_CHECK_EQUAL(task::syncWait(readV1(ordinary)).value(), 42);
    BOOST_CHECK_EQUAL(task::syncWait(readV2(ordinary)).value(), 42);
    BOOST_CHECK_EQUAL(task::syncWait(readV1(sysRaw)).value(), 5);
    BOOST_CHECK_EQUAL(task::syncWait(readV2(sysRaw)).value(), 11);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
