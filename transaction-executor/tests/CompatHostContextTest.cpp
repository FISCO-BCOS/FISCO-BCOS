/*
 *  Copyright (C) 2024 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  @brief TE-FC-*: transaction-executor forward-compatibility (revision mapping).
 *  @file CompatHostContextTest.cpp
 */

#include "../bcos-transaction-executor/vm/HostContext.h"
#include "TestMemoryStorage.h"
#include "bcos-executor/src/vm/VMInstance.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/protocol/Protocol.h"
#include "bcos-task/Wait.h"
#include "bcos-transaction-executor/RollbackableStorage.h"
#include "bcos-utilities/FixedBytes.h"
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-framework/storage2/MemoryStorage.h>
#include <bcos-tars-protocol/protocol/BlockHeaderImpl.h>
#include <evmc/evmc.h>
#include <boost/test/unit_test.hpp>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>

using namespace bcos::task;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace bcos::executor_v1::hostcontext;

namespace bcos::test
{

class CompatTEHostFixture
{
public:
    bcos::crypto::Hash::Ptr hashImpl = std::make_shared<bcos::crypto::Keccak256>();
    MutableStorage storage;
    Rollbackable<decltype(storage)> rollbackableStorage;
    using MemoryStorageType =
        bcos::storage2::memory_storage::MemoryStorage<bcos::executor_v1::StateKey,
            bcos::executor_v1::StateValue,
            bcos::storage2::memory_storage::Attribute(
                bcos::storage2::memory_storage::ORDERED |
                bcos::storage2::memory_storage::LOGICAL_DELETION)>;
    MemoryStorageType transientStorage;
    Rollbackable<MemoryStorageType> rollbackableTransientStorage;
    std::optional<PrecompiledManager> precompiledManager;
    bcos::ledger::LedgerConfig ledgerConfig;
    bcostars::protocol::BlockHeaderImpl blockHeader;
    int64_t seq = 0;

    CompatTEHostFixture()
      : rollbackableStorage(storage), rollbackableTransientStorage(transientStorage)
    {
        bcos::executor_v1::clearGlobalExecutableCache();
        bcos::executor::GlobalHashImpl::g_hashImpl = hashImpl;
        precompiledManager.emplace(hashImpl);
        blockHeader.setVersion(static_cast<uint32_t>(bcos::protocol::BlockVersion::MAX_VERSION));
        blockHeader.calculateHash(*hashImpl);
    }

    HostContext<decltype(rollbackableStorage), decltype(rollbackableTransientStorage)> makeHost(
        bcos::ledger::Features const& features,
        uint32_t blockHeaderVersion = static_cast<uint32_t>(
            bcos::protocol::BlockVersion::MAX_VERSION),
        evmc_address originIn = {}, evmc_address recipientIn = {},
        evmc_call_kind kindIn = EVMC_CALL, int64_t gas = 1'000'000, bytes const* input = nullptr)
    {
        ledgerConfig.setFeatures(features);
        blockHeader.setVersion(blockHeaderVersion);
        blockHeader.calculateHash(*hashImpl);
        evmc_message message = {.kind = kindIn,
            .flags = 0,
            .depth = 0,
            .gas = gas,
            .state_gas = {},  // evmc ABI 19 (EIP-8037); unused below Amsterdam
            .recipient = recipientIn,
            .sender = {},
            .input_data = input == nullptr ? nullptr : input->data(),
            .input_size = input == nullptr ? 0 : input->size(),
            .value = {},
            .code_address = recipientIn,
            .code = nullptr,
            .code_size = 0};
        return HostContext<decltype(rollbackableStorage), decltype(rollbackableTransientStorage)>(
            rollbackableStorage, rollbackableTransientStorage, blockHeader, message, originIn, "",
            0, seq, *precompiledManager, ledgerConfig, *hashImpl, false, 0, bcos::task::syncWait);
    }
};

BOOST_FIXTURE_TEST_SUITE(CompatHostContext, CompatTEHostFixture)

BOOST_AUTO_TEST_CASE(TE_FC_revision_cancun_only)
{
    bcos::ledger::Features features;
    features.setGenesisFeatures(bcos::protocol::BlockVersion::MAX_VERSION);
    features.set(bcos::ledger::Features::Flag::feature_evm_cancun);
    BOOST_CHECK_EQUAL(bcos::executor::toRevision(features,
                          static_cast<uint32_t>(bcos::protocol::BlockVersion::MAX_VERSION)),
        EVMC_CANCUN);
}

BOOST_AUTO_TEST_CASE(TE_FC_revision_osaka_prague_chain)
{
    bcos::ledger::Features osaka;
    osaka.setGenesisFeatures(bcos::protocol::BlockVersion::MAX_VERSION);
    osaka.set(bcos::ledger::Features::Flag::feature_evm_osaka);
    BOOST_CHECK_EQUAL(bcos::executor::toRevision(
                          osaka, static_cast<uint32_t>(bcos::protocol::BlockVersion::MAX_VERSION)),
        EVMC_OSAKA);

    bcos::ledger::Features prague;
    prague.setGenesisFeatures(bcos::protocol::BlockVersion::MAX_VERSION);
    prague.set(bcos::ledger::Features::Flag::feature_evm_prague);
    BOOST_CHECK_EQUAL(bcos::executor::toRevision(
                          prague, static_cast<uint32_t>(bcos::protocol::BlockVersion::MAX_VERSION)),
        EVMC_PRAGUE);
}

BOOST_AUTO_TEST_CASE(TE_FC_access_always_cold)
{
    bcos::ledger::Features features;
    features.setGenesisFeatures(bcos::protocol::BlockVersion::MAX_VERSION);
    features.set(bcos::ledger::Features::Flag::feature_evm_cancun);
    auto host = makeHost(features);
    auto const* hostInterface = host.hostInterface();
    evmc_address address{};
    evmc_bytes32 key{};

    BOOST_REQUIRE(hostInterface != nullptr);
    BOOST_CHECK_EQUAL(hostInterface->access_account(host.hostCtx(), &address), EVMC_ACCESS_COLD);
    BOOST_CHECK_EQUAL(hostInterface->access_account(host.hostCtx(), &address), EVMC_ACCESS_COLD);
    BOOST_CHECK_EQUAL(
        hostInterface->access_storage(host.hostCtx(), &address, &key), EVMC_ACCESS_COLD);
    BOOST_CHECK_EQUAL(
        hostInterface->access_storage(host.hostCtx(), &address, &key), EVMC_ACCESS_COLD);
}

BOOST_AUTO_TEST_CASE(TE_FC_revision_fallback_london)
{
    bcos::ledger::Features features;
    features.setGenesisFeatures(bcos::protocol::BlockVersion::V3_0_VERSION);
    ledgerConfig.setFeatures(features);
    blockHeader.setVersion(static_cast<uint32_t>(bcos::protocol::BlockVersion::V3_0_VERSION));
    blockHeader.calculateHash(*hashImpl);

    auto revision = bcos::executor::toRevision(ledgerConfig.features(), blockHeader.version());
    BOOST_CHECK_EQUAL(revision, EVMC_LONDON);
}

BOOST_AUTO_TEST_CASE(TE_FC_revision_shanghai_without_cancun)
{
    bcos::ledger::Features features;
    features.setGenesisFeatures(bcos::protocol::BlockVersion::MAX_VERSION);
    ledgerConfig.setFeatures(features);
    blockHeader.setVersion(static_cast<uint32_t>(bcos::protocol::BlockVersion::V3_2_VERSION));
    blockHeader.calculateHash(*hashImpl);

    auto revision = bcos::executor::toRevision(ledgerConfig.features(), blockHeader.version());
    BOOST_CHECK_EQUAL(revision, EVMC_PARIS);
}

// EIP-7623 calldata floor (this upgrade's PR#5740-era tests; pure function checks).
BOOST_AUTO_TEST_CASE(TE_FC_7_calldata_floor)
{
    using namespace bcos::executor;
    bytes mixed(100);
    for (int i = 0; i < 50; ++i)
        mixed[i] = 0x00;
    for (int i = 50; i < 100; ++i)
        mixed[i] = 0x42;
    BOOST_CHECK_EQUAL(calcEip7623CalldataGas(ref(mixed)), 2500);
}

BOOST_AUTO_TEST_CASE(TE_FC_7_calldata_floor_overflow_guard_saturates)
{
    using namespace bcos::executor;
    constexpr auto maxSafeBytes =
        static_cast<size_t>(std::numeric_limits<int64_t>::max() /
                            (TOKENS_PER_NONZERO_BYTE * TOTAL_COST_FLOOR_PER_TOKEN));
    bcos::bytesConstRef hugeRef(nullptr, maxSafeBytes + 1);
    BOOST_CHECK_EQUAL(calcEip7623CalldataGas(hugeRef), std::numeric_limits<int64_t>::max());
}

BOOST_AUTO_TEST_CASE(TE_FC_call_state_gas)
{
    struct Host
    {
        bool fault = false;
        int calls = 0;
        evmc_status_code status = EVMC_SUCCESS;
        bool hasHostFault() const { return fault; }
        void recordHostFault(std::string) { fault = true; }
        EVMCResult externalCall(const evmc_message&)
        {
            ++calls;
            if (status == EVMC_INTERNAL_ERROR)
            {
                throw std::runtime_error("child host fault");
            }
            evmc_result result{};
            result.status_code = status;
            result.gas_left = 333;
            result.state_gas = {.left = 0, .spilled = 3};
            return EVMCResult(result);
        }
    } host;
    using Interface = EVMHostInterface<Host, [](EVMCResult result) { return result; }>;
    evmc_message message{};
    message.state_gas = 37;
    auto call = [&] {
        return Interface::call(reinterpret_cast<evmc_host_context*>(&host), &message);
    };
    auto checkFailure = [&](evmc_status_code status) {
        auto result = call();
        BOOST_CHECK_EQUAL(result.status_code, status);
        BOOST_CHECK_EQUAL(result.state_gas.left, message.state_gas);
        BOOST_CHECK_EQUAL(result.state_gas.spilled, 0);
        BOOST_CHECK_EQUAL(result.gas_left, status == EVMC_REVERT ? 333 : 0);
    };

    message.gas = -1;
    checkFailure(EVMC_OUT_OF_GAS);
    BOOST_CHECK_EQUAL(host.calls, 0);

    message.gas = 1000;
    auto success = call();
    BOOST_CHECK_EQUAL(success.status_code, EVMC_SUCCESS);
    BOOST_CHECK_EQUAL(success.state_gas.left, 0);
    BOOST_CHECK_EQUAL(success.state_gas.spilled, 3);

    host.status = EVMC_REVERT;
    checkFailure(EVMC_REVERT);
    BOOST_CHECK(!host.hasHostFault());
    host.status = EVMC_INTERNAL_ERROR;
    checkFailure(EVMC_INTERNAL_ERROR);
    BOOST_CHECK(host.hasHostFault());
    message.state_gas = 41;
    checkFailure(EVMC_INTERNAL_ERROR);
    BOOST_CHECK_EQUAL(host.calls, 3);
}

// R8 [HIGH] regression, nested half: a nested CREATE rejected by the auth check
// (without bugfix_auth_check, block version < 3.17.0) must reach evmone as
// EVMC_REVERT so the CREATE opcode pushes 0 like the 0.21-era empty
// create_address echo — and must NOT be mapped at the checkAuth site, where the
// top-level result (which feeds the receipt) would be rewritten as well.
BOOST_AUTO_TEST_CASE(TE_FC_nested_rejected_create_reports_revert)
{
    bcos::ledger::Features features;
    features.setGenesisFeatures(bcos::protocol::BlockVersion::V3_16_0_VERSION);
    ledgerConfig.setAuthCheckStatus(1);
    // Put the auth manager in white-list deploy mode with an empty list: any origin is
    // denied, which is what an internal CREATE without deploy permission sees. The
    // legacy auth path reads the root "/" table's "apps" directory entry
    // ({type, status, acl_type, acl_white, acl_black, extra}, see buildDirEntry).
    bcos::storage::Entry appsEntry;
    appsEntry.set(
        bcos::storage::serialize::encode<std::vector<std::string>>({"0", "0", "1", "", "", ""}));
    bcos::task::syncWait(bcos::storage2::writeOne(storage, StateKey{"/", "apps"}, appsEntry));
    auto host = makeHost(features,
        static_cast<uint32_t>(bcos::protocol::BlockVersion::V3_16_0_VERSION), {}, {}, EVMC_CALL);

    bcos::bytes initCode{0x00};  // STOP; never executed — the auth reject comes first
    evmc_message createMessage = {.kind = EVMC_CREATE,
        .flags = 0,
        .depth = 0,
        .gas = 100000,
        .state_gas = {},
        .recipient = {},
        .sender = {},
        .input_data = initCode.data(),
        .input_size = initCode.size(),
        .value = {},
        .code_address = {},
        .code = nullptr,
        .code_size = 0};

    auto result = bcos::task::syncWait(host.externalCall(createMessage));
    BOOST_CHECK_EQUAL(result.status_code, EVMC_REVERT);
    BOOST_CHECK_EQUAL(result.status, protocol::TransactionStatus::PermissionDenied);

    createMessage.state_gas = 37;
    EVMCResult rejected(host.hostInterface()->call(host.hostCtx(), &createMessage));
    BOOST_CHECK_EQUAL(rejected.status_code, EVMC_REVERT);
    BOOST_CHECK_EQUAL(rejected.state_gas.left, createMessage.state_gas);
    BOOST_CHECK_EQUAL(rejected.state_gas.spilled, 0);
}

BOOST_AUTO_TEST_SUITE_END()  // CompatHostContext

}  // namespace bcos::test
