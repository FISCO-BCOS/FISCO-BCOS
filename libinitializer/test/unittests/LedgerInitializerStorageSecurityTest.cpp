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
 * @file LedgerInitializerStorageSecurityTest.cpp
 * @brief Verify LedgerInitializer::build rejects storage_security.enable=true when the on-chain
 *        executor_version has upgraded to >= 1 on a genesis-v0 chain.
 */

#include "libinitializer/LedgerInitializer.h"
#include <bcos-crypto/signature/key/KeyFactoryImpl.h>
#include <bcos-framework/ledger/LedgerTypeDef.h>
#include <bcos-framework/storage/LegacyStorageMethods.h>
#include <bcos-framework/storage/Serialize.h>
#include <bcos-framework/testutils/faker/FakeBlock.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-storage/RocksDBStorage.h>
#include <bcos-task/Wait.h>
#include <bcos-tool/Exceptions.h>
#include <bcos-tool/NodeConfig.h>
#include <bcos-utilities/IOServicePool.h>
#include <rocksdb/db.h>
#include <rocksdb/options.h>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <magic_enum/magic_enum.hpp>
#include <memory>
#include <optional>
#include <string>

namespace bcos::test
{
namespace
{
std::atomic_uint64_t g_ledgerInitSecurityCounter{0};

std::shared_ptr<tool::NodeConfig> makeV0NodeConfig(bool storageSecurityEnable)
{
    std::string const genesis =
        "[version]\ncompatibility_version=3.18.0\n"
        "[chain]\nsm_crypto=false\ngroup_id=group0\nchain_id=chain0\n"
        "[consensus]\nconsensus_type=pbft\nblock_tx_count_limit=1000\nleader_period=1\n"
        "node.0=" +
        std::string(128, '1') +
        ":1:1\n"
        "[tx]\ngas_limit=3000000000\n"
        "[executor]\nis_wasm=false\nis_auth_check=false\nis_serial_execute=false\n"
        "auth_admin_account=0x0000000000000000000000000000000000000001\n"
        "version=0\n";
    std::string const ini = storageSecurityEnable ?
                                "[storage_security]\nenable=true\n"
                                "key_center_url=127.0.0.1:8080\ncipher_data_key=test-key\n" :
                                "[storage_security]\nenable=false\n";

    auto cfg = std::make_shared<tool::NodeConfig>(std::make_shared<crypto::KeyFactoryImpl>());
    BOOST_REQUIRE_NO_THROW(cfg->loadGenesisConfigFromString(genesis));
    BOOST_REQUIRE_NO_THROW(cfg->loadConfigFromString(ini));
    BOOST_REQUIRE_NO_THROW(cfg->validateELModeInvariants());
    return cfg;
}

struct TempStorageFixture
{
    std::filesystem::path dir =
        std::filesystem::temp_directory_path() /
        ("ledger_initializer_storage_security_test_" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
            std::to_string(g_ledgerInitSecurityCounter++));
    std::shared_ptr<storage::RocksDBStorage> storage;

    TempStorageFixture()
    {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        rocksdb::DB* raw = nullptr;
        rocksdb::Options options;
        options.create_if_missing = true;
        BOOST_REQUIRE(rocksdb::DB::Open(options, dir.string(), &raw).ok());
        storage =
            std::make_shared<storage::RocksDBStorage>(std::unique_ptr<rocksdb::DB>(raw), nullptr);
    }

    ~TempStorageFixture()
    {
        storage.reset();
        std::filesystem::remove_all(dir);
    }
};
}  // namespace

BOOST_FIXTURE_TEST_SUITE(LedgerInitializerStorageSecurityTest, TempStorageFixture)

BOOST_AUTO_TEST_CASE(rejectsStorageSecurityWhenOnChainExecutorVersionIsAtLeastOne)
{
    auto cryptoSuite = createNormalCryptoSuite();
    auto blockFactory = createBlockFactory(cryptoSuite);
    auto ioServicePool = std::make_shared<IOServicePool>(1, "test_init");

    auto encryptedConfig = makeV0NodeConfig(/*storageSecurityEnable=*/true);
    // Negative control: genesis v0 with no on-chain upgrade succeeds even with storage_security on.
    BOOST_REQUIRE(initializer::LedgerInitializer::build(
        blockFactory, storage, encryptedConfig, nullptr, ioServicePool, std::nullopt));

    // Simulate an on-chain governance upgrade from executor_version 0 to 1.
    task::syncWait(storage2::writeOne(*storage,
        executor_v1::StateKey{
            ledger::SYS_CONFIG, magic_enum::enum_name(ledger::SystemConfig::executor_version)},
        storage::Entry{storage::serialize::encode(ledger::SystemConfigEntry{"1", 1})}));

    BOOST_CHECK_EXCEPTION((void)initializer::LedgerInitializer::build(blockFactory, storage,
                              encryptedConfig, nullptr, ioServicePool, std::nullopt),
        tool::InvalidConfig, [](tool::InvalidConfig const& error) {
            return boost::diagnostic_information(error).contains("on-chain executor_version >= 1");
        });

    // Negative control: disabling storage_security allows the upgraded chain to boot.
    auto plainConfig = makeV0NodeConfig(/*storageSecurityEnable=*/false);
    BOOST_CHECK(initializer::LedgerInitializer::build(
        blockFactory, storage, plainConfig, nullptr, ioServicePool, std::nullopt));
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
