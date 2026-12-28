/*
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
 * @brief Gas characterization of the executor_version 0 scheduler: the budget BlockExecutive
 *        hands each transaction, the gasUsed it writes into the receipt and the block's gasUsed,
 *        under each combination of the three flags it reads, for the DMC and the serial block
 *        executive. Pinned before the gas rules move into FiscoGasPolicy
 *        (docs/adr/0012-gas-metering-policy-per-lane.md, section "特征测试（PR 1）").
 *
 * The gas flag cases use a stub that charges each frame 1000 gas to isolate scheduler arithmetic.
 * The native DMC case compares a block executed by the real scheduler and executor with serial.
 *
 * Regenerate the table only for an intended behaviour change:
 *   GAS_CHARACTERIZATION_RECORD=1 test-scheduler --run_test=GasCharacterization_SchedulerTest
 */
// FakeBlock.h pulls in range-v3 and has to come before mock/MockDmcExecutor.h, which opens
// namespace std at file scope and so makes ::ranges ambiguous for anything included after it.
// clang-format off
#include <bcos-framework/testutils/faker/FakeBlock.h>
// clang-format on
#include "bcos-crypto/ChecksumAddress.h"
#include "bcos-executor/src/executor/SwitchExecutorManager.h"
#include "bcos-executor/src/executor/TransactionExecutorFactory.h"
#include "bcos-framework/executor/PrecompiledTypeDef.h"
#include "bcos-framework/ledger/AccountTableName.h"
#include "bcos-framework/testutils/GasCharacterization.h"
#include "bcos-protocol/bcos-protocol/TransactionSubmitResultFactoryImpl.h"
#include "bcos-rlp-protocol/Web3Transaction.h"
#include "bcos-scheduler/src/BlockExecutive.h"
#include "bcos-scheduler/src/SchedulerImpl.h"
#include "bcos-scheduler/src/SerialBlockExecutive.h"
#include "mock/MockLedger3.h"
#include "mock/MockTransactionalStorage.h"
#include "mock/MockTxPool1.h"
// clang-format off
#include "mock/MockDmcExecutor.h"
// clang-format on
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/interfaces/crypto/CryptoSuite.h>
#include <bcos-crypto/signature/secp256k1/Secp256k1Crypto.h>
#include <bcos-framework/executor/NativeExecutionMessage.h>
#include <bcos-tars-protocol/protocol/BlockFactoryImpl.h>
#include <bcos-tars-protocol/protocol/BlockHeaderFactoryImpl.h>
#include <bcos-tars-protocol/protocol/TransactionFactoryImpl.h>
#include <bcos-tars-protocol/protocol/TransactionReceiptFactoryImpl.h>
#include <bcos-utilities/IOServicePool.h>
#include <boost/test/unit_test.hpp>
#include <array>
#include <atomic>
#include <future>
#include <mutex>

namespace bcos::test
{
namespace
{
using namespace gas_characterization;
using Flag = ledger::Features::Flag;

constexpr int64_t c_frameCost = 1000;
const std::string c_plainTarget = "0000000000000000000000000000000000005001";
const std::string c_systemTarget = std::string(precompiled::SYS_CONFIG_ADDRESS);

// The three gas flags BlockExecutive reads (ADR 0012, section "FiscoGasRules 字段": budgetSource
// and zeroGasUsedForSystemContract); every combination of them.
const std::vector<std::pair<std::string_view, Flag>> c_flags = {
    {"gascalc", Flag::bugfix_precompiled_gascalc},
    {"gasused", Flag::bugfix_precompiled_gasused},
    {"dmcDeploy", Flag::bugfix_dmc_deploy_gas_used},
};

// A receipt's and a header's gasUsed are u256. The scheduler can store a wrapped negative
// difference there (a budget larger than the one it subtracts from), so the table keeps the low
// 64 bits rather than a saturated value.
int64_t lowBits(u256 const& value)
{
    return static_cast<int64_t>(
        static_cast<uint64_t>(value & u256(std::numeric_limits<uint64_t>::max())));
}

// Serves the configuration's flags; MockLedger3 has none.
class FeatureLedger : public MockLedger3
{
public:
    explicit FeatureLedger(ledger::Features features) : m_features(std::move(features)) {}

    task::Task<ledger::Features> fetchAllFeatures(protocol::BlockNumber /*blockNumber*/) override
    {
        co_return m_features;
    }

    task::Task<protocol::Block::Ptr> getBlockDataByNumber(
        protocol::BlockNumber number, int32_t /*flags*/) override
    {
        // The real executor reads the committed header during initialization.
        return MockLedger3::getBlockDataByNumber(number, 0);
    }

private:
    ledger::Features m_features;
};

// Charges every frame c_frameCost and answers the way the executor answers a finished
// transaction: from the contract back to the sender. A transaction whose input is "deploy"
// reports a new contract address, as a deployment made from a system contract does.
class ChargingExecutor : public MockDmcExecutor
{
public:
    explicit ChargingExecutor(bool gasCharged)
      : MockDmcExecutor("executor1"), m_gasCharged(gasCharged)
    {}

    // written from the block executive's per-contract executor threads
    std::mutex mutex;
    std::map<int64_t, int64_t> budgets;

    int64_t budget(int64_t contextID)
    {
        std::scoped_lock lock(mutex);
        return budgets.at(contextID);
    }

    void finish(protocol::ExecutionMessage& message)
    {
        {
            std::scoped_lock lock(mutex);
            budgets[message.contextID()] = message.gasAvailable();
        }
        const auto deploy = message.data().toBytes() == bytes{'d', 'e', 'p', 'l', 'o', 'y'};
        message.setType(protocol::ExecutionMessage::FINISHED);
        message.setStatus(0);
        auto contract = std::string(message.to());
        message.setTo(std::string(message.origin()));
        message.setFrom(contract);
        message.setGasAvailable(std::max<int64_t>(message.gasAvailable() - c_frameCost, 0));
        message.setGasCharged(m_gasCharged);
        message.setNewEVMContractAddress(
            deploy || message.create() ? "00000000000000000000000000000000000000dd" : "");
        message.setData({});
        message.setKeyLocks({});
    }

    void executeAll(gsl::span<protocol::ExecutionMessage::UniquePtr> inputs,
        std::function<void(Error::UniquePtr, std::vector<protocol::ExecutionMessage::UniquePtr>)>
            callback)
    {
        std::vector<protocol::ExecutionMessage::UniquePtr> results;
        for (auto& input : inputs)
        {
            finish(*input);
            results.emplace_back(std::move(input));
        }
        callback(nullptr, std::move(results));
    }

    void dmcExecuteTransactions(std::string /*contractAddress*/,
        gsl::span<protocol::ExecutionMessage::UniquePtr> inputs,
        std::function<void(Error::UniquePtr, std::vector<protocol::ExecutionMessage::UniquePtr>)>
            callback) override
    {
        executeAll(inputs, std::move(callback));
    }

    void executeTransactions(std::string /*contractAddress*/,
        gsl::span<protocol::ExecutionMessage::UniquePtr> inputs,
        std::function<void(Error::UniquePtr, std::vector<protocol::ExecutionMessage::UniquePtr>)>
            callback) override
    {
        executeAll(inputs, std::move(callback));
    }

private:
    bool m_gasCharged;
};

class ObservedKeyLocks : public scheduler::GraphKeyLocks
{
public:
    explicit ObservedKeyLocks(std::string counter) : m_counter(std::move(counter)) {}

    bool acquireKeyLock(std::string_view contract, std::string_view key,
        scheduler::ContextID contextID, scheduler::Seq seq) override
    {
        const auto acquired = GraphKeyLocks::acquireKeyLock(contract, key, contextID, seq);
        if (!acquired && contract == m_counter)
        {
            blocked = true;
        }
        return acquired;
    }

    std::atomic_bool blocked = false;

private:
    std::string m_counter;
};

class ObservedBlockExecutive : public scheduler::BlockExecutive
{
public:
    using BlockExecutive::BlockExecutive;

    void observeLocks(std::shared_ptr<ObservedKeyLocks> locks) { m_keyLocks = std::move(locks); }
};

class DmcTestStorage : public MockTransactionalStorage
{
public:
    DmcTestStorage() { m_storage = std::make_shared<storage::StateStorage>(nullptr, false); }

    void asyncGetRows(std::string_view table,
        ::ranges::any_view<std::string_view, ::ranges::category::input |
                                                 ::ranges::category::random_access |
                                                 ::ranges::category::sized>
            keys,
        std::function<void(Error::UniquePtr, std::vector<std::optional<storage::Entry>>)>
            callback) noexcept override
    {
        m_storage->asyncGetRows(table, keys, std::move(callback));
    }

    void asyncPrepare(const protocol::TwoPCParams&, const storage::TraverseStorageInterface& state,
        std::function<void(Error::Ptr, uint64_t, const std::string&)> callback) noexcept override
    {
        try
        {
            m_storage->merge(true, state);
        }
        catch (std::exception const& error)
        {
            callback(BCOS_ERROR_WITH_PREV_PTR(-1, "Could not merge test state", error), 0, "");
            return;
        }
        callback(nullptr, 0, "");
    }
};

template <class Result>
class CallbackResult
{
public:
    void complete(Result result)
    {
        if (!m_completed.exchange(true))
        {
            m_promise.set_value(std::move(result));
        }
    }

    Result get() { return m_promise.get_future().get(); }

private:
    std::promise<Result> m_promise;
    std::atomic_bool m_completed = false;
};

struct GasCharacterizationSchedulerFixture
{
    crypto::Hash::Ptr hashImpl = std::make_shared<crypto::Keccak256>();
    crypto::CryptoSuite::Ptr suite = std::make_shared<crypto::CryptoSuite>(
        hashImpl, std::make_shared<crypto::Secp256k1Crypto>(), nullptr);
    std::shared_ptr<bcostars::protocol::TransactionFactoryImpl> transactionFactory =
        std::make_shared<bcostars::protocol::TransactionFactoryImpl>(suite);
    protocol::BlockFactory::Ptr blockFactory =
        std::make_shared<bcostars::protocol::BlockFactoryImpl>(suite,
            std::make_shared<bcostars::protocol::BlockHeaderFactoryImpl>(suite), transactionFactory,
            std::make_shared<bcostars::protocol::TransactionReceiptFactoryImpl>(suite));
    crypto::KeyPairInterface::Ptr keyPair = suite->signatureImpl()->generateKeyPair();
    protocol::TransactionSubmitResultFactory::Ptr submitResultFactory =
        std::make_shared<protocol::TransactionSubmitResultFactoryImpl>();
    std::shared_ptr<MockTxPool1> txPool = std::make_shared<MockTxPool1>();

    struct Tx
    {
        std::string name;
        std::string to;
        std::string input;
        int64_t gasLimit = 0;
    };
    const std::vector<Tx> c_txs = {
        {"plain", c_plainTarget, "call"},
        {"system", c_systemTarget, "call"},
        {"systemDeploy", c_systemTarget, "deploy"},
        {"create", "", "init"},
        // signs for less than the chain's tx_gas_limit; this lane's budget ignores it
        {"capped", c_plainTarget, "call", c_cappedGasLimit},
    };

    struct BlockResult
    {
        protocol::BlockHeader::Ptr header;
        protocol::Block::Ptr block;
    };

    BlockResult executeNormalContracts(bool serial)
    {
        constexpr int64_t term = 1;
        constexpr auto version = static_cast<uint32_t>(protocol::BlockVersion::V3_18_0_VERSION);
        auto features = ledger::Features{};
        features.set(Flag::bugfix_evm_create2_delegatecall_staticcall_codecopy);
        auto ledger = std::make_shared<FeatureLedger>(features);
        const auto setupNumber = task::syncWait(ledger->getBlockNumber()) + 1;
        auto storage = std::make_shared<DmcTestStorage>();
        task::syncWait(bcos::ledger::writeToStorage(features, *storage, setupNumber));
        // The scheduler waits for code through the adapter during DELEGATECALL.
        auto schedulerPool = std::make_shared<IOServicePool>(1, "dmc-scheduler");
        auto executorPool = std::make_shared<IOServicePool>(2, "dmc-executor");
        auto messages = std::make_shared<executor::NativeExecutionMessageFactory>();
        auto factory = std::make_shared<executor::TransactionExecutorFactory>(ledger, txPool,
            nullptr, storage, messages, std::make_shared<storage::StateStorageFactory>(0), hashImpl,
            32, false, "executor1", executorPool);
        auto executor = std::make_shared<executor::SwitchExecutorManager>(factory, schedulerPool);
        boost::asio::io_context ioService;
        auto manager = std::make_shared<scheduler::ExecutorManager>(ioService);
        manager->addExecutor("executor1", executor);
        auto scheduler = std::make_shared<scheduler::SchedulerImpl>(manager, ledger, storage,
            messages, blockFactory, txPool, submitResultFactory, hashImpl, false, serial, term, 0,
            schedulerPool);

        const auto makeBlock = [&](protocol::BlockNumber number, const crypto::HashType& parent) {
            auto block = blockFactory->createBlock();
            auto header = block->blockHeader();
            header->setNumber(number);
            header->setVersion(version);
            header->setParentInfo({.blockNumber = number - 1, .blockHash = parent});
            header->calculateHash(*hashImpl);
            return block;
        };
        const auto append = [&](protocol::Block& block, std::string to, bytes input) {
            auto nonce = std::to_string(block.blockHeader()->number()) + "-" +
                         std::to_string(block.transactionsSize());
            block.appendTransaction(transactionFactory->createTransaction(0, std::move(to), input,
                nonce, setupNumber + 10, "chainID", "groupID", 400, *keyPair));
        };
        const auto execute = [](scheduler::BlockExecutive& executive) {
            auto completed = std::make_shared<
                CallbackResult<std::pair<Error::UniquePtr, protocol::BlockHeader::Ptr>>>();
            executive.asyncExecute(
                [completed](Error::UniquePtr error, protocol::BlockHeader::Ptr header, bool) {
                    completed->complete({std::move(error), std::move(header)});
                });
            auto [error, header] = completed->get();
            BOOST_REQUIRE_MESSAGE(!error, (error ? error->errorMessage() : ""));
            BOOST_REQUIRE(header);
            return header;
        };
        const auto commit = [&](protocol::BlockNumber number) {
            const protocol::TwoPCParams params{.number = number, .primaryKey = {}};
            auto prepared = std::make_shared<CallbackResult<Error::Ptr>>();
            executor->prepare(
                params, [prepared](Error::Ptr error) { prepared->complete(std::move(error)); });
            BOOST_REQUIRE(!prepared->get());
            ledger->commitSuccess(true);
            auto committed = std::make_shared<CallbackResult<Error::Ptr>>();
            executor->commit(
                params, [committed](Error::Ptr error) { committed->complete(std::move(error)); });
            BOOST_REQUIRE(!committed->get());
        };

        // The counter writes slot zero before calling a helper, so its first context
        // retains the slot lock when the second context arrives through the forwarding contract.
        constexpr std::string_view counter =
            "60005460010180600055600052"    // increment slot zero and save the result in memory
            "60006000600060006000355afa50"  // STATICCALL to the address in calldata, pop success
            "60206000f3";                   // return the counter
        constexpr std::string_view forward =
            "600060003660209003806020600037600060006000355af13d600060003e3d6000f3";
        constexpr std::string_view increment = "6000546001018060005560005260206000f3";
        constexpr std::string_view delegate =
            "60006000366020900380602060003760006000355af43d600060003e3d6000f3";
        constexpr std::string_view child = "602a60005260206000f3";
        const auto childInit = initCodeFor(child);
        // Copy the child's init code, CREATE2 with salt one, then return the address.
        const auto create2Factory =
            "601660186000396001601660006000f560005260206000f3" + toHex(childInit);

        auto setup = makeBlock(setupNumber, h256(setupNumber - 1));
        for (auto runtime : {counter, forward, std::string_view("00"), increment, delegate,
                 std::string_view(create2Factory)})
        {
            append(*setup, "", initCodeFor(runtime));
        }
        std::string gasPrice = "0x0";
        auto setupExecutive =
            std::make_shared<scheduler::SerialBlockExecutive>(setup, scheduler.get(), term,
                submitResultFactory, false, blockFactory, txPool, c_chainGasLimit, gasPrice, false);
        auto setupHeader = execute(*setupExecutive);
        auto setupReceipts = setup->receipts();
        BOOST_REQUIRE_EQUAL(setupReceipts.size(), 6);
        for (auto const& receipt : setupReceipts)
        {
            BOOST_REQUIRE_EQUAL(receipt->status(), 0);
            BOOST_REQUIRE_EQUAL(receipt->contractAddress().size(), 40);
        }
        const auto address = [&](size_t index) {
            return std::string(setupReceipts[index]->contractAddress());
        };
        commit(setupNumber);

        auto block = makeBlock(setupNumber + 1, setupHeader->hash());
        append(*block, address(0), addressWord(address(2)));
        append(*block, address(1), concat({addressWord(address(0)), addressWord(address(2))}));
        append(*block, address(4), addressWord(address(3)));
        append(*block, address(5), {});

        protocol::BlockHeader::Ptr header;
        if (serial)
        {
            auto executive = std::make_shared<scheduler::SerialBlockExecutive>(block,
                scheduler.get(), term, submitResultFactory, false, blockFactory, txPool,
                c_chainGasLimit, gasPrice, false);
            header = execute(*executive);
        }
        else
        {
            auto executive = std::make_shared<ObservedBlockExecutive>(block, scheduler.get(), term,
                submitResultFactory, false, blockFactory, txPool, c_chainGasLimit, gasPrice, false);
            auto locks = std::make_shared<ObservedKeyLocks>(address(0));
            executive->observeLocks(locks);
            header = execute(*executive);
            BOOST_CHECK(locks->blocked.load());
        }

        auto receipts = block->receipts();
        BOOST_REQUIRE_EQUAL(receipts.size(), 4);
        for (auto const& receipt : receipts)
        {
            BOOST_REQUIRE_EQUAL(
                receipt->status(), static_cast<int32_t>(protocol::TransactionStatus::None));
        }
        BOOST_CHECK(receipts[0]->output().toBytes() == uintWord(1));
        BOOST_CHECK(receipts[1]->output().toBytes() == uintWord(2));
        BOOST_CHECK(receipts[2]->output().toBytes() == uintWord(1));
        const auto childAddress =
            newCreate2EVMAddress(hashImpl, address(5), ref(childInit), u256{1});
        BOOST_CHECK(receipts[3]->output().toBytes() == addressWord(childAddress));
        auto childCode = std::make_shared<CallbackResult<std::pair<Error::Ptr, bytes>>>();
        executor->getCode(childAddress, [childCode](Error::Ptr error, bytes code) {
            childCode->complete({std::move(error), std::move(code)});
        });
        auto [codeError, code] = childCode->get();
        BOOST_REQUIRE(!codeError);
        BOOST_CHECK(code == fromHex(child));

        commit(setupNumber + 1);
        const std::string slotZero(32, '\0');
        const auto accountTable = [&](size_t index) {
            return ledger::account::hexAccountTableName(Address(address(index)));
        };
        auto [delegateError, delegateSlot] = storage->getRow(accountTable(4), slotZero);
        BOOST_REQUIRE(!delegateError);
        BOOST_REQUIRE(delegateSlot);
        BOOST_CHECK(delegateSlot->get() == h256(1).toRawString());
        auto [libraryError, librarySlot] = storage->getRow(accountTable(3), slotZero);
        BOOST_REQUIRE(!libraryError);
        BOOST_CHECK(!librarySlot);
        return {std::move(header), std::move(block)};
    }

    auto execute(protocol::Block::Ptr const& block, ledger::Features const& features, bool serial,
        std::string gasPrice, bool gasCharged)
    {
        auto ioServicePool = std::make_shared<IOServicePool>(1, "gas-char");
        boost::asio::io_context ioService;
        auto executorManager = std::make_shared<scheduler::ExecutorManager>(ioService);
        auto executor = std::make_shared<ChargingExecutor>(gasCharged);
        executorManager->addExecutor("executor1", executor);
        auto scheduler = std::make_shared<scheduler::SchedulerImpl>(executorManager,
            std::make_shared<FeatureLedger>(features), nullptr,
            std::make_shared<executor::NativeExecutionMessageFactory>(), blockFactory, txPool,
            submitResultFactory, hashImpl, false, false, serial, 0, ioServicePool);

        std::shared_ptr<scheduler::BlockExecutive> blockExecutive;
        if (serial)
        {
            blockExecutive = std::make_shared<scheduler::SerialBlockExecutive>(block,
                scheduler.get(), 0, submitResultFactory, false, blockFactory, txPool,
                static_cast<uint64_t>(c_chainGasLimit), gasPrice, false);
        }
        else
        {
            blockExecutive = std::make_shared<scheduler::BlockExecutive>(block, scheduler.get(), 0,
                submitResultFactory, false, blockFactory, txPool,
                static_cast<uint64_t>(c_chainGasLimit), gasPrice, false);
        }
        std::promise<protocol::BlockHeader::Ptr> executed;
        blockExecutive->asyncExecute(
            [&executed](Error::UniquePtr error, protocol::BlockHeader::Ptr header, bool) {
                BOOST_CHECK(!error);
                executed.set_value(std::move(header));
            });
        auto header = executed.get_future().get();
        BOOST_REQUIRE(header);
        return std::pair{std::move(header), std::move(executor)};
    }

    void run(std::string const& config, ledger::Features const& features, bool serial,
        Recorder& recorder)
    {
        auto block = blockFactory->createBlock();
        block->blockHeader()->setNumber(100);
        block->blockHeader()->calculateHash(*hashImpl);
        int nonce = 0;
        for (auto const& tx : c_txs)
        {
            auto input = bytes(tx.input.begin(), tx.input.end());
            block->appendTransaction(
                tx.gasLimit > 0 ?
                    transactionFactory->createTransaction(1, tx.to, input, std::to_string(nonce++),
                        200, "chainID", "groupID", 400, *keyPair, std::string{}, "0x0", "0x0",
                        tx.gasLimit) :
                    transactionFactory->createTransaction(0, tx.to, input, std::to_string(nonce++),
                        200, "chainID", "groupID", 400, *keyPair));
        }
        auto [header, executor] = execute(block, features, serial, "0x0", false);

        for (size_t i = 0; i < c_txs.size(); ++i)
        {
            auto receipt = block->receipts()[i];
            recorder.add(config, c_txs[i].name + ".budget",
                {.status = 0, .gasUsed = executor->budget(static_cast<int64_t>(i)), .digest = ""});
            recorder.add(config, c_txs[i].name,
                {.status = receipt->status(),
                    .gasUsed = lowBits(receipt->gasUsed()),
                    .digest = ""});
        }
        recorder.add(
            config, "block", {.status = 0, .gasUsed = lowBits(header->gasUsed()), .digest = ""});
    }

    void runAll(bool serial, Recorder& recorder)
    {
        for (unsigned mask = 0; mask < (1U << c_flags.size()); ++mask)
        {
            ledger::Features features;
            std::string name = "none";
            for (size_t i = 0; i < c_flags.size(); ++i)
            {
                if ((mask & (1U << i)) != 0)
                {
                    features.set(c_flags[i].second);
                    name += "+" + std::string(c_flags[i].first);
                }
            }
            run(name, features, serial, recorder);
        }
    }
};

// clang-format off
const std::vector<Row> c_expectedDmc = {
        {"none", "plain.budget", 0, 3000000, ""},
        {"none", "plain", 0, 1000, ""},
        {"none", "system.budget", 0, 3000000000, ""},
        {"none", "system", 0, 0, ""},
        {"none", "systemDeploy.budget", 0, 3000000000, ""},
        {"none", "systemDeploy", 0, 0, ""},
        {"none", "create.budget", 0, 3000000, ""},
        {"none", "create", 0, 1000, ""},
        {"none", "capped.budget", 0, 3000000, ""},
        {"none", "capped", 0, 1000, ""},
        {"none", "block", 0, 3000, ""},
        {"none+gascalc", "plain.budget", 0, 3000000, ""},
        {"none+gascalc", "plain", 0, 1000, ""},
        {"none+gascalc", "system.budget", 0, 3000000, ""},
        {"none+gascalc", "system", 0, 0, ""},
        {"none+gascalc", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc", "systemDeploy", 0, 0, ""},
        {"none+gascalc", "create.budget", 0, 3000000, ""},
        {"none+gascalc", "create", 0, 1000, ""},
        {"none+gascalc", "capped.budget", 0, 3000000, ""},
        {"none+gascalc", "capped", 0, 1000, ""},
        {"none+gascalc", "block", 0, 3000, ""},
        {"none+gasused", "plain.budget", 0, 3000000, ""},
        {"none+gasused", "plain", 0, 1000, ""},
        {"none+gasused", "system.budget", 0, 3000000000, ""},
        {"none+gasused", "system", 0, -2996999000, ""},
        {"none+gasused", "systemDeploy.budget", 0, 3000000000, ""},
        {"none+gasused", "systemDeploy", 0, -2996999000, ""},
        {"none+gasused", "create.budget", 0, 3000000, ""},
        {"none+gasused", "create", 0, 1000, ""},
        {"none+gasused", "capped.budget", 0, 3000000, ""},
        {"none+gasused", "capped", 0, 1000, ""},
        {"none+gasused", "block", 0, -5993995000, ""},
        {"none+gascalc+gasused", "plain.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "plain", 0, 1000, ""},
        {"none+gascalc+gasused", "system.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "system", 0, 1000, ""},
        {"none+gascalc+gasused", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "systemDeploy", 0, 1000, ""},
        {"none+gascalc+gasused", "create.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "create", 0, 1000, ""},
        {"none+gascalc+gasused", "capped.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "capped", 0, 1000, ""},
        {"none+gascalc+gasused", "block", 0, 5000, ""},
        {"none+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+dmcDeploy", "plain", 0, 1000, ""},
        {"none+dmcDeploy", "system.budget", 0, 3000000000, ""},
        {"none+dmcDeploy", "system", 0, 0, ""},
        {"none+dmcDeploy", "systemDeploy.budget", 0, 3000000000, ""},
        {"none+dmcDeploy", "systemDeploy", 0, -2996999000, ""},
        {"none+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+dmcDeploy", "create", 0, 1000, ""},
        {"none+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+dmcDeploy", "capped", 0, 1000, ""},
        {"none+dmcDeploy", "block", 0, -2996996000, ""},
        {"none+gascalc+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "plain", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "system.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "system", 0, 0, ""},
        {"none+gascalc+dmcDeploy", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "systemDeploy", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "create", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "capped", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "block", 0, 4000, ""},
        {"none+gasused+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+gasused+dmcDeploy", "plain", 0, 1000, ""},
        {"none+gasused+dmcDeploy", "system.budget", 0, 3000000000, ""},
        {"none+gasused+dmcDeploy", "system", 0, -2996999000, ""},
        {"none+gasused+dmcDeploy", "systemDeploy.budget", 0, 3000000000, ""},
        {"none+gasused+dmcDeploy", "systemDeploy", 0, -2996999000, ""},
        {"none+gasused+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+gasused+dmcDeploy", "create", 0, 1000, ""},
        {"none+gasused+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+gasused+dmcDeploy", "capped", 0, 1000, ""},
        {"none+gasused+dmcDeploy", "block", 0, -5993995000, ""},
        {"none+gascalc+gasused+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "plain", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "system.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "system", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "systemDeploy", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "create", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "capped", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "block", 0, 5000, ""},
};
// clang-format on

// clang-format off
const std::vector<Row> c_expectedSerial = {
        {"none", "plain.budget", 0, 3000000, ""},
        {"none", "plain", 0, 1000, ""},
        {"none", "system.budget", 0, 3000000000, ""},
        {"none", "system", 0, 0, ""},
        {"none", "systemDeploy.budget", 0, 3000000000, ""},
        {"none", "systemDeploy", 0, 0, ""},
        {"none", "create.budget", 0, 3000000, ""},
        {"none", "create", 0, 1000, ""},
        {"none", "capped.budget", 0, 3000000, ""},
        {"none", "capped", 0, 1000, ""},
        {"none", "block", 0, 3000, ""},
        {"none+gascalc", "plain.budget", 0, 3000000, ""},
        {"none+gascalc", "plain", 0, 1000, ""},
        {"none+gascalc", "system.budget", 0, 3000000, ""},
        {"none+gascalc", "system", 0, 0, ""},
        {"none+gascalc", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc", "systemDeploy", 0, 0, ""},
        {"none+gascalc", "create.budget", 0, 3000000, ""},
        {"none+gascalc", "create", 0, 1000, ""},
        {"none+gascalc", "capped.budget", 0, 3000000, ""},
        {"none+gascalc", "capped", 0, 1000, ""},
        {"none+gascalc", "block", 0, 3000, ""},
        {"none+gasused", "plain.budget", 0, 3000000, ""},
        {"none+gasused", "plain", 0, 1000, ""},
        {"none+gasused", "system.budget", 0, 3000000000, ""},
        {"none+gasused", "system", 0, -2996999000, ""},
        {"none+gasused", "systemDeploy.budget", 0, 3000000000, ""},
        {"none+gasused", "systemDeploy", 0, -2996999000, ""},
        {"none+gasused", "create.budget", 0, 3000000, ""},
        {"none+gasused", "create", 0, 1000, ""},
        {"none+gasused", "capped.budget", 0, 3000000, ""},
        {"none+gasused", "capped", 0, 1000, ""},
        {"none+gasused", "block", 0, -5993995000, ""},
        {"none+gascalc+gasused", "plain.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "plain", 0, 1000, ""},
        {"none+gascalc+gasused", "system.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "system", 0, 1000, ""},
        {"none+gascalc+gasused", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "systemDeploy", 0, 1000, ""},
        {"none+gascalc+gasused", "create.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "create", 0, 1000, ""},
        {"none+gascalc+gasused", "capped.budget", 0, 3000000, ""},
        {"none+gascalc+gasused", "capped", 0, 1000, ""},
        {"none+gascalc+gasused", "block", 0, 5000, ""},
        {"none+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+dmcDeploy", "plain", 0, 1000, ""},
        {"none+dmcDeploy", "system.budget", 0, 3000000000, ""},
        {"none+dmcDeploy", "system", 0, 0, ""},
        {"none+dmcDeploy", "systemDeploy.budget", 0, 3000000000, ""},
        {"none+dmcDeploy", "systemDeploy", 0, -2996999000, ""},
        {"none+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+dmcDeploy", "create", 0, 1000, ""},
        {"none+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+dmcDeploy", "capped", 0, 1000, ""},
        {"none+dmcDeploy", "block", 0, -2996996000, ""},
        {"none+gascalc+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "plain", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "system.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "system", 0, 0, ""},
        {"none+gascalc+dmcDeploy", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "systemDeploy", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "create", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+gascalc+dmcDeploy", "capped", 0, 1000, ""},
        {"none+gascalc+dmcDeploy", "block", 0, 4000, ""},
        {"none+gasused+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+gasused+dmcDeploy", "plain", 0, 1000, ""},
        {"none+gasused+dmcDeploy", "system.budget", 0, 3000000000, ""},
        {"none+gasused+dmcDeploy", "system", 0, -2996999000, ""},
        {"none+gasused+dmcDeploy", "systemDeploy.budget", 0, 3000000000, ""},
        {"none+gasused+dmcDeploy", "systemDeploy", 0, -2996999000, ""},
        {"none+gasused+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+gasused+dmcDeploy", "create", 0, 1000, ""},
        {"none+gasused+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+gasused+dmcDeploy", "capped", 0, 1000, ""},
        {"none+gasused+dmcDeploy", "block", 0, -5993995000, ""},
        {"none+gascalc+gasused+dmcDeploy", "plain.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "plain", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "system.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "system", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "systemDeploy.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "systemDeploy", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "create.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "create", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "capped.budget", 0, 3000000, ""},
        {"none+gascalc+gasused+dmcDeploy", "capped", 0, 1000, ""},
        {"none+gascalc+gasused+dmcDeploy", "block", 0, 5000, ""},
};
// clang-format on
}  // namespace

BOOST_FIXTURE_TEST_SUITE(GasCharacterization_SchedulerTest, GasCharacterizationSchedulerFixture)

BOOST_AUTO_TEST_CASE(dmcBlockUnderEachConfiguration)
{
    Recorder recorder;
    runAll(false, recorder);
    recorder.check(c_expectedDmc);
}

BOOST_AUTO_TEST_CASE(serialBlockUnderEachConfiguration)
{
    Recorder recorder;
    runAll(true, recorder);
    recorder.check(c_expectedSerial);
}

BOOST_AUTO_TEST_CASE(nativeDmcMatchesSerial)
{
    // Direct counter update, forwarded update, DELEGATECALL, CREATE2.
    constexpr std::array<uint64_t, 4> expectedGas = {9752, 12420, 9792, 32272};
    const auto serial = executeNormalContracts(true);
    const auto dmc = executeNormalContracts(false);

    BOOST_CHECK_EQUAL(dmc.header->stateRoot(), serial.header->stateRoot());
    BOOST_CHECK(dmc.header->stateRoot() != crypto::HashType{});
    BOOST_CHECK_EQUAL(dmc.header->receiptsRoot(), serial.header->receiptsRoot());
    BOOST_CHECK_EQUAL(dmc.header->gasUsed(), serial.header->gasUsed());
    BOOST_CHECK_EQUAL(serial.header->gasUsed(), u256{64236});
    for (size_t index = 0; index < expectedGas.size(); ++index)
    {
        const auto serialReceipt = serial.block->receipts()[index];
        const auto dmcReceipt = dmc.block->receipts()[index];
        BOOST_TEST_INFO_SCOPE("transaction " << index);
        BOOST_CHECK_EQUAL(serialReceipt->gasUsed(), u256{expectedGas[index]});
        BOOST_CHECK_EQUAL(dmcReceipt->gasUsed(), serialReceipt->gasUsed());
    }
}

BOOST_AUTO_TEST_CASE(web3ReceiptPriceCommitsOnlyAfterTheFlagAndMinimumVersion)
{
    ledger::Features defaultGenesis;
    defaultGenesis.setGenesisFeatures(protocol::BlockVersion::V3_18_0_VERSION);
    BOOST_CHECK(!defaultGenesis.get(Flag::bugfix_v0_web3_receipt_gas_price));

    // Legacy signed transfer to 0x5001, chain 20200, nonce 0, gas price 7.
    auto raw = fromHex(
        "f86180078252089400000000000000000000000000000000000050018080829df3"
        "a0a770fb3662f70184b35626bf9e9ad6461fc4c8fc3e29e86fc3dc0df487296dc5"
        "a0251c3f74243f277349c356c2b511512e5d17e14c99fc12999bf2981a386e3803");
    auto web3 = rpc::decodeWeb3RawTransaction(ref(raw), *hashImpl);
    auto native = transactionFactory->createTransaction(
        0, c_plainTarget, bytes{}, "1", 200, "chainID", "groupID", 400, *keyPair);
    auto const executeWith = [&](protocol::BlockVersion version, bool flag, bool paid) {
        ledger::Features features;
        if (flag)
        {
            features.set(Flag::bugfix_v0_web3_receipt_gas_price);
        }
        auto block = blockFactory->createBlock();
        block->blockHeader()->setNumber(100);
        block->blockHeader()->setVersion(static_cast<uint32_t>(version));
        block->blockHeader()->calculateHash(*hashImpl);
        block->appendTransaction(web3);
        block->appendTransaction(native);
        auto [header, executor] = execute(block, features, true, "0x7", paid);
        BOOST_REQUIRE_EQUAL(block->receiptsSize(), 2);
        BOOST_CHECK_EQUAL(
            header->receiptsRoot().hex(), block->calculateReceiptRoot(*hashImpl).hex());
        return std::pair{std::move(header), std::move(block)};
    };
    auto const [oldHeader, oldBlock] =
        executeWith(protocol::BlockVersion::V3_18_0_VERSION, false, true);
    auto const [earlyHeader, earlyBlock] =
        executeWith(protocol::BlockVersion::V3_17_0_VERSION, true, true);
    auto const [pricedHeader, pricedBlock] =
        executeWith(protocol::BlockVersion::V3_18_0_VERSION, true, true);
    auto const [unbilledHeader, unbilledBlock] =
        executeWith(protocol::BlockVersion::V3_18_0_VERSION, true, false);

    BOOST_CHECK_EQUAL(web3->version(), 0);
    auto old = oldBlock->receipts();
    auto priced = pricedBlock->receipts();
    auto unbilled = unbilledBlock->receipts();
    BOOST_CHECK_EQUAL(old[0]->version(), 0);
    BOOST_CHECK(old[0]->effectiveGasPrice().empty());
    BOOST_CHECK_EQUAL(oldHeader->receiptsRoot().hex(), earlyHeader->receiptsRoot().hex());
    BOOST_CHECK_EQUAL(priced[0]->version(), 1);
    BOOST_CHECK_EQUAL(priced[0]->effectiveGasPrice(), "0x7");
    BOOST_CHECK_EQUAL(unbilled[0]->version(), 1);
    BOOST_CHECK_EQUAL(unbilled[0]->effectiveGasPrice(), "0x0");
    BOOST_CHECK_NE(pricedHeader->receiptsRoot().hex(), oldHeader->receiptsRoot().hex());
    BOOST_CHECK_NE(pricedHeader->receiptsRoot().hex(), unbilledHeader->receiptsRoot().hex());
    BOOST_CHECK_EQUAL(pricedHeader->txsRoot().hex(), oldHeader->txsRoot().hex());
    BOOST_CHECK_EQUAL(pricedHeader->stateRoot().hex(), oldHeader->stateRoot().hex());
    BOOST_CHECK_EQUAL(priced[0]->gasUsed(), old[0]->gasUsed());
    BOOST_CHECK_EQUAL(priced[1]->hash().hex(), old[1]->hash().hex());
    BOOST_CHECK_EQUAL(priced[1]->version(), 0);

    auto expected = blockFactory->receiptFactory()->createReceipt2(
        c_frameCost, "", {}, 0, {}, 100, "0x7", protocol::TransactionVersion::V1_VERSION);
    BOOST_CHECK_EQUAL(priced[0]->hash().hex(), expected->hash().hex());
    auto receiptBlock = blockFactory->createBlock();
    receiptBlock->appendReceipt(expected);
    auto expectedNative =
        blockFactory->receiptFactory()->createReceipt(c_frameCost, "", {}, 0, {}, 100);
    BOOST_CHECK_EQUAL(old[1]->hash().hex(), expectedNative->hash().hex());
    receiptBlock->appendReceipt(std::move(expectedNative));
    BOOST_CHECK_EQUAL(
        pricedHeader->receiptsRoot().hex(), receiptBlock->calculateReceiptRoot(*hashImpl).hex());

    bytes encoded;
    old[0]->encode(encoded);
    auto decoded = blockFactory->receiptFactory()->createReceipt(encoded);
    BOOST_CHECK_EQUAL(decoded->version(), 0);
    BOOST_CHECK(decoded->effectiveGasPrice().empty());
    BOOST_CHECK_EQUAL(decoded->hash().hex(), old[0]->hash().hex());
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
