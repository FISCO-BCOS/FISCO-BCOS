/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */

#include "libinitializer/KeyPageStorageResolver.h"
#include <bcos-framework/ledger/OpForkScheduleMetadata.h>
#include <bcos-framework/storage/Serialize.h>
#include <bcos-framework/testutils/faker/FakeBlock.h>
#include <bcos-ledger/Ledger.h>
#include <bcos-ledger/LedgerMethods.h>
#include <bcos-storage/RocksDBStorage.h>
#include <bcos-storage/RocksDBStorage2.h>
#include <bcos-storage/StateKVResolver.h>
#include <bcos-table/src/KeyPageStorage.h>
#include <bcos-table/src/StateStorageFactory.h>
#include <bcos-task/Wait.h>
#include <bcos-tool/Exceptions.h>
#include <rocksdb/db.h>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <sstream>
#include <string>

using namespace bcos;
using namespace bcos::initializer;

namespace bcos::test
{
namespace
{
std::atomic_uint64_t fixtureCounter{0};

using FlatStorage = storage2::rocksdb::RocksDBStorage2<executor_v1::StateKey, storage::Entry,
    storage2::rocksdb::StateKeyResolver, storage2::rocksdb::StateValueResolver>;

struct ConfigProbe : tool::NodeConfig
{
    using tool::NodeConfig::loadStorageConfig;
};

void loadStorage(ConfigProbe& config, std::string const& ini)
{
    boost::property_tree::ptree tree;
    std::stringstream stream(ini);
    boost::property_tree::read_ini(stream, tree);
    config.loadStorageConfig(tree);
}

struct ResolverFixture
{
    ResolverFixture()
    {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        openDatabase(true);
    }

    void openDatabase(bool createIfMissing)
    {
        rocksdb::Options options;
        options.create_if_missing = createIfMissing;
        rocksdb::DB* raw = nullptr;
        auto status = rocksdb::DB::Open(options, dir.string(), &raw);
        BOOST_REQUIRE(status.ok());
        db.reset(raw);
        std::unique_ptr<rocksdb::DB, std::function<void(rocksdb::DB*)>> handle(
            db.get(), [](rocksdb::DB*) {});
        storage = std::make_shared<storage::RocksDBStorage>(std::move(handle), nullptr);
    }

    ~ResolverFixture()
    {
        storage.reset();
        db.reset();
        std::filesystem::remove_all(dir);
    }

    void reopenDatabase()
    {
        storage.reset();
        db.reset();
        openDatabase(false);
    }

    void put(std::string const& key, std::string const& value)
    {
        auto status = db->Put(rocksdb::WriteOptions{}, key, value);
        BOOST_REQUIRE(status.ok());
    }

    void writePage(std::string const& table)
    {
        storage::KeyPageStorage::Page page;
        storage::Entry entry;
        entry.set("payload");
        page.setEntry("name", std::move(entry));
        storage::KeyPageStorage::TableMeta meta;
        meta.getAllPageInfoNoLock().emplace_back(
            "name", 1, static_cast<uint16_t>(page.size()), nullptr);
        put("s_tables:" + table, "value");
        put(table + ":", storage::serialize::encode(meta));
        put(table + ":name", storage::serialize::encode(page));
    }

    KeyPageSizeResolution resolve(ConfigProbe& config)
    {
        return resolveKeyPageSize(config, *storage, *db);
    }

    void buildEngineGenesis(ledger::Ledger& chain, int executorVersion)
    {
        ledger::GenesisConfig genesis;
        genesis.m_executorVersion = executorVersion;
        genesis.m_compatibilityVersion = ledger::ETHEREUM_LANE_COMPATIBILITY_VERSION;
        genesis.m_chainID = "901";
        genesis.m_web3ChainID = "901";
        genesis.m_groupID = "group0";
        genesis.m_consensusType = std::string(ledger::PBFT_CONSENSUS_TYPE);
        genesis.m_txGasLimit = 3000000000;
        genesis.m_isAuthCheck = false;
        if (executorVersion == ledger::OPSTACK_EXECUTOR_VERSION)
        {
            genesis.m_opForkSchedule = ledger::OpForkSchedule{
                .m_jovianTime = 1764691201, .m_karstTime = ledger::c_opForkTimeUnset};
        }
        ledger::LedgerConfig config;
        config.setBlockNumber(0);
        config.setBlockTxCountLimit(0);
        BOOST_REQUIRE(task::syncWait(ledger::buildGenesisBlock(chain, genesis, config)));
    }

    std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("keypage_storage_resolver_test_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(fixtureCounter++));
    std::unique_ptr<rocksdb::DB> db;
    std::shared_ptr<storage::RocksDBStorage> storage;
};
}  // namespace

BOOST_AUTO_TEST_SUITE(KeyPageStorageResolverTest)

BOOST_FIXTURE_TEST_CASE(emptyDatabaseAlwaysUsesZero, ResolverFixture)
{
    ConfigProbe positive;
    loadStorage(positive, "[storage]\nkey_page_size=10240\n");
    BOOST_CHECK_THROW(resolve(positive), tool::InvalidConfig);

    ConfigProbe missing;
    loadStorage(missing, "");
    auto initial = resolve(missing);
    BOOST_CHECK_EQUAL(initial.value, 0);
    BOOST_CHECK_EQUAL(initial.source, "empty");
}

BOOST_FIXTURE_TEST_CASE(legacyPageUsesConfiguredOrHistoricalDefaultSize, ResolverFixture)
{
    writePage("t_page");
    ConfigProbe custom;
    loadStorage(custom, "[storage]\nkey_page_size=8192\n");
    auto configured = resolve(custom);
    BOOST_CHECK_EQUAL(configured.value, 8192);
    BOOST_CHECK_EQUAL(configured.source, "config-verified");
    BOOST_CHECK_EQUAL(configured.tablesExamined, 1);

    reopenDatabase();
    ConfigProbe restarted;
    loadStorage(restarted, "");
    auto detected = resolve(restarted);
    BOOST_CHECK_EQUAL(detected.value, 10240);
    BOOST_CHECK_EQUAL(detected.source, "detection");
    BOOST_CHECK_EQUAL(detected.tablesExamined, 1);

    storage::StateStorageFactory factory(restarted.keyPageSize());
    auto view = factory.createStateStorage(
        storage, static_cast<uint32_t>(protocol::BlockVersion::V3_0_VERSION), true, false);
    auto [error, entry] = view->getRow("t_page", "name");
    BOOST_REQUIRE(!error);
    BOOST_REQUIRE(entry.has_value());
    BOOST_CHECK_EQUAL(entry->get(), "payload");

    ConfigProbe restartedAgain;
    loadStorage(restartedAgain, "");
    auto detectedAgain = resolve(restartedAgain);
    BOOST_CHECK_EQUAL(detectedAgain.value, 10240);
    BOOST_CHECK_EQUAL(detectedAgain.source, "detection");
    BOOST_CHECK_EQUAL(detectedAgain.tablesExamined, 1);
}

BOOST_FIXTURE_TEST_CASE(plainExistingDataCannotEnablePageLater, ResolverFixture)
{
    put("s_tables:t_plain", "value");
    put("t_plain:name", "payload");
    ConfigProbe positive;
    loadStorage(positive, "[storage]\nkey_page_size=10240\n");
    BOOST_CHECK_THROW(resolve(positive), tool::InvalidConfig);
}

BOOST_FIXTURE_TEST_CASE(missingConfigOnPlainDataUsesZero, ResolverFixture)
{
    put("s_tables:t_plain", "value");
    put("t_plain:name", "payload");
    ConfigProbe first;
    loadStorage(first, "");
    auto initial = resolve(first);
    BOOST_CHECK_EQUAL(initial.value, 0);
    BOOST_CHECK_EQUAL(initial.source, "plain");

    ConfigProbe restarted;
    loadStorage(restarted, "");
    auto repeated = resolve(restarted);
    BOOST_CHECK_EQUAL(repeated.value, 0);
    BOOST_CHECK_EQUAL(repeated.source, "plain");
    BOOST_CHECK_EQUAL(repeated.tablesExamined, 1);

    ConfigProbe explicitZero;
    loadStorage(explicitZero, "[storage]\nkey_page_size=0\n");
    auto skipped = resolve(explicitZero);
    BOOST_CHECK_EQUAL(skipped.source, "config-skipped");
    BOOST_CHECK_EQUAL(skipped.tablesExamined, 0);
}

BOOST_FIXTURE_TEST_CASE(ethSidecarsReadThroughDefaultStorageViewAfterReopen, ResolverFixture)
{
    auto factory = createBlockFactory(createNormalCryptoSuite());
    const std::string withdrawals{"\xc3\x01\x02\x03", 4};
    const std::string blobs{"\xc3\x04\x05\x06", 4};
    {
        ConfigProbe config;
        loadStorage(config, "");
        BOOST_REQUIRE_EQUAL(resolve(config).value, 0);
        ledger::Ledger chain(factory, storage, 1);
        buildEngineGenesis(chain, ledger::ETHEREUM_EXECUTOR_VERSION);

        FlatStorage flat(*db);
        storage::Entry withdrawalsRow;
        withdrawalsRow.set(withdrawals);
        task::syncWait(
            storage2::writeOne(flat, executor_v1::StateKey{ledger::SYS_NUMBER_2_WITHDRAWALS, "5"},
                std::move(withdrawalsRow)));
        storage::Entry blobRow;
        blobRow.set(blobs);
        task::syncWait(storage2::writeOne(
            flat, executor_v1::StateKey{ledger::SYS_NUMBER_2_BLOBS, "5"}, std::move(blobRow)));
    }

    reopenDatabase();
    ConfigProbe config;
    loadStorage(config, "");
    BOOST_REQUIRE_EQUAL(resolve(config).value, 0);
    ledger::Ledger chain(factory, storage, 1);
    chain.setKeyPageSize(config.keyPageSize());
    auto view = chain.getStateStorage();
    const auto storedWithdrawals = task::syncWait(
        storage2::readOne(*view, executor_v1::StateKeyView{ledger::SYS_NUMBER_2_WITHDRAWALS, "5"}));
    const auto storedBlobs = task::syncWait(
        storage2::readOne(*view, executor_v1::StateKeyView{ledger::SYS_NUMBER_2_BLOBS, "5"}));
    BOOST_REQUIRE(storedWithdrawals.has_value());
    BOOST_REQUIRE(storedBlobs.has_value());
    BOOST_CHECK_EQUAL(storedWithdrawals->get(), withdrawals);
    BOOST_CHECK_EQUAL(storedBlobs->get(), blobs);
}

BOOST_FIXTURE_TEST_CASE(opBootValidatesDefaultStorageViewAfterReopen, ResolverFixture)
{
    auto factory = createBlockFactory(createNormalCryptoSuite());
    {
        ConfigProbe config;
        loadStorage(config, "");
        BOOST_REQUIRE_EQUAL(resolve(config).value, 0);
        ledger::Ledger chain(factory, storage, 1);
        buildEngineGenesis(chain, ledger::OPSTACK_EXECUTOR_VERSION);
    }

    reopenDatabase();
    ConfigProbe config;
    loadStorage(config, "");
    BOOST_REQUIRE_EQUAL(resolve(config).value, 0);
    ledger::Ledger chain(factory, storage, 1);
    chain.setKeyPageSize(config.keyPageSize());
    const auto genesis = task::syncWait(ledger::getBlockData(chain, 0, ledger::HEADER));
    BOOST_REQUIRE(genesis);
    const auto genesisHash = genesis->blockHeader()->hash();
    auto bootRead = [&](const crypto::HashType& declaredGenesisHash) {
        return task::syncWait(ledger::readValidatedOpForkScheduleMetadataForBoot(
            *chain.getStateStorage(), *factory, declaredGenesisHash));
    };
    const auto metadata = bootRead(genesisHash);
    BOOST_REQUIRE(metadata.has_value());
    BOOST_CHECK_EQUAL(metadata->schedule, "0:isthmus,1764691201:jovian");
    BOOST_CHECK_EQUAL(metadata->genesisHash, genesisHash);

    const crypto::HashType wrongGenesisHash{std::string(64, 'b'), crypto::HashType::FromHex};
    BOOST_CHECK_EXCEPTION(
        (void)bootRead(wrongGenesisHash), ledger::InvalidOpForkSchedule, [](const auto& error) {
            return std::string_view(error.what())
                .contains("op fork schedule genesis binding mismatch");
        });

    FlatStorage flat(*db);
    storage::Entry incorrectHash;
    incorrectHash.set(std::string(64, 'a'));
    task::syncWait(storage2::writeOne(flat,
        executor_v1::StateKey{ledger::SYS_OP_CHAIN_METADATA, ledger::OP_FORK_SCHEDULE_HASH_KEY},
        std::move(incorrectHash)));
    BOOST_CHECK_EXCEPTION(
        (void)bootRead(genesisHash), ledger::InvalidOpForkSchedule, [](const auto& error) {
            return std::string_view(error.what()).contains("op fork schedule hash mismatch");
        });

    for (auto key : {ledger::OP_FORK_SCHEDULE_KEY, ledger::OP_FORK_SCHEDULE_HASH_KEY,
             ledger::OP_FORK_SCHEDULE_GENESIS_KEY})
    {
        task::syncWait(
            storage2::removeOne(flat, executor_v1::StateKey{ledger::SYS_OP_CHAIN_METADATA, key}));
    }
    BOOST_CHECK(!bootRead(genesisHash).has_value());
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
