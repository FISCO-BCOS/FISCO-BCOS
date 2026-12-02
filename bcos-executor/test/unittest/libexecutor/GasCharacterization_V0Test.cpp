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
 * @brief Gas characterization of executor_version 0, driven both ways the scheduler drives it:
 *        serial (executeTransactions, nested frames resolved inside the executor) and DMC
 *        (dmcExecuteTransaction, nested frames handed back and re-sent the way DmcExecutor
 *        does). Pins what each transaction of a fixed script costs under each feature
 *        configuration before the gas rules move into FiscoGasPolicy
 *        (docs/adr/0012-gas-metering-policy-per-lane.md, section "特征测试（PR 1）").
 *
 * gasUsed is the budget minus what the executor hands back, which is what BlockExecutive
 * records for a transaction not sent to a system contract. The budget is the chain's
 * tx_gas_limit whatever the transaction signed for, so the script's capped step is a v1 step;
 * the scheduler's own arithmetic is pinned by GasCharacterization_SchedulerTest.
 *
 * Regenerate the tables only for an intended behaviour change:
 *   GAS_CHARACTERIZATION_RECORD=1 test-bcos-executor --run_test=GasCharacterization_V0Test
 */
#include "bcos-crypto/ChecksumAddress.h"
#include "bcos-framework/executor/ExecutionMessage.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/protocol/Protocol.h"
#include "bcos-framework/testutils/GasCharacterization.h"
#include "evmone/compat/CompatExecutorSmokeHarness.h"
#include <boost/test/unit_test.hpp>
#include <stack>

namespace bcos::test
{
namespace
{
using namespace gas_characterization;

constexpr std::string_view c_sender = "11ac3ca85a307ae2aff614e83949ab691ba019c5";
constexpr uint64_t c_senderInitialBalance = 1'000'000;

// The flags behind the gas rule fields this lane reads (ADR 0012, section "FiscoGasRules 字段").
// The block version is the remaining input: 3.1.0 moves the GASLIMIT value and the built-in
// precompile charge, 3.2.0 the VM schedule and the code size limit.
const std::vector<std::pair<std::string_view, Flag>> c_flags = {
    {"intrinsic", Flag::bugfix_tx_intrinsic_gas},
    {"balance", Flag::feature_balance},
    {"cancun", Flag::feature_evm_cancun},
    {"prague", Flag::feature_evm_prague},
    {"osaka", Flag::feature_evm_osaka},
    {"storageStatus", Flag::bugfix_evm_storage_status},
    {"exceptionGasUsed", Flag::bugfix_evm_exception_gas_used},
};
const std::vector<std::pair<std::string_view, protocol::BlockVersion>> c_olderVersions = {
    {"v3.0", protocol::BlockVersion::V3_0_VERSION},
    {"v3.1", protocol::BlockVersion::V3_1_VERSION},
    {"v3.2", protocol::BlockVersion::V3_2_VERSION},
};

// Append new IDs; the removed EIP-2929 configurations reserve their original block numbers.
constexpr std::array<std::string_view, 28> c_configBlockIDs = {
    "none",
    "none+intrinsic",
    "none+balance",
    "none+cancun",
    "none+prague",
    "none+osaka",
    "none+storageStatus",
    "none+eip2929",
    "none+exceptionGasUsed",
    "none+intrinsic+balance",
    "none+intrinsic+cancun",
    "none+intrinsic+prague",
    "none+intrinsic+osaka",
    "none+intrinsic+storageStatus",
    "none+intrinsic+eip2929",
    "none+intrinsic+exceptionGasUsed",
    "genesis",
    "genesis-intrinsic",
    "genesis+balance",
    "genesis+cancun",
    "genesis+prague",
    "genesis+osaka",
    "genesis-storageStatus",
    "genesis+eip2929",
    "genesis-exceptionGasUsed",
    "v3.0:none",
    "v3.1:none",
    "v3.2:none",
};

enum class Mode : uint8_t
{
    serial,
    dmc
};

struct GasCharacterizationV0Fixture : CompatExecutorSmokeFixture
{
    // A fresh chain at the given block, with the sender funded for the value transfer.
    ExecutorSmokeEnv chain(Config const& config, protocol::BlockNumber number)
    {
        BOOST_REQUIRE(!config.features.get(Flag::feature_evm_address));
        auto env = buildExecutorWithFeatures(config.features);
        seedBalance(env, c_sender, c_senderInitialBalance);
        openBlock(env, config, number);
        return env;
    }

    void seedBalance(ExecutorSmokeEnv& env, std::string_view address, uint64_t balance)
    {
        const auto tableName =
            ledger::account::accountTableName(address, ledger::account::AddressTableMode::Hex);
        std::promise<bool> created;
        env.storage->asyncCreateTable(tableName, std::string(executor::STORAGE_VALUE),
            [&created](Error::UniquePtr&& error, std::optional<storage::Table>&& table) {
                created.set_value(!error && table.has_value());
            });
        BOOST_REQUIRE(created.get_future().get());
        std::promise<bool> funded;
        env.storage->asyncSetRow(tableName, executor::ACCOUNT_BALANCE,
            storage::Entry(std::to_string(balance)),
            [&funded](Error::UniquePtr&& error) { funded.set_value(!error); });
        BOOST_REQUIRE(funded.get_future().get());
    }

    void openBlock(ExecutorSmokeEnv& env, Config const& config, protocol::BlockNumber number)
    {
        task::syncWait(ledger::writeToStorage(config.features, *env.storage, number));
        auto blockHeader = std::make_shared<bcostars::protocol::BlockHeaderImpl>();
        blockHeader->setNumber(number);
        blockHeader->setVersion(static_cast<uint32_t>(config.version));
        blockHeader->setParentInfo({.blockNumber = number - 1, .blockHash = h256(number - 1)});
        ledger->setBlockNumber(number - 1);
        blockHeader->calculateHash(*cryptoSuite->hashImpl());
        std::promise<Error::UniquePtr> next;
        env.executor->nextBlockHeader(
            0, blockHeader, [&next](Error::UniquePtr error) { next.set_value(std::move(error)); });
        BOOST_REQUIRE(!next.get_future().get());
    }

    void commitBlock(ExecutorSmokeEnv& env, protocol::BlockNumber number)
    {
        protocol::TwoPCParams params{};
        params.number = number;
        std::promise<Error::Ptr> prepared;
        env.executor->prepare(
            params, [&prepared](Error::Ptr error) { prepared.set_value(std::move(error)); });
        BOOST_REQUIRE(!prepared.get_future().get());
        ledger->setBlockNumber(number);
        std::promise<Error::Ptr> committed;
        env.executor->commit(
            params, [&committed](Error::Ptr error) { committed.set_value(std::move(error)); });
        BOOST_REQUIRE(!committed.get_future().get());
    }

    u256 committedBalance(ExecutorSmokeEnv& env, std::string_view address)
    {
        const auto tableName =
            ledger::account::accountTableName(address, ledger::account::AddressTableMode::Hex);
        auto [error, entry] = env.storage->getRow(tableName, executor::ACCOUNT_BALANCE);
        BOOST_REQUIRE(!error);
        return entry ? u256(std::string(entry->get())) : u256(0);
    }

    // the message BlockExecutive::buildMessage hands the executor for a transaction
    NativeExecutionMessage::UniquePtr message(Step const& step, Addresses const& addresses,
        int64_t contextID, protocol::BlockNumber number)
    {
        auto params = std::make_unique<NativeExecutionMessage>();
        params->setType(NativeExecutionMessage::MESSAGE);
        params->setContextID(contextID);
        params->setSeq(0);
        params->setDepth(0);
        params->setOrigin(std::string(c_sender));
        params->setFrom(std::string(c_sender));
        if (step.target.empty())
        {
            params->setCreate(true);
            params->setTo(newEVMAddress(hashImpl, number, contextID, 0));
        }
        else
        {
            params->setTo(resolve(step.target, addresses));
        }
        params->setStaticCall(false);
        params->setGasAvailable(c_chainGasLimit);
        params->setData(step.input(addresses));
        if (!step.value.empty())
        {
            params->setValue(step.value);
        }
        return params;
    }

    protocol::ExecutionMessage::UniquePtr serial(
        ExecutorSmokeEnv& env, NativeExecutionMessage::UniquePtr params)
    {
        std::vector<protocol::ExecutionMessage::UniquePtr> inputs;
        inputs.emplace_back(std::move(params));
        std::promise<std::vector<protocol::ExecutionMessage::UniquePtr>> promise;
        env.executor->executeTransactions(protocol::SERIAL_EXECUTIVE_FLOW_ADDRESS, inputs,
            [&promise](Error::UniquePtr error,
                std::vector<protocol::ExecutionMessage::UniquePtr> outputs) {
                BOOST_CHECK(!error);
                promise.set_value(std::move(outputs));
            });
        auto outputs = promise.get_future().get();
        BOOST_REQUIRE_EQUAL(outputs.size(), 1U);
        return std::move(outputs.front());
    }

    bytes code(ExecutorSmokeEnv& env, std::string_view address)
    {
        std::promise<bytes> promise;
        env.executor->getCode(address, [&promise](Error::Ptr error, bytes code) {
            BOOST_CHECK(!error);
            promise.set_value(std::move(code));
        });
        return promise.get_future().get();
    }

    // DmcExecutor's handling of one transaction's messages in miniature, both protocols: the
    // original (handleExecutiveMessage) and, under bugfix_dmc_revert, the one with PRE_FINISH
    // and a revert stack (handleExecutiveMessageV2). A MESSAGE out of the executor is a nested
    // frame, sent at the next seq (a creation gets its address first). Without PRE_FINISH a
    // FINISHED or REVERT pops the call stack and goes back to the caller's seq. With it a
    // finished child answers PRE_FINISH and stays open; when the transaction's frame finishes,
    // every open child gets a FINISHED to commit, and a REVERT reaching a frame with an open
    // child first goes to that child to roll it back. Every message goes out without key locks:
    // DmcExecutor sends the locks other contexts hold, and there is no other context here.
    protocol::ExecutionMessage::UniquePtr dmc(ExecutorSmokeEnv& env,
        NativeExecutionMessage::UniquePtr params, protocol::BlockNumber number, bool preFinish)
    {
        std::stack<int64_t> callStack;
        std::stack<std::pair<int64_t, std::string>> revertStack;
        callStack.push(0);
        if (preFinish)
        {
            revertStack.push({0, std::string(params->to())});
        }
        int64_t currentSeq = 1;
        protocol::ExecutionMessage::UniquePtr next = std::move(params);
        const auto sendToChild = [&revertStack](protocol::ExecutionMessage& message) {
            auto [seq, to] = revertStack.top();
            revertStack.pop();
            message.setSeq(seq);
            message.setFrom(std::string(message.to()));
            message.setTo(to);
            message.setCreate(false);
        };
        while (true)
        {
            next->setKeyLocks({});
            auto result = dmcExecute(
                *env.executor, std::unique_ptr<NativeExecutionMessage>(
                                   static_cast<NativeExecutionMessage*>(next.release())));
            switch (result->type())
            {
            case protocol::ExecutionMessage::MESSAGE:
                if (result->data().toBytes() == protocol::GET_CODE_INPUT_BYTES)
                {
                    // the frame asks for another contract's code (EIP-7702 resolution from
                    // Prague on); the scheduler answers on the frame's own seq
                    if (!preFinish)
                    {
                        ++currentSeq;
                    }
                    result->setData(code(env, result->delegateCallAddress()));
                    result->setType(preFinish ? protocol::ExecutionMessage::PRE_FINISH :
                                                protocol::ExecutionMessage::FINISHED);
                    result->setSeq(callStack.top());
                    result->setCreate(false);
                    break;
                }
                // not implemented here: CREATE2 addresses and delegate-call code fetches
                BOOST_REQUIRE(!result->createSalt() && !result->delegateCall());
                if (result->to().empty())
                {
                    result->setTo(newEVMAddress(hashImpl, number, result->contextID(), currentSeq));
                }
                callStack.push(currentSeq);
                if (preFinish)
                {
                    revertStack.push({currentSeq, std::string(result->to())});
                }
                result->setSeq(currentSeq++);
                break;
            case protocol::ExecutionMessage::PRE_FINISH:
                BOOST_REQUIRE(preFinish);
                callStack.pop();
                BOOST_REQUIRE(!callStack.empty());
                result->setSeq(callStack.top());
                result->setCreate(false);
                break;
            case protocol::ExecutionMessage::FINISHED:
                if (!preFinish)
                {
                    callStack.pop();
                    if (callStack.empty())
                    {
                        return result;
                    }
                    result->setSeq(callStack.top());
                    result->setCreate(false);
                    break;
                }
                if (revertStack.empty() || revertStack.top().first == 0)
                {
                    return result;
                }
                sendToChild(*result);
                break;
            case protocol::ExecutionMessage::REVERT:
                if (preFinish && !revertStack.empty())
                {
                    if (callStack.top() < revertStack.top().first)
                    {
                        sendToChild(*result);
                        break;
                    }
                    if (callStack.top() == revertStack.top().first)
                    {
                        revertStack.pop();
                    }
                }
                callStack.pop();
                if (callStack.empty())
                {
                    return result;
                }
                result->setSeq(callStack.top());
                result->setCreate(false);
                break;
            default:
                BOOST_FAIL("unexpected message type " << static_cast<int>(result->type()));
            }
            next = std::move(result);
        }
    }

    void run(Mode mode, Config const& config, protocol::BlockNumber number, Recorder& recorder)
    {
        auto env = chain(config, number);
        Addresses addresses;
        int64_t contextID = 0;
        for (auto const& step : script())
        {
            if (step.lane == Step::Lane::v1)
            {
                continue;
            }
            auto params = message(step, addresses, contextID++, number);
            auto result = mode == Mode::serial ? serial(env, std::move(params)) :
                                                 dmc(env, std::move(params), number,
                                                     config.features.get(Flag::bugfix_dmc_revert));
            auto const address = std::string(result->newEVMContractAddress());
            if (!address.empty())
            {
                addresses.emplace(step.name, address);
            }
            recorder.add(config.name, step.name,
                {.status = result->status(),
                    .gasUsed = c_chainGasLimit - result->gasAvailable(),
                    .digest = digest(result->data(), address)});
        }
    }

    void runAll(Mode mode, protocol::BlockNumber firstBlock, Recorder& recorder)
    {
        for (auto const& config : configs(c_flags, c_olderVersions))
        {
            // With feature_evm_prague on and bugfix_evm_create2_delegatecall_staticcall_codecopy
            // off, evmone's EIP-7702 check on every CALL/STATICCALL hands copyCode an
            // uninitialized 23-byte buffer, and the old copyCode branch (EVMHostInterface.cpp)
            // stores that buffer as the calling contract's code. Under DMC the next call into
            // the contract runs it, so the status changes from run to run. Serial execution
            // reads the original code hash from a block-level cache until the block ends, so
            // the serial table keeps these configurations: the script runs in one block.
            if (mode == Mode::dmc && config.features.get(Flag::feature_evm_prague) &&
                !config.features.get(Flag::bugfix_evm_create2_delegatecall_staticcall_codecopy))
            {
                continue;
            }
            run(mode, config, blockNumberFor(config.name, c_configBlockIDs, firstBlock), recorder);
        }
    }
};

// clang-format off
const std::vector<Row> c_expectedSerial = {
        {"none", "store", 0, 164, "b7f8c14f6bfdb31a"},
        {"none", "store2", 0, 284, "52a957815b9a67b7"},
        {"none", "revert", 0, 224, "b5e1d28f3567d77b"},
        {"none", "invalid", 0, 44, "4283c54191bd8f33"},
        {"none", "loop", 0, 104, "ada03a4694d6654d"},
        {"none", "gaslimit", 0, 204, "53fb33f1e474c58a"},
        {"none", "proxy", 0, 664, "d654d12805fdb0bf"},
        {"none", "caller", 0, 484, "4b730a560efdb911"},
        {"none", "factory", 0, 564, "fadc94d6e464dd88"},
        {"none", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none", "deploy.depositPricey", 0, 660486, "71844c55f54ba8bc"},
        {"none", "deploy.initRevert", 16, 6, ""},
        {"none", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none", "store.add", 0, 5009, ""},
        {"none", "store.modify", 0, 5009, ""},
        {"none", "store.same", 0, 5009, ""},
        {"none", "store.delete", 0, 5009, ""},
        {"none", "store.readd", 0, 5009, ""},
        {"none", "store2.addDelete", 0, 10018, ""},
        {"none", "store2.addModify", 0, 10018, ""},
        {"none", "store2.modifyRestore", 0, 10018, ""},
        {"none", "call.revert", 16, 18, "beced09521047d05"},
        {"none", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none", "pre.ecrecover", 0, 5680, ""},
        {"none", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"none", "nested.create", 0, 34057, "6c962c8ea1a30e4e"},
        {"none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+intrinsic", "store", 0, 54668, "5321b1ac99cdada9"},
        {"none+intrinsic", "store2", 0, 55952, "eca9b0637a1bcaa4"},
        {"none+intrinsic", "revert", 0, 55328, "00a5da6db071ca27"},
        {"none+intrinsic", "invalid", 0, 53408, "449b11d12a8a0c64"},
        {"none+intrinsic", "loop", 0, 54044, "99dc802aef8532ca"},
        {"none+intrinsic", "gaslimit", 0, 55112, "572ffdd294240d63"},
        {"none+intrinsic", "proxy", 0, 60008, "f8ec5cc645099497"},
        {"none+intrinsic", "caller", 0, 58064, "dd1ad8ac2a6f80a6"},
        {"none+intrinsic", "factory", 0, 58952, "9d24a74f595c9398"},
        {"none+intrinsic", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic", "store.add", 0, 26149, ""},
        {"none+intrinsic", "store.modify", 0, 26149, ""},
        {"none+intrinsic", "store.same", 0, 26149, ""},
        {"none+intrinsic", "store.delete", 0, 26137, ""},
        {"none+intrinsic", "store.readd", 0, 26149, ""},
        {"none+intrinsic", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"none+intrinsic", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"none+intrinsic", "nested.create", 0, 73057, "ca1572ebed41f2a9"},
        {"none+intrinsic", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+balance", "store", 0, 164, "b72d3ccee78eef55"},
        {"none+balance", "store2", 0, 284, "5a9855f635dfab25"},
        {"none+balance", "revert", 0, 224, "4c4df0305d6ea4e4"},
        {"none+balance", "invalid", 0, 44, "152eb191c952d688"},
        {"none+balance", "loop", 0, 104, "620ba82fd8d11aa0"},
        {"none+balance", "gaslimit", 0, 204, "f54781359f27aec5"},
        {"none+balance", "proxy", 0, 664, "a29074977a46a03c"},
        {"none+balance", "caller", 0, 484, "af87410b53465b23"},
        {"none+balance", "factory", 0, 564, "c2a16804182941bb"},
        {"none+balance", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+balance", "deploy.depositPricey", 0, 660486, "7666d6e5522ff238"},
        {"none+balance", "deploy.initRevert", 16, 6, ""},
        {"none+balance", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+balance", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+balance", "transfer.value", 15, 21000, "8bb3f8f0805a3d18"},
        {"none+balance", "store.add", 0, 5009, ""},
        {"none+balance", "store.modify", 0, 5009, ""},
        {"none+balance", "store.same", 0, 5009, ""},
        {"none+balance", "store.delete", 0, 5009, ""},
        {"none+balance", "store.readd", 0, 5009, ""},
        {"none+balance", "store2.addDelete", 0, 10018, ""},
        {"none+balance", "store2.addModify", 0, 10018, ""},
        {"none+balance", "store2.modifyRestore", 0, 10018, ""},
        {"none+balance", "call.revert", 16, 18, "beced09521047d05"},
        {"none+balance", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+balance", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+balance", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+balance", "pre.ecrecover", 0, 5680, ""},
        {"none+balance", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+balance", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+balance", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+balance", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+balance", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+balance", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+balance", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+balance", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+balance", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+balance", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+balance", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+balance", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+balance", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"none+balance", "nested.create", 0, 34057, "eff5f217992ffbe5"},
        {"none+balance", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+balance", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+cancun", "store", 0, 164, "4e7ce0d5c586c752"},
        {"none+cancun", "store2", 0, 284, "4f5d4beb7ed6598b"},
        {"none+cancun", "revert", 0, 224, "00fc3a5765b9aaeb"},
        {"none+cancun", "invalid", 0, 44, "da9b4f28417cc6ce"},
        {"none+cancun", "loop", 0, 104, "af27c5cb6d7387fe"},
        {"none+cancun", "gaslimit", 0, 204, "ef075249751be2b0"},
        {"none+cancun", "proxy", 0, 664, "3d3d7170b0e8b73c"},
        {"none+cancun", "caller", 0, 484, "aef699cb61aa3059"},
        {"none+cancun", "factory", 0, 564, "b389efde0c587108"},
        {"none+cancun", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+cancun", "deploy.depositPricey", 0, 660486, "af82fa918f58db31"},
        {"none+cancun", "deploy.initRevert", 16, 6, ""},
        {"none+cancun", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+cancun", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+cancun", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+cancun", "store.add", 0, 5009, ""},
        {"none+cancun", "store.modify", 0, 5009, ""},
        {"none+cancun", "store.same", 0, 5009, ""},
        {"none+cancun", "store.delete", 0, 5009, ""},
        {"none+cancun", "store.readd", 0, 5009, ""},
        {"none+cancun", "store2.addDelete", 0, 10018, ""},
        {"none+cancun", "store2.addModify", 0, 10018, ""},
        {"none+cancun", "store2.modifyRestore", 0, 10018, ""},
        {"none+cancun", "call.revert", 16, 18, "beced09521047d05"},
        {"none+cancun", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+cancun", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+cancun", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+cancun", "pre.ecrecover", 0, 5680, ""},
        {"none+cancun", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+cancun", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+cancun", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+cancun", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+cancun", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+cancun", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+cancun", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+cancun", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+cancun", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+cancun", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+cancun", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+cancun", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+cancun", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"none+cancun", "nested.create", 0, 34059, "7c2dd78bef9ee803"},
        {"none+cancun", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+cancun", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+prague", "store", 0, 164, "48073f8c00a30bc0"},
        {"none+prague", "store2", 0, 284, "06d015bde4dcf267"},
        {"none+prague", "revert", 0, 224, "4078328774386564"},
        {"none+prague", "invalid", 0, 44, "3c7fbe6cec07712c"},
        {"none+prague", "loop", 0, 104, "b7c56697ddf2e11b"},
        {"none+prague", "gaslimit", 0, 204, "7bf709fb9e2c73b5"},
        {"none+prague", "proxy", 0, 664, "853f774b2feee79b"},
        {"none+prague", "caller", 0, 484, "b40f4db5d4864736"},
        {"none+prague", "factory", 0, 564, "52c644e9a29c47a3"},
        {"none+prague", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+prague", "deploy.depositPricey", 0, 660486, "4594839805b85846"},
        {"none+prague", "deploy.initRevert", 16, 6, ""},
        {"none+prague", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+prague", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+prague", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+prague", "store.add", 0, 5009, ""},
        {"none+prague", "store.modify", 0, 5009, ""},
        {"none+prague", "store.same", 0, 5009, ""},
        {"none+prague", "store.delete", 0, 5009, ""},
        {"none+prague", "store.readd", 0, 5009, ""},
        {"none+prague", "store2.addDelete", 0, 10018, ""},
        {"none+prague", "store2.addModify", 0, 10018, ""},
        {"none+prague", "store2.modifyRestore", 0, 10018, ""},
        {"none+prague", "call.revert", 16, 18, "beced09521047d05"},
        {"none+prague", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+prague", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+prague", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+prague", "pre.ecrecover", 0, 5680, ""},
        {"none+prague", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+prague", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+prague", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+prague", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+prague", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+prague", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+prague", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+prague", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+prague", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+prague", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+prague", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+prague", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+prague", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"none+prague", "nested.create", 0, 34059, "f80056d1b8a53867"},
        {"none+prague", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+prague", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+osaka", "store", 0, 164, "793c14ee8525e840"},
        {"none+osaka", "store2", 0, 284, "27056f09b3b205e9"},
        {"none+osaka", "revert", 0, 224, "8332f6eb83ed94db"},
        {"none+osaka", "invalid", 0, 44, "d34f1e2d60234463"},
        {"none+osaka", "loop", 0, 104, "0e4f99713bd7e710"},
        {"none+osaka", "gaslimit", 0, 204, "92cf5a0c27f7d508"},
        {"none+osaka", "proxy", 0, 664, "d0b181ce2a484805"},
        {"none+osaka", "caller", 0, 484, "c0941814676453db"},
        {"none+osaka", "factory", 0, 564, "3314015bedfba29a"},
        {"none+osaka", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+osaka", "deploy.depositPricey", 0, 660486, "0b399fe689854096"},
        {"none+osaka", "deploy.initRevert", 16, 6, ""},
        {"none+osaka", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+osaka", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+osaka", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+osaka", "store.add", 0, 5009, ""},
        {"none+osaka", "store.modify", 0, 5009, ""},
        {"none+osaka", "store.same", 0, 5009, ""},
        {"none+osaka", "store.delete", 0, 5009, ""},
        {"none+osaka", "store.readd", 0, 5009, ""},
        {"none+osaka", "store2.addDelete", 0, 10018, ""},
        {"none+osaka", "store2.addModify", 0, 10018, ""},
        {"none+osaka", "store2.modifyRestore", 0, 10018, ""},
        {"none+osaka", "call.revert", 16, 18, "beced09521047d05"},
        {"none+osaka", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+osaka", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+osaka", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+osaka", "pre.ecrecover", 0, 5680, ""},
        {"none+osaka", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+osaka", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+osaka", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+osaka", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+osaka", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+osaka", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+osaka", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+osaka", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+osaka", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+osaka", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+osaka", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+osaka", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+osaka", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"none+osaka", "nested.create", 0, 34059, "1a857f94bf9023cf"},
        {"none+osaka", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+osaka", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+storageStatus", "store", 0, 164, "05e37c3461ac8c37"},
        {"none+storageStatus", "store2", 0, 284, "7a847772800a7ddd"},
        {"none+storageStatus", "revert", 0, 224, "fe5060a6b875a309"},
        {"none+storageStatus", "invalid", 0, 44, "6de3eb6ac83f0e96"},
        {"none+storageStatus", "loop", 0, 104, "5b801d1f048eb7dc"},
        {"none+storageStatus", "gaslimit", 0, 204, "5d51db33e4161d36"},
        {"none+storageStatus", "proxy", 0, 664, "d4dce5e674bb430c"},
        {"none+storageStatus", "caller", 0, 484, "1706b95f9ff2c61c"},
        {"none+storageStatus", "factory", 0, 564, "1df7e060c1f45d82"},
        {"none+storageStatus", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+storageStatus", "deploy.depositPricey", 0, 660486, "d22617bc2afa0e4a"},
        {"none+storageStatus", "deploy.initRevert", 16, 6, ""},
        {"none+storageStatus", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+storageStatus", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+storageStatus", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+storageStatus", "store.add", 0, 22109, ""},
        {"none+storageStatus", "store.modify", 0, 5009, ""},
        {"none+storageStatus", "store.same", 0, 5009, ""},
        {"none+storageStatus", "store.delete", 0, 5009, ""},
        {"none+storageStatus", "store.readd", 0, 22109, ""},
        {"none+storageStatus", "store2.addDelete", 0, 27118, ""},
        {"none+storageStatus", "store2.addModify", 0, 27118, ""},
        {"none+storageStatus", "store2.modifyRestore", 0, 10018, ""},
        {"none+storageStatus", "call.revert", 16, 18, "beced09521047d05"},
        {"none+storageStatus", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+storageStatus", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+storageStatus", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+storageStatus", "pre.ecrecover", 0, 5680, ""},
        {"none+storageStatus", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+storageStatus", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+storageStatus", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+storageStatus", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+storageStatus", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+storageStatus", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+storageStatus", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+storageStatus", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+storageStatus", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+storageStatus", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+storageStatus", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+storageStatus", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+storageStatus", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"none+storageStatus", "nested.create", 0, 34057, "bac3288a661f5e0d"},
        {"none+storageStatus", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+storageStatus", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+exceptionGasUsed", "store", 0, 164, "82f7b713c8f1c68b"},
        {"none+exceptionGasUsed", "store2", 0, 284, "08df6b9452165468"},
        {"none+exceptionGasUsed", "revert", 0, 224, "f19a506955fc5bd5"},
        {"none+exceptionGasUsed", "invalid", 0, 44, "ea4ae1ea7bc2055b"},
        {"none+exceptionGasUsed", "loop", 0, 104, "bd3d5fd10c899c17"},
        {"none+exceptionGasUsed", "gaslimit", 0, 204, "d0a009a374806c24"},
        {"none+exceptionGasUsed", "proxy", 0, 664, "7a966d5ac2c551ac"},
        {"none+exceptionGasUsed", "caller", 0, 484, "4d1fbc0ac85ea20c"},
        {"none+exceptionGasUsed", "factory", 0, 564, "0442756f5721e279"},
        {"none+exceptionGasUsed", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+exceptionGasUsed", "deploy.depositPricey", 0, 660486, "5138f825862cfc05"},
        {"none+exceptionGasUsed", "deploy.initRevert", 16, 6, ""},
        {"none+exceptionGasUsed", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+exceptionGasUsed", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+exceptionGasUsed", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+exceptionGasUsed", "store.add", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.modify", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.same", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.delete", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.readd", 0, 5009, ""},
        {"none+exceptionGasUsed", "store2.addDelete", 0, 10018, ""},
        {"none+exceptionGasUsed", "store2.addModify", 0, 10018, ""},
        {"none+exceptionGasUsed", "store2.modifyRestore", 0, 10018, ""},
        {"none+exceptionGasUsed", "call.revert", 16, 18, "beced09521047d05"},
        {"none+exceptionGasUsed", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"none+exceptionGasUsed", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+exceptionGasUsed", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+exceptionGasUsed", "pre.ecrecover", 0, 5680, ""},
        {"none+exceptionGasUsed", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+exceptionGasUsed", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+exceptionGasUsed", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+exceptionGasUsed", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+exceptionGasUsed", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+exceptionGasUsed", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+exceptionGasUsed", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+exceptionGasUsed", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+exceptionGasUsed", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+exceptionGasUsed", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+exceptionGasUsed", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+exceptionGasUsed", "nested.invalid", 0, 2953181, "290decd9548b62a8"},
        {"none+exceptionGasUsed", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"none+exceptionGasUsed", "nested.create", 0, 34057, "f4725cb06daaf937"},
        {"none+exceptionGasUsed", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+exceptionGasUsed", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+intrinsic+balance", "store", 0, 54668, "3a73889a331a1e56"},
        {"none+intrinsic+balance", "store2", 0, 55952, "27b560c4b80b444d"},
        {"none+intrinsic+balance", "revert", 0, 55328, "3d76000d21742709"},
        {"none+intrinsic+balance", "invalid", 0, 53408, "db946c90a4aa457d"},
        {"none+intrinsic+balance", "loop", 0, 54044, "dafbb1b90257b4e2"},
        {"none+intrinsic+balance", "gaslimit", 0, 55112, "afbb15aadf1fe488"},
        {"none+intrinsic+balance", "proxy", 0, 60008, "33887764df1748eb"},
        {"none+intrinsic+balance", "caller", 0, 58064, "f19075bb92441fb2"},
        {"none+intrinsic+balance", "factory", 0, 58952, "bc2c3ec880079172"},
        {"none+intrinsic+balance", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+balance", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+balance", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic+balance", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+balance", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+balance", "transfer.value", 15, 21000, "8bb3f8f0805a3d18"},
        {"none+intrinsic+balance", "store.add", 0, 26149, ""},
        {"none+intrinsic+balance", "store.modify", 0, 26149, ""},
        {"none+intrinsic+balance", "store.same", 0, 26149, ""},
        {"none+intrinsic+balance", "store.delete", 0, 26137, ""},
        {"none+intrinsic+balance", "store.readd", 0, 26149, ""},
        {"none+intrinsic+balance", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic+balance", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic+balance", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+balance", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+balance", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+balance", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+balance", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+balance", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+balance", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+balance", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+balance", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+balance", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+balance", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+balance", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+balance", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+balance", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+balance", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+balance", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic+balance", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+balance", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"none+intrinsic+balance", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"none+intrinsic+balance", "nested.create", 0, 73057, "84f33358160a6fae"},
        {"none+intrinsic+balance", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+balance", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+intrinsic+cancun", "store", 0, 54670, "4bfbe9f9d02f2028"},
        {"none+intrinsic+cancun", "store2", 0, 55954, "79194bafa73df5b2"},
        {"none+intrinsic+cancun", "revert", 0, 55330, "e4775a5d29cdc2ce"},
        {"none+intrinsic+cancun", "invalid", 0, 53410, "be69f3b6ae091e22"},
        {"none+intrinsic+cancun", "loop", 0, 54046, "7483bc048e98897a"},
        {"none+intrinsic+cancun", "gaslimit", 0, 55114, "66028a2d7c29c1fb"},
        {"none+intrinsic+cancun", "proxy", 0, 60012, "a2317c5768122f73"},
        {"none+intrinsic+cancun", "caller", 0, 58068, "172a312e40b4ea8a"},
        {"none+intrinsic+cancun", "factory", 0, 58956, "185c9bbe675ac6b0"},
        {"none+intrinsic+cancun", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+cancun", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+cancun", "deploy.initRevert", 16, 53064, ""},
        {"none+intrinsic+cancun", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+cancun", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+cancun", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+cancun", "store.add", 0, 26149, ""},
        {"none+intrinsic+cancun", "store.modify", 0, 26149, ""},
        {"none+intrinsic+cancun", "store.same", 0, 26149, ""},
        {"none+intrinsic+cancun", "store.delete", 0, 26137, ""},
        {"none+intrinsic+cancun", "store.readd", 0, 26149, ""},
        {"none+intrinsic+cancun", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic+cancun", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic+cancun", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+cancun", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+cancun", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+cancun", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+cancun", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+cancun", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+cancun", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+cancun", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+cancun", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+cancun", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+cancun", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+cancun", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+cancun", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+cancun", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+cancun", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+cancun", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic+cancun", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+cancun", "nested.invalid", 0, 23994, "290decd9548b62a8"},
        {"none+intrinsic+cancun", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"none+intrinsic+cancun", "nested.create", 0, 73059, "0ac345fc75b8b794"},
        {"none+intrinsic+cancun", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+cancun", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+intrinsic+prague", "store", 0, 54670, "73830a8890732b0c"},
        {"none+intrinsic+prague", "store2", 0, 55954, "ef30594e6b76e341"},
        {"none+intrinsic+prague", "revert", 0, 55330, "4ecb43c617cfc335"},
        {"none+intrinsic+prague", "invalid", 0, 53410, "893df8a163f1752b"},
        {"none+intrinsic+prague", "loop", 0, 54046, "ec8c8fc71e326e08"},
        {"none+intrinsic+prague", "gaslimit", 0, 55114, "395855d3bbe69b32"},
        {"none+intrinsic+prague", "proxy", 0, 60012, "efa74a35e71a5022"},
        {"none+intrinsic+prague", "caller", 0, 58068, "4c69ede9e5d223cd"},
        {"none+intrinsic+prague", "factory", 0, 58956, "d703af635a8f3f95"},
        {"none+intrinsic+prague", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+prague", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+prague", "deploy.initRevert", 16, 53064, ""},
        {"none+intrinsic+prague", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+prague", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+prague", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+prague", "store.add", 0, 26359, ""},
        {"none+intrinsic+prague", "store.modify", 0, 26359, ""},
        {"none+intrinsic+prague", "store.same", 0, 26359, ""},
        {"none+intrinsic+prague", "store.delete", 0, 26329, ""},
        {"none+intrinsic+prague", "store.readd", 0, 26359, ""},
        {"none+intrinsic+prague", "store2.addDelete", 0, 31688, ""},
        {"none+intrinsic+prague", "store2.addModify", 0, 31718, ""},
        {"none+intrinsic+prague", "store2.modifyRestore", 0, 31718, ""},
        {"none+intrinsic+prague", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+prague", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+prague", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+prague", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+prague", "pre.ecrecover", 0, 28310, ""},
        {"none+intrinsic+prague", "pre.sha256", 0, 24207, "6b273558f4f016a3"},
        {"none+intrinsic+prague", "pre.ripemd160", 0, 24855, "592a516381074890"},
        {"none+intrinsic+prague", "pre.identity", 0, 26605, "f7363c7e1636e179"},
        {"none+intrinsic+prague", "pre.modexp", 0, 25203, "69c322e3248a5dfc"},
        {"none+intrinsic+prague", "pre.ecadd", 0, 25466, "ad3228b676f7d3cd"},
        {"none+intrinsic+prague", "pre.ecmul", 0, 30990, "ad3228b676f7d3cd"},
        {"none+intrinsic+prague", "pre.ecpairing", 0, 69012, "b10e2d527612073b"},
        {"none+intrinsic+prague", "pre.blake2f", 0, 26256, "516f9e1d688a5036"},
        {"none+intrinsic+prague", "pre.fiscoKeccak", 0, 25342, "b8e12eedbb60e532"},
        {"none+intrinsic+prague", "nested.store", 0, 29567, "b10e2d527612073b"},
        {"none+intrinsic+prague", "nested.revert", 0, 24576, "290decd9548b62a8"},
        {"none+intrinsic+prague", "nested.invalid", 0, 24558, "290decd9548b62a8"},
        {"none+intrinsic+prague", "nested.noCode", 0, 23988, "b10e2d527612073b"},
        {"none+intrinsic+prague", "nested.create", 0, 73059, "ac7900cb63b68aea"},
        {"none+intrinsic+prague", "fisco.keccak", 0, 22279, "b8e12eedbb60e532"},
        {"none+intrinsic+prague", "fisco.createKVTable", 15, 24520, "0110a620bf3f5175"},
        {"none+intrinsic+osaka", "store", 0, 54670, "bbca97dad591179e"},
        {"none+intrinsic+osaka", "store2", 0, 55954, "29796bd4f63704e6"},
        {"none+intrinsic+osaka", "revert", 0, 55330, "12e818e6a2dfad2d"},
        {"none+intrinsic+osaka", "invalid", 0, 53410, "48af98a061993484"},
        {"none+intrinsic+osaka", "loop", 0, 54046, "688e8592591063c1"},
        {"none+intrinsic+osaka", "gaslimit", 0, 55114, "2c7eab1d0f608063"},
        {"none+intrinsic+osaka", "proxy", 0, 60012, "35ec26b5e3ec790c"},
        {"none+intrinsic+osaka", "caller", 0, 58068, "fddea72d94b07c5c"},
        {"none+intrinsic+osaka", "factory", 0, 58956, "c6493dc78106fdcb"},
        {"none+intrinsic+osaka", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+osaka", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+osaka", "deploy.initRevert", 16, 53064, ""},
        {"none+intrinsic+osaka", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+osaka", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+osaka", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+osaka", "store.add", 0, 26359, ""},
        {"none+intrinsic+osaka", "store.modify", 0, 26359, ""},
        {"none+intrinsic+osaka", "store.same", 0, 26359, ""},
        {"none+intrinsic+osaka", "store.delete", 0, 26329, ""},
        {"none+intrinsic+osaka", "store.readd", 0, 26359, ""},
        {"none+intrinsic+osaka", "store2.addDelete", 0, 31688, ""},
        {"none+intrinsic+osaka", "store2.addModify", 0, 31718, ""},
        {"none+intrinsic+osaka", "store2.modifyRestore", 0, 31718, ""},
        {"none+intrinsic+osaka", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+osaka", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+osaka", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+osaka", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+osaka", "pre.ecrecover", 0, 28310, ""},
        {"none+intrinsic+osaka", "pre.sha256", 0, 24207, "6b273558f4f016a3"},
        {"none+intrinsic+osaka", "pre.ripemd160", 0, 24855, "592a516381074890"},
        {"none+intrinsic+osaka", "pre.identity", 0, 26605, "f7363c7e1636e179"},
        {"none+intrinsic+osaka", "pre.modexp", 0, 25203, "69c322e3248a5dfc"},
        {"none+intrinsic+osaka", "pre.ecadd", 0, 25466, "ad3228b676f7d3cd"},
        {"none+intrinsic+osaka", "pre.ecmul", 0, 30990, "ad3228b676f7d3cd"},
        {"none+intrinsic+osaka", "pre.ecpairing", 0, 69012, "b10e2d527612073b"},
        {"none+intrinsic+osaka", "pre.blake2f", 0, 26256, "516f9e1d688a5036"},
        {"none+intrinsic+osaka", "pre.fiscoKeccak", 0, 25342, "b8e12eedbb60e532"},
        {"none+intrinsic+osaka", "nested.store", 0, 29537, "b10e2d527612073b"},
        {"none+intrinsic+osaka", "nested.revert", 0, 24576, "290decd9548b62a8"},
        {"none+intrinsic+osaka", "nested.invalid", 0, 24558, "290decd9548b62a8"},
        {"none+intrinsic+osaka", "nested.noCode", 0, 23988, "b10e2d527612073b"},
        {"none+intrinsic+osaka", "nested.create", 0, 73059, "797b6e1295627c9d"},
        {"none+intrinsic+osaka", "fisco.keccak", 0, 22279, "b8e12eedbb60e532"},
        {"none+intrinsic+osaka", "fisco.createKVTable", 15, 24520, "0110a620bf3f5175"},
        {"none+intrinsic+storageStatus", "store", 0, 54668, "09bb9f504a722f50"},
        {"none+intrinsic+storageStatus", "store2", 0, 55952, "270453987bb2a144"},
        {"none+intrinsic+storageStatus", "revert", 0, 55328, "0e5d7f178666e442"},
        {"none+intrinsic+storageStatus", "invalid", 0, 53408, "5bf10a90adb51911"},
        {"none+intrinsic+storageStatus", "loop", 0, 54044, "138ea03ab17039c3"},
        {"none+intrinsic+storageStatus", "gaslimit", 0, 55112, "08d34c96582d7885"},
        {"none+intrinsic+storageStatus", "proxy", 0, 60008, "a00e38e99136b84f"},
        {"none+intrinsic+storageStatus", "caller", 0, 58064, "e7830452c5bba08e"},
        {"none+intrinsic+storageStatus", "factory", 0, 58952, "197499c25fa9e700"},
        {"none+intrinsic+storageStatus", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+storageStatus", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+storageStatus", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic+storageStatus", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+storageStatus", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+storageStatus", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+storageStatus", "store.add", 0, 43249, ""},
        {"none+intrinsic+storageStatus", "store.modify", 0, 26149, ""},
        {"none+intrinsic+storageStatus", "store.same", 0, 26149, ""},
        {"none+intrinsic+storageStatus", "store.delete", 0, 26137, ""},
        {"none+intrinsic+storageStatus", "store.readd", 0, 43249, ""},
        {"none+intrinsic+storageStatus", "store2.addDelete", 0, 48386, ""},
        {"none+intrinsic+storageStatus", "store2.addModify", 0, 48398, ""},
        {"none+intrinsic+storageStatus", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+storageStatus", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+storageStatus", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+storageStatus", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+storageStatus", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+storageStatus", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+storageStatus", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+storageStatus", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+storageStatus", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+storageStatus", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+storageStatus", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+storageStatus", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+storageStatus", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+storageStatus", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+storageStatus", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+storageStatus", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic+storageStatus", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+storageStatus", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"none+intrinsic+storageStatus", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"none+intrinsic+storageStatus", "nested.create", 0, 73057, "15b06b1b3b655c35"},
        {"none+intrinsic+storageStatus", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+storageStatus", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+intrinsic+exceptionGasUsed", "store", 0, 54668, "7f7478394cee6407"},
        {"none+intrinsic+exceptionGasUsed", "store2", 0, 55952, "ada990cc74409008"},
        {"none+intrinsic+exceptionGasUsed", "revert", 0, 55328, "3bc08145f8fa5be2"},
        {"none+intrinsic+exceptionGasUsed", "invalid", 0, 53408, "660995a788e4eaa4"},
        {"none+intrinsic+exceptionGasUsed", "loop", 0, 54044, "2321c9969578518e"},
        {"none+intrinsic+exceptionGasUsed", "gaslimit", 0, 55112, "0bd77d449cdb8a4e"},
        {"none+intrinsic+exceptionGasUsed", "proxy", 0, 60008, "885f27410a7bd3a6"},
        {"none+intrinsic+exceptionGasUsed", "caller", 0, 58064, "89c2dc7c96277a4a"},
        {"none+intrinsic+exceptionGasUsed", "factory", 0, 58952, "7998db6bac43f153"},
        {"none+intrinsic+exceptionGasUsed", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+exceptionGasUsed", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+exceptionGasUsed", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic+exceptionGasUsed", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+exceptionGasUsed", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+exceptionGasUsed", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+exceptionGasUsed", "store.add", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store.modify", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store.same", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store.delete", 0, 26137, ""},
        {"none+intrinsic+exceptionGasUsed", "store.readd", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic+exceptionGasUsed", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic+exceptionGasUsed", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+exceptionGasUsed", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+exceptionGasUsed", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"none+intrinsic+exceptionGasUsed", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+exceptionGasUsed", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+exceptionGasUsed", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+exceptionGasUsed", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+exceptionGasUsed", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+exceptionGasUsed", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+exceptionGasUsed", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+exceptionGasUsed", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+exceptionGasUsed", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic+exceptionGasUsed", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+exceptionGasUsed", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"none+intrinsic+exceptionGasUsed", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"none+intrinsic+exceptionGasUsed", "nested.create", 0, 73057, "52596f6b4c65b8d8"},
        {"none+intrinsic+exceptionGasUsed", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+exceptionGasUsed", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis", "store", 0, 54668, "43497de5b9dbac25"},
        {"genesis", "store2", 0, 55952, "635d234eccc00115"},
        {"genesis", "revert", 0, 55328, "a80b578e87e80e19"},
        {"genesis", "invalid", 0, 53408, "1b44c1e9de6dcf8e"},
        {"genesis", "loop", 0, 54044, "2f9787cc96af4c00"},
        {"genesis", "gaslimit", 0, 55112, "40832072b3341063"},
        {"genesis", "proxy", 0, 60008, "a9bd8a8c6b32377f"},
        {"genesis", "caller", 0, 58064, "cc592ed856c33e44"},
        {"genesis", "factory", 0, 58952, "9337993f15270472"},
        {"genesis", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis", "deploy.initRevert", 16, 53062, ""},
        {"genesis", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis", "store.add", 0, 43249, ""},
        {"genesis", "store.modify", 0, 26149, ""},
        {"genesis", "store.same", 0, 26149, ""},
        {"genesis", "store.delete", 0, 26137, ""},
        {"genesis", "store.readd", 0, 43249, ""},
        {"genesis", "store2.addDelete", 0, 48386, ""},
        {"genesis", "store2.addModify", 0, 48398, ""},
        {"genesis", "store2.modifyRestore", 0, 31298, ""},
        {"genesis", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis", "pre.ecrecover", 0, 27332, ""},
        {"genesis", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"genesis", "nested.create", 0, 73057, "fe531d210b686a10"},
        {"genesis", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis-intrinsic", "store", 0, 164, "a933aab1243de275"},
        {"genesis-intrinsic", "store2", 0, 284, "52567bb8c6f0e1b5"},
        {"genesis-intrinsic", "revert", 0, 224, "bf953f49c5997927"},
        {"genesis-intrinsic", "invalid", 0, 44, "be46898d4392bd6b"},
        {"genesis-intrinsic", "loop", 0, 104, "61783bae2970d88d"},
        {"genesis-intrinsic", "gaslimit", 0, 204, "a982876b7acb6d98"},
        {"genesis-intrinsic", "proxy", 0, 664, "d0c086420217ad97"},
        {"genesis-intrinsic", "caller", 0, 484, "4b510741ad8d6c43"},
        {"genesis-intrinsic", "factory", 0, 564, "c456a266dc64307c"},
        {"genesis-intrinsic", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"genesis-intrinsic", "deploy.depositPricey", 0, 660486, "01360df3fd7f1b01"},
        {"genesis-intrinsic", "deploy.initRevert", 16, 6, ""},
        {"genesis-intrinsic", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis-intrinsic", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"genesis-intrinsic", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"genesis-intrinsic", "store.add", 0, 22109, ""},
        {"genesis-intrinsic", "store.modify", 0, 5009, ""},
        {"genesis-intrinsic", "store.same", 0, 5009, ""},
        {"genesis-intrinsic", "store.delete", 0, 5009, ""},
        {"genesis-intrinsic", "store.readd", 0, 22109, ""},
        {"genesis-intrinsic", "store2.addDelete", 0, 27118, ""},
        {"genesis-intrinsic", "store2.addModify", 0, 27118, ""},
        {"genesis-intrinsic", "store2.modifyRestore", 0, 10018, ""},
        {"genesis-intrinsic", "call.revert", 16, 18, "beced09521047d05"},
        {"genesis-intrinsic", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis-intrinsic", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis-intrinsic", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"genesis-intrinsic", "pre.ecrecover", 0, 5680, ""},
        {"genesis-intrinsic", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"genesis-intrinsic", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"genesis-intrinsic", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"genesis-intrinsic", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"genesis-intrinsic", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"genesis-intrinsic", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"genesis-intrinsic", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"genesis-intrinsic", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"genesis-intrinsic", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"genesis-intrinsic", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"genesis-intrinsic", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"genesis-intrinsic", "nested.invalid", 0, 2953181, "290decd9548b62a8"},
        {"genesis-intrinsic", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"genesis-intrinsic", "nested.create", 0, 34057, "8213931931c811ae"},
        {"genesis-intrinsic", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"genesis-intrinsic", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"genesis+balance", "store", 0, 54668, "22f6da9bd870eb0a"},
        {"genesis+balance", "store2", 0, 55952, "8b10e7996abcaafe"},
        {"genesis+balance", "revert", 0, 55328, "316fd61ec9e98639"},
        {"genesis+balance", "invalid", 0, 53408, "a7f1ecb74464c4d6"},
        {"genesis+balance", "loop", 0, 54044, "ff0a3b6af0aa3a92"},
        {"genesis+balance", "gaslimit", 0, 55112, "2df0080daab774c1"},
        {"genesis+balance", "proxy", 0, 60008, "c9adda25dd522a72"},
        {"genesis+balance", "caller", 0, 58064, "014a56c8d62b04e2"},
        {"genesis+balance", "factory", 0, 58952, "82fea3da0645f329"},
        {"genesis+balance", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+balance", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+balance", "deploy.initRevert", 16, 53062, ""},
        {"genesis+balance", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+balance", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+balance", "transfer.value", 15, 21000, "8bb3f8f0805a3d18"},
        {"genesis+balance", "store.add", 0, 43249, ""},
        {"genesis+balance", "store.modify", 0, 26149, ""},
        {"genesis+balance", "store.same", 0, 26149, ""},
        {"genesis+balance", "store.delete", 0, 26137, ""},
        {"genesis+balance", "store.readd", 0, 43249, ""},
        {"genesis+balance", "store2.addDelete", 0, 48386, ""},
        {"genesis+balance", "store2.addModify", 0, 48398, ""},
        {"genesis+balance", "store2.modifyRestore", 0, 31298, ""},
        {"genesis+balance", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+balance", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+balance", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+balance", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+balance", "pre.ecrecover", 0, 27332, ""},
        {"genesis+balance", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis+balance", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis+balance", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis+balance", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis+balance", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis+balance", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis+balance", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis+balance", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis+balance", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis+balance", "nested.store", 0, 29003, "b10e2d527612073b"},
        {"genesis+balance", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis+balance", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis+balance", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"genesis+balance", "nested.create", 0, 73057, "7dd49f494c1dfa17"},
        {"genesis+balance", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis+balance", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis+cancun", "store", 0, 54670, "bbf916c93258159b"},
        {"genesis+cancun", "store2", 0, 55954, "c64825de26d85f46"},
        {"genesis+cancun", "revert", 0, 55330, "06f6071ff1629fc2"},
        {"genesis+cancun", "invalid", 0, 53410, "42b5e85bbaad05b6"},
        {"genesis+cancun", "loop", 0, 54046, "49d47667fd9b5ed2"},
        {"genesis+cancun", "gaslimit", 0, 55114, "458583b48e1bfffe"},
        {"genesis+cancun", "proxy", 0, 60012, "241f7b91fe42d268"},
        {"genesis+cancun", "caller", 0, 58068, "f6480eb432aa904f"},
        {"genesis+cancun", "factory", 0, 58956, "255dce8d9c269d55"},
        {"genesis+cancun", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+cancun", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+cancun", "deploy.initRevert", 16, 53064, ""},
        {"genesis+cancun", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+cancun", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+cancun", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+cancun", "store.add", 0, 43249, ""},
        {"genesis+cancun", "store.modify", 0, 26149, ""},
        {"genesis+cancun", "store.same", 0, 26149, ""},
        {"genesis+cancun", "store.delete", 0, 26137, ""},
        {"genesis+cancun", "store.readd", 0, 43249, ""},
        {"genesis+cancun", "store2.addDelete", 0, 48386, ""},
        {"genesis+cancun", "store2.addModify", 0, 48398, ""},
        {"genesis+cancun", "store2.modifyRestore", 0, 31298, ""},
        {"genesis+cancun", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+cancun", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+cancun", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+cancun", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+cancun", "pre.ecrecover", 0, 27332, ""},
        {"genesis+cancun", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis+cancun", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis+cancun", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis+cancun", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis+cancun", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis+cancun", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis+cancun", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis+cancun", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis+cancun", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis+cancun", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis+cancun", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis+cancun", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis+cancun", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"genesis+cancun", "nested.create", 0, 73059, "dc5e34f4af565804"},
        {"genesis+cancun", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis+cancun", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis+prague", "store", 0, 54670, "8fca16a718da05ab"},
        {"genesis+prague", "store2", 0, 55954, "c783877b7a95ca2a"},
        {"genesis+prague", "revert", 0, 55330, "faf5f62384d65b51"},
        {"genesis+prague", "invalid", 0, 53410, "b70e4b19d466cec7"},
        {"genesis+prague", "loop", 0, 54046, "4b36ee2a0a319679"},
        {"genesis+prague", "gaslimit", 0, 55114, "e41e887979e6f135"},
        {"genesis+prague", "proxy", 0, 60012, "c6de56d2bc01816e"},
        {"genesis+prague", "caller", 0, 58068, "031292721195138b"},
        {"genesis+prague", "factory", 0, 58956, "c0bdd7d444dd4cde"},
        {"genesis+prague", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+prague", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+prague", "deploy.initRevert", 16, 53064, ""},
        {"genesis+prague", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+prague", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+prague", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+prague", "store.add", 0, 43459, ""},
        {"genesis+prague", "store.modify", 0, 26359, ""},
        {"genesis+prague", "store.same", 0, 26359, ""},
        {"genesis+prague", "store.delete", 0, 26329, ""},
        {"genesis+prague", "store.readd", 0, 43459, ""},
        {"genesis+prague", "store2.addDelete", 0, 48788, ""},
        {"genesis+prague", "store2.addModify", 0, 48818, ""},
        {"genesis+prague", "store2.modifyRestore", 0, 31718, ""},
        {"genesis+prague", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+prague", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+prague", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+prague", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+prague", "pre.ecrecover", 0, 28310, ""},
        {"genesis+prague", "pre.sha256", 0, 24207, "6b273558f4f016a3"},
        {"genesis+prague", "pre.ripemd160", 0, 24855, "592a516381074890"},
        {"genesis+prague", "pre.identity", 0, 26605, "f7363c7e1636e179"},
        {"genesis+prague", "pre.modexp", 0, 25203, "69c322e3248a5dfc"},
        {"genesis+prague", "pre.ecadd", 0, 25466, "ad3228b676f7d3cd"},
        {"genesis+prague", "pre.ecmul", 0, 30990, "ad3228b676f7d3cd"},
        {"genesis+prague", "pre.ecpairing", 0, 69012, "b10e2d527612073b"},
        {"genesis+prague", "pre.blake2f", 0, 26256, "516f9e1d688a5036"},
        {"genesis+prague", "pre.fiscoKeccak", 0, 25342, "b8e12eedbb60e532"},
        {"genesis+prague", "nested.store", 0, 29567, "b10e2d527612073b"},
        {"genesis+prague", "nested.revert", 0, 24576, "290decd9548b62a8"},
        {"genesis+prague", "nested.invalid", 0, 2953524, "290decd9548b62a8"},
        {"genesis+prague", "nested.noCode", 0, 23988, "b10e2d527612073b"},
        {"genesis+prague", "nested.create", 0, 73059, "08f28a4e1a783fe4"},
        {"genesis+prague", "fisco.keccak", 0, 22279, "b8e12eedbb60e532"},
        {"genesis+prague", "fisco.createKVTable", 15, 24520, "0110a620bf3f5175"},
        {"genesis+osaka", "store", 0, 54670, "a0953816ec73d7d0"},
        {"genesis+osaka", "store2", 0, 55954, "96be7eb1902a02ed"},
        {"genesis+osaka", "revert", 0, 55330, "78f8ab5502382727"},
        {"genesis+osaka", "invalid", 0, 53410, "97683e5c8b94d08e"},
        {"genesis+osaka", "loop", 0, 54046, "bbc43e09b73fb909"},
        {"genesis+osaka", "gaslimit", 0, 55114, "2780364237eed9b5"},
        {"genesis+osaka", "proxy", 0, 60012, "464b078da1dea06f"},
        {"genesis+osaka", "caller", 0, 58068, "b98c64f46ead3afc"},
        {"genesis+osaka", "factory", 0, 58956, "493d91a63263d3d9"},
        {"genesis+osaka", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+osaka", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+osaka", "deploy.initRevert", 16, 53064, ""},
        {"genesis+osaka", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+osaka", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+osaka", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+osaka", "store.add", 0, 43459, ""},
        {"genesis+osaka", "store.modify", 0, 26359, ""},
        {"genesis+osaka", "store.same", 0, 26359, ""},
        {"genesis+osaka", "store.delete", 0, 26329, ""},
        {"genesis+osaka", "store.readd", 0, 43459, ""},
        {"genesis+osaka", "store2.addDelete", 0, 48788, ""},
        {"genesis+osaka", "store2.addModify", 0, 48818, ""},
        {"genesis+osaka", "store2.modifyRestore", 0, 31718, ""},
        {"genesis+osaka", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+osaka", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+osaka", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+osaka", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+osaka", "pre.ecrecover", 0, 28310, ""},
        {"genesis+osaka", "pre.sha256", 0, 24207, "6b273558f4f016a3"},
        {"genesis+osaka", "pre.ripemd160", 0, 24855, "592a516381074890"},
        {"genesis+osaka", "pre.identity", 0, 26605, "f7363c7e1636e179"},
        {"genesis+osaka", "pre.modexp", 0, 25203, "69c322e3248a5dfc"},
        {"genesis+osaka", "pre.ecadd", 0, 25466, "ad3228b676f7d3cd"},
        {"genesis+osaka", "pre.ecmul", 0, 30990, "ad3228b676f7d3cd"},
        {"genesis+osaka", "pre.ecpairing", 0, 69012, "b10e2d527612073b"},
        {"genesis+osaka", "pre.blake2f", 0, 26256, "516f9e1d688a5036"},
        {"genesis+osaka", "pre.fiscoKeccak", 0, 25342, "b8e12eedbb60e532"},
        {"genesis+osaka", "nested.store", 0, 29567, "b10e2d527612073b"},
        {"genesis+osaka", "nested.revert", 0, 24576, "290decd9548b62a8"},
        {"genesis+osaka", "nested.invalid", 0, 2953524, "290decd9548b62a8"},
        {"genesis+osaka", "nested.noCode", 0, 23988, "b10e2d527612073b"},
        {"genesis+osaka", "nested.create", 0, 73059, "d290aed75720fc29"},
        {"genesis+osaka", "fisco.keccak", 0, 22279, "b8e12eedbb60e532"},
        {"genesis+osaka", "fisco.createKVTable", 15, 24520, "0110a620bf3f5175"},
        {"genesis-storageStatus", "store", 0, 54668, "fed9913cc99061fa"},
        {"genesis-storageStatus", "store2", 0, 55952, "6180007c51d73448"},
        {"genesis-storageStatus", "revert", 0, 55328, "fb29de269955b747"},
        {"genesis-storageStatus", "invalid", 0, 53408, "619a7f810579ee61"},
        {"genesis-storageStatus", "loop", 0, 54044, "d548ca380f911bfc"},
        {"genesis-storageStatus", "gaslimit", 0, 55112, "c29ed44aaaa468ae"},
        {"genesis-storageStatus", "proxy", 0, 60008, "5d7ee42acc4a71f0"},
        {"genesis-storageStatus", "caller", 0, 58064, "0f05e2364f64d530"},
        {"genesis-storageStatus", "factory", 0, 58952, "536804c9fe61205b"},
        {"genesis-storageStatus", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis-storageStatus", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis-storageStatus", "deploy.initRevert", 16, 53062, ""},
        {"genesis-storageStatus", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis-storageStatus", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-storageStatus", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-storageStatus", "store.add", 0, 26149, ""},
        {"genesis-storageStatus", "store.modify", 0, 26149, ""},
        {"genesis-storageStatus", "store.same", 0, 26149, ""},
        {"genesis-storageStatus", "store.delete", 0, 26137, ""},
        {"genesis-storageStatus", "store.readd", 0, 26149, ""},
        {"genesis-storageStatus", "store2.addDelete", 0, 31286, ""},
        {"genesis-storageStatus", "store2.addModify", 0, 31298, ""},
        {"genesis-storageStatus", "store2.modifyRestore", 0, 31298, ""},
        {"genesis-storageStatus", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis-storageStatus", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis-storageStatus", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis-storageStatus", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis-storageStatus", "pre.ecrecover", 0, 27332, ""},
        {"genesis-storageStatus", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis-storageStatus", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis-storageStatus", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis-storageStatus", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis-storageStatus", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis-storageStatus", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis-storageStatus", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis-storageStatus", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis-storageStatus", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis-storageStatus", "nested.store", 0, 29003, "b10e2d527612073b"},
        {"genesis-storageStatus", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis-storageStatus", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis-storageStatus", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"genesis-storageStatus", "nested.create", 0, 73057, "3bc15303d6857be4"},
        {"genesis-storageStatus", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis-storageStatus", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis-exceptionGasUsed", "store", 0, 54668, "72abbba1fa8931c6"},
        {"genesis-exceptionGasUsed", "store2", 0, 55952, "42ad5f151f5e178c"},
        {"genesis-exceptionGasUsed", "revert", 0, 55328, "b4f3145d348122b5"},
        {"genesis-exceptionGasUsed", "invalid", 0, 53408, "4df4603394c28ce8"},
        {"genesis-exceptionGasUsed", "loop", 0, 54044, "52458d994134e8f3"},
        {"genesis-exceptionGasUsed", "gaslimit", 0, 55112, "ddefacf3e21f47d5"},
        {"genesis-exceptionGasUsed", "proxy", 0, 60008, "3dc03f8fd18af5de"},
        {"genesis-exceptionGasUsed", "caller", 0, 58064, "8ef5c2c09de7e45b"},
        {"genesis-exceptionGasUsed", "factory", 0, 58952, "c3ae9b35408e776d"},
        {"genesis-exceptionGasUsed", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis-exceptionGasUsed", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis-exceptionGasUsed", "deploy.initRevert", 16, 53062, ""},
        {"genesis-exceptionGasUsed", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis-exceptionGasUsed", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-exceptionGasUsed", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-exceptionGasUsed", "store.add", 0, 43249, ""},
        {"genesis-exceptionGasUsed", "store.modify", 0, 26149, ""},
        {"genesis-exceptionGasUsed", "store.same", 0, 26149, ""},
        {"genesis-exceptionGasUsed", "store.delete", 0, 26137, ""},
        {"genesis-exceptionGasUsed", "store.readd", 0, 43249, ""},
        {"genesis-exceptionGasUsed", "store2.addDelete", 0, 48386, ""},
        {"genesis-exceptionGasUsed", "store2.addModify", 0, 48398, ""},
        {"genesis-exceptionGasUsed", "store2.modifyRestore", 0, 31298, ""},
        {"genesis-exceptionGasUsed", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis-exceptionGasUsed", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"genesis-exceptionGasUsed", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis-exceptionGasUsed", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis-exceptionGasUsed", "pre.ecrecover", 0, 27332, ""},
        {"genesis-exceptionGasUsed", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis-exceptionGasUsed", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis-exceptionGasUsed", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis-exceptionGasUsed", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis-exceptionGasUsed", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis-exceptionGasUsed", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis-exceptionGasUsed", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis-exceptionGasUsed", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis-exceptionGasUsed", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis-exceptionGasUsed", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis-exceptionGasUsed", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis-exceptionGasUsed", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"genesis-exceptionGasUsed", "nested.noCode", 0, 23778, "b10e2d527612073b"},
        {"genesis-exceptionGasUsed", "nested.create", 0, 73057, "a3996602a16bbf2d"},
        {"genesis-exceptionGasUsed", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis-exceptionGasUsed", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"v3.0:none", "store", 0, 164, "83cec79dc77aaad3"},
        {"v3.0:none", "store2", 0, 284, "c5410f159fa1162e"},
        {"v3.0:none", "revert", 0, 224, "876a6b3fca778e25"},
        {"v3.0:none", "invalid", 0, 44, "c65b2152ffac25fc"},
        {"v3.0:none", "loop", 0, 104, "be0f45c64e1ea35d"},
        {"v3.0:none", "gaslimit", 0, 204, "95c116023a7d6c05"},
        {"v3.0:none", "proxy", 0, 664, "f0d7504de5c76389"},
        {"v3.0:none", "caller", 0, 484, "4647e090541bac0b"},
        {"v3.0:none", "factory", 0, 564, "7e82e0125e10244f"},
        {"v3.0:none", "deploy.overMaxSize", 12, 2195593, "2e95c9ed2b9e5eba"},
        {"v3.0:none", "deploy.depositPricey", 0, 660486, "7a9b49d42648ea38"},
        {"v3.0:none", "deploy.initRevert", 16, 6, ""},
        {"v3.0:none", "deploy.initLoop", 12, 3000000, "6e2fbd89d498da8e"},
        {"v3.0:none", "transfer", 19, 0, ""},
        {"v3.0:none", "transfer.value", 19, 0, ""},
        {"v3.0:none", "store.add", 0, 5009, ""},
        {"v3.0:none", "store.modify", 0, 5009, ""},
        {"v3.0:none", "store.same", 0, 5009, ""},
        {"v3.0:none", "store.delete", 0, 5009, ""},
        {"v3.0:none", "store.readd", 0, 5009, ""},
        {"v3.0:none", "store2.addDelete", 0, 10018, ""},
        {"v3.0:none", "store2.addModify", 0, 10018, ""},
        {"v3.0:none", "store2.modifyRestore", 0, 10018, ""},
        {"v3.0:none", "call.revert", 16, 18, "beced09521047d05"},
        {"v3.0:none", "call.invalid", 10, 0, ""},
        {"v3.0:none", "call.loop", 12, 3000000, ""},
        {"v3.0:none", "call.gaslimit", 0, 17, "91fac2e69f436220"},
        {"v3.0:none", "pre.ecrecover", 0, 2950183, ""},
        {"v3.0:none", "pre.sha256", 0, 2953114, "6b273558f4f016a3"},
        {"v3.0:none", "pre.ripemd160", 0, 2952466, "592a516381074890"},
        {"v3.0:none", "pre.identity", 0, 2953168, "f7363c7e1636e179"},
        {"v3.0:none", "pre.modexp", 0, 2953186, "69c322e3248a5dfc"},
        {"v3.0:none", "pre.ecadd", 0, 2953039, "ad3228b676f7d3cd"},
        {"v3.0:none", "pre.ecmul", 0, 2947189, "ad3228b676f7d3cd"},
        {"v3.0:none", "pre.ecpairing", 0, 2908189, "b10e2d527612073b"},
        {"v3.0:none", "pre.blake2f", 0, 2953177, "516f9e1d688a5036"},
        {"v3.0:none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"v3.0:none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"v3.0:none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"v3.0:none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"v3.0:none", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"v3.0:none", "nested.create", 0, 34057, "5c8fc518dcce6739"},
        {"v3.0:none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"v3.0:none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"v3.1:none", "store", 0, 164, "f5933fcb5230fa4d"},
        {"v3.1:none", "store2", 0, 284, "dc169e539bea5880"},
        {"v3.1:none", "revert", 0, 224, "9d4254586564ed4b"},
        {"v3.1:none", "invalid", 0, 44, "6e908ef041240195"},
        {"v3.1:none", "loop", 0, 104, "c3b32ea8aa123fce"},
        {"v3.1:none", "gaslimit", 0, 204, "9681ab2a9d50ed48"},
        {"v3.1:none", "proxy", 0, 664, "faca30764a398380"},
        {"v3.1:none", "caller", 0, 484, "5d4f5b77dc3f358b"},
        {"v3.1:none", "factory", 0, 564, "b75c0ca64d52be8d"},
        {"v3.1:none", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"v3.1:none", "deploy.depositPricey", 0, 660486, "f2238ed0688a04c4"},
        {"v3.1:none", "deploy.initRevert", 16, 6, ""},
        {"v3.1:none", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"v3.1:none", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.1:none", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.1:none", "store.add", 0, 5009, ""},
        {"v3.1:none", "store.modify", 0, 5009, ""},
        {"v3.1:none", "store.same", 0, 5009, ""},
        {"v3.1:none", "store.delete", 0, 5009, ""},
        {"v3.1:none", "store.readd", 0, 5009, ""},
        {"v3.1:none", "store2.addDelete", 0, 10018, ""},
        {"v3.1:none", "store2.addModify", 0, 10018, ""},
        {"v3.1:none", "store2.modifyRestore", 0, 10018, ""},
        {"v3.1:none", "call.revert", 16, 18, "beced09521047d05"},
        {"v3.1:none", "call.invalid", 10, 0, "d07a663483805d25"},
        {"v3.1:none", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"v3.1:none", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"v3.1:none", "pre.ecrecover", 0, 5680, ""},
        {"v3.1:none", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"v3.1:none", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"v3.1:none", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"v3.1:none", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"v3.1:none", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"v3.1:none", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"v3.1:none", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"v3.1:none", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"v3.1:none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"v3.1:none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"v3.1:none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"v3.1:none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"v3.1:none", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"v3.1:none", "nested.create", 0, 34057, "cad5ce5651ac3c09"},
        {"v3.1:none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"v3.1:none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"v3.2:none", "store", 0, 164, "6767b8ab0fbe6acc"},
        {"v3.2:none", "store2", 0, 284, "1cd9ee2f457c0c78"},
        {"v3.2:none", "revert", 0, 224, "e60fd45fabb42bf8"},
        {"v3.2:none", "invalid", 0, 44, "ae8bde2a10e250c5"},
        {"v3.2:none", "loop", 0, 104, "5ed940453a2fdf53"},
        {"v3.2:none", "gaslimit", 0, 204, "6897b1d1be276879"},
        {"v3.2:none", "proxy", 0, 664, "ca242d3fe784e646"},
        {"v3.2:none", "caller", 0, 484, "8c61b60a0bbd4bac"},
        {"v3.2:none", "factory", 0, 564, "53c7b003a02551e9"},
        {"v3.2:none", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"v3.2:none", "deploy.depositPricey", 0, 660486, "6bb9ceda0f8aa89b"},
        {"v3.2:none", "deploy.initRevert", 16, 6, ""},
        {"v3.2:none", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"v3.2:none", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.2:none", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.2:none", "store.add", 0, 5009, ""},
        {"v3.2:none", "store.modify", 0, 5009, ""},
        {"v3.2:none", "store.same", 0, 5009, ""},
        {"v3.2:none", "store.delete", 0, 5009, ""},
        {"v3.2:none", "store.readd", 0, 5009, ""},
        {"v3.2:none", "store2.addDelete", 0, 10018, ""},
        {"v3.2:none", "store2.addModify", 0, 10018, ""},
        {"v3.2:none", "store2.modifyRestore", 0, 10018, ""},
        {"v3.2:none", "call.revert", 16, 18, "beced09521047d05"},
        {"v3.2:none", "call.invalid", 10, 0, "d07a663483805d25"},
        {"v3.2:none", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"v3.2:none", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"v3.2:none", "pre.ecrecover", 0, 5680, ""},
        {"v3.2:none", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"v3.2:none", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"v3.2:none", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"v3.2:none", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"v3.2:none", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"v3.2:none", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"v3.2:none", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"v3.2:none", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"v3.2:none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"v3.2:none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"v3.2:none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"v3.2:none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"v3.2:none", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"v3.2:none", "nested.create", 0, 34057, "5662933c9793279c"},
        {"v3.2:none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"v3.2:none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
};

const std::vector<Row> c_expectedDmc = {
        {"none", "store", 0, 164, "bcbac413cd2920d0"},
        {"none", "store2", 0, 284, "3b12130b2ee989a2"},
        {"none", "revert", 0, 224, "39ef4299ae7e89f1"},
        {"none", "invalid", 0, 44, "fb1e48d8b1bb423a"},
        {"none", "loop", 0, 104, "327ad946a146e285"},
        {"none", "gaslimit", 0, 204, "24e00f00c962c565"},
        {"none", "proxy", 0, 664, "ce347409cb0276b5"},
        {"none", "caller", 0, 484, "93b492f9c40ed23e"},
        {"none", "factory", 0, 564, "09d3f35240f01243"},
        {"none", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none", "deploy.depositPricey", 0, 660486, "5301a9c71b972e89"},
        {"none", "deploy.initRevert", 16, 6, ""},
        {"none", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none", "store.add", 0, 5009, ""},
        {"none", "store.modify", 0, 5009, ""},
        {"none", "store.same", 0, 5009, ""},
        {"none", "store.delete", 0, 5009, ""},
        {"none", "store.readd", 0, 5009, ""},
        {"none", "store2.addDelete", 0, 10018, ""},
        {"none", "store2.addModify", 0, 10018, ""},
        {"none", "store2.modifyRestore", 0, 10018, ""},
        {"none", "call.revert", 16, 18, "beced09521047d05"},
        {"none", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none", "pre.ecrecover", 0, 5680, ""},
        {"none", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"none", "nested.create", 0, 34057, "40c2a877c2aa2d1a"},
        {"none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+intrinsic", "store", 0, 54668, "4eb1f56332620824"},
        {"none+intrinsic", "store2", 0, 55952, "cd77a9c0cd4ce38b"},
        {"none+intrinsic", "revert", 0, 55328, "25929d586be70eb4"},
        {"none+intrinsic", "invalid", 0, 53408, "3bb1e529bde94390"},
        {"none+intrinsic", "loop", 0, 54044, "b39809102efa82f5"},
        {"none+intrinsic", "gaslimit", 0, 55112, "fe6d6e5360aacc02"},
        {"none+intrinsic", "proxy", 0, 60008, "39b0f341bd9b8115"},
        {"none+intrinsic", "caller", 0, 58064, "1f83c5b8825a67f2"},
        {"none+intrinsic", "factory", 0, 58952, "44dc22786fffc50e"},
        {"none+intrinsic", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic", "store.add", 0, 26149, ""},
        {"none+intrinsic", "store.modify", 0, 26149, ""},
        {"none+intrinsic", "store.same", 0, 26149, ""},
        {"none+intrinsic", "store.delete", 0, 26137, ""},
        {"none+intrinsic", "store.readd", 0, 26149, ""},
        {"none+intrinsic", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"none+intrinsic", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"none+intrinsic", "nested.create", 0, 73057, "5359a7093e857975"},
        {"none+intrinsic", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+balance", "store", 0, 164, "201bdb1de0cf18f5"},
        {"none+balance", "store2", 0, 284, "eb5cfacc59d3efc1"},
        {"none+balance", "revert", 0, 224, "b1286f4e822498d3"},
        {"none+balance", "invalid", 0, 44, "2804e754465cc2f0"},
        {"none+balance", "loop", 0, 104, "674889a22e5ec273"},
        {"none+balance", "gaslimit", 0, 204, "79da3daad3e76420"},
        {"none+balance", "proxy", 0, 664, "5e0e3a193fd739e7"},
        {"none+balance", "caller", 0, 484, "58f45e52f5f3aa67"},
        {"none+balance", "factory", 0, 564, "f1b21fd33edf312b"},
        {"none+balance", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+balance", "deploy.depositPricey", 0, 660486, "cca389e26eee0d8b"},
        {"none+balance", "deploy.initRevert", 16, 6, ""},
        {"none+balance", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+balance", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+balance", "transfer.value", 15, 21000, "8bb3f8f0805a3d18"},
        {"none+balance", "store.add", 0, 5009, ""},
        {"none+balance", "store.modify", 0, 5009, ""},
        {"none+balance", "store.same", 0, 5009, ""},
        {"none+balance", "store.delete", 0, 5009, ""},
        {"none+balance", "store.readd", 0, 5009, ""},
        {"none+balance", "store2.addDelete", 0, 10018, ""},
        {"none+balance", "store2.addModify", 0, 10018, ""},
        {"none+balance", "store2.modifyRestore", 0, 10018, ""},
        {"none+balance", "call.revert", 16, 18, "beced09521047d05"},
        {"none+balance", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+balance", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+balance", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+balance", "pre.ecrecover", 0, 5680, ""},
        {"none+balance", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+balance", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+balance", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+balance", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+balance", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+balance", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+balance", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+balance", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+balance", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+balance", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+balance", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+balance", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+balance", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"none+balance", "nested.create", 0, 34057, "a62ef0ad47b58d39"},
        {"none+balance", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+balance", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+cancun", "store", 0, 164, "cab9465e624ffe5b"},
        {"none+cancun", "store2", 0, 284, "66537c965cd87ea9"},
        {"none+cancun", "revert", 0, 224, "9d908473066b2eb9"},
        {"none+cancun", "invalid", 0, 44, "51f1801772d6d4b0"},
        {"none+cancun", "loop", 0, 104, "3ac1b2245ffdfc36"},
        {"none+cancun", "gaslimit", 0, 204, "070a22126c3d46c0"},
        {"none+cancun", "proxy", 0, 664, "329aa587c8596c68"},
        {"none+cancun", "caller", 0, 484, "8182552708535422"},
        {"none+cancun", "factory", 0, 564, "31637be23b25f0b0"},
        {"none+cancun", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+cancun", "deploy.depositPricey", 0, 660486, "5e96e57e658d08c0"},
        {"none+cancun", "deploy.initRevert", 16, 6, ""},
        {"none+cancun", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+cancun", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+cancun", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+cancun", "store.add", 0, 5009, ""},
        {"none+cancun", "store.modify", 0, 5009, ""},
        {"none+cancun", "store.same", 0, 5009, ""},
        {"none+cancun", "store.delete", 0, 5009, ""},
        {"none+cancun", "store.readd", 0, 5009, ""},
        {"none+cancun", "store2.addDelete", 0, 10018, ""},
        {"none+cancun", "store2.addModify", 0, 10018, ""},
        {"none+cancun", "store2.modifyRestore", 0, 10018, ""},
        {"none+cancun", "call.revert", 16, 18, "beced09521047d05"},
        {"none+cancun", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+cancun", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+cancun", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+cancun", "pre.ecrecover", 0, 5680, ""},
        {"none+cancun", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+cancun", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+cancun", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+cancun", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+cancun", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+cancun", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+cancun", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+cancun", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+cancun", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+cancun", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+cancun", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+cancun", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+cancun", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"none+cancun", "nested.create", 0, 34059, "679f9af7c29048db"},
        {"none+cancun", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+cancun", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+storageStatus", "store", 0, 164, "0c3db1c355ab470c"},
        {"none+storageStatus", "store2", 0, 284, "fe51ab70d338240e"},
        {"none+storageStatus", "revert", 0, 224, "ce9ed9a853b72ff2"},
        {"none+storageStatus", "invalid", 0, 44, "0f5332a0098b2cf9"},
        {"none+storageStatus", "loop", 0, 104, "161bba74d2d8e441"},
        {"none+storageStatus", "gaslimit", 0, 204, "32c8376d47e3e2ae"},
        {"none+storageStatus", "proxy", 0, 664, "eae67cc6f9d5638f"},
        {"none+storageStatus", "caller", 0, 484, "920298049fd4bf02"},
        {"none+storageStatus", "factory", 0, 564, "eb80f660c152309d"},
        {"none+storageStatus", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+storageStatus", "deploy.depositPricey", 0, 660486, "93029829d15cd192"},
        {"none+storageStatus", "deploy.initRevert", 16, 6, ""},
        {"none+storageStatus", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+storageStatus", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+storageStatus", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+storageStatus", "store.add", 0, 22109, ""},
        {"none+storageStatus", "store.modify", 0, 5009, ""},
        {"none+storageStatus", "store.same", 0, 5009, ""},
        {"none+storageStatus", "store.delete", 0, 5009, ""},
        {"none+storageStatus", "store.readd", 0, 22109, ""},
        {"none+storageStatus", "store2.addDelete", 0, 27118, ""},
        {"none+storageStatus", "store2.addModify", 0, 27118, ""},
        {"none+storageStatus", "store2.modifyRestore", 0, 10018, ""},
        {"none+storageStatus", "call.revert", 16, 18, "beced09521047d05"},
        {"none+storageStatus", "call.invalid", 10, 0, "d07a663483805d25"},
        {"none+storageStatus", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+storageStatus", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+storageStatus", "pre.ecrecover", 0, 5680, ""},
        {"none+storageStatus", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+storageStatus", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+storageStatus", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+storageStatus", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+storageStatus", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+storageStatus", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+storageStatus", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+storageStatus", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+storageStatus", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+storageStatus", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+storageStatus", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+storageStatus", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"none+storageStatus", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"none+storageStatus", "nested.create", 0, 34057, "c5dbc6cd76fe434b"},
        {"none+storageStatus", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+storageStatus", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+exceptionGasUsed", "store", 0, 164, "1abfce7038c5a9f5"},
        {"none+exceptionGasUsed", "store2", 0, 284, "1b194c2838dca59a"},
        {"none+exceptionGasUsed", "revert", 0, 224, "8960186312fb1414"},
        {"none+exceptionGasUsed", "invalid", 0, 44, "ece6d56684a9e2bd"},
        {"none+exceptionGasUsed", "loop", 0, 104, "8b0e8202a076a83b"},
        {"none+exceptionGasUsed", "gaslimit", 0, 204, "5ae3adb79e606aed"},
        {"none+exceptionGasUsed", "proxy", 0, 664, "8a799c335eaaebb5"},
        {"none+exceptionGasUsed", "caller", 0, 484, "4f301609ee535106"},
        {"none+exceptionGasUsed", "factory", 0, 564, "15aa65336a78163f"},
        {"none+exceptionGasUsed", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"none+exceptionGasUsed", "deploy.depositPricey", 0, 660486, "9a105e1d9a16c404"},
        {"none+exceptionGasUsed", "deploy.initRevert", 16, 6, ""},
        {"none+exceptionGasUsed", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+exceptionGasUsed", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"none+exceptionGasUsed", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"none+exceptionGasUsed", "store.add", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.modify", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.same", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.delete", 0, 5009, ""},
        {"none+exceptionGasUsed", "store.readd", 0, 5009, ""},
        {"none+exceptionGasUsed", "store2.addDelete", 0, 10018, ""},
        {"none+exceptionGasUsed", "store2.addModify", 0, 10018, ""},
        {"none+exceptionGasUsed", "store2.modifyRestore", 0, 10018, ""},
        {"none+exceptionGasUsed", "call.revert", 16, 18, "beced09521047d05"},
        {"none+exceptionGasUsed", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"none+exceptionGasUsed", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+exceptionGasUsed", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"none+exceptionGasUsed", "pre.ecrecover", 0, 5680, ""},
        {"none+exceptionGasUsed", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"none+exceptionGasUsed", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"none+exceptionGasUsed", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"none+exceptionGasUsed", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"none+exceptionGasUsed", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"none+exceptionGasUsed", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"none+exceptionGasUsed", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"none+exceptionGasUsed", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"none+exceptionGasUsed", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"none+exceptionGasUsed", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"none+exceptionGasUsed", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"none+exceptionGasUsed", "nested.invalid", 0, 2953181, "290decd9548b62a8"},
        {"none+exceptionGasUsed", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"none+exceptionGasUsed", "nested.create", 0, 34057, "a99bf0d3358f10d2"},
        {"none+exceptionGasUsed", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"none+exceptionGasUsed", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"none+intrinsic+balance", "store", 0, 54668, "f1eee7447fd6f29d"},
        {"none+intrinsic+balance", "store2", 0, 55952, "b3bab5b49dadcc68"},
        {"none+intrinsic+balance", "revert", 0, 55328, "fa248cfabb6110a6"},
        {"none+intrinsic+balance", "invalid", 0, 53408, "875ca5cb0e521862"},
        {"none+intrinsic+balance", "loop", 0, 54044, "7b823ff2baf2550d"},
        {"none+intrinsic+balance", "gaslimit", 0, 55112, "8084230e4021e452"},
        {"none+intrinsic+balance", "proxy", 0, 60008, "594a2cb41741566a"},
        {"none+intrinsic+balance", "caller", 0, 58064, "0532f8f906e3d7ac"},
        {"none+intrinsic+balance", "factory", 0, 58952, "7b01ce9c021737ff"},
        {"none+intrinsic+balance", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+balance", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+balance", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic+balance", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+balance", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+balance", "transfer.value", 15, 21000, "8bb3f8f0805a3d18"},
        {"none+intrinsic+balance", "store.add", 0, 26149, ""},
        {"none+intrinsic+balance", "store.modify", 0, 26149, ""},
        {"none+intrinsic+balance", "store.same", 0, 26149, ""},
        {"none+intrinsic+balance", "store.delete", 0, 26137, ""},
        {"none+intrinsic+balance", "store.readd", 0, 26149, ""},
        {"none+intrinsic+balance", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic+balance", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic+balance", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+balance", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+balance", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+balance", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+balance", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+balance", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+balance", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+balance", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+balance", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+balance", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+balance", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+balance", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+balance", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+balance", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+balance", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+balance", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic+balance", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+balance", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"none+intrinsic+balance", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"none+intrinsic+balance", "nested.create", 0, 73057, "ea9dc9d577d9bc2f"},
        {"none+intrinsic+balance", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+balance", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+intrinsic+cancun", "store", 0, 54670, "138458ce0c314f84"},
        {"none+intrinsic+cancun", "store2", 0, 55954, "2ce0f2d141ec7e52"},
        {"none+intrinsic+cancun", "revert", 0, 55330, "3c400c1ab976686f"},
        {"none+intrinsic+cancun", "invalid", 0, 53410, "16c9df723ca8e051"},
        {"none+intrinsic+cancun", "loop", 0, 54046, "310446c30a7463b8"},
        {"none+intrinsic+cancun", "gaslimit", 0, 55114, "5c6dce0fef307ce8"},
        {"none+intrinsic+cancun", "proxy", 0, 60012, "68c38af1c668cb6a"},
        {"none+intrinsic+cancun", "caller", 0, 58068, "82e095f62693d5c7"},
        {"none+intrinsic+cancun", "factory", 0, 58956, "ef790736af0e6561"},
        {"none+intrinsic+cancun", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+cancun", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+cancun", "deploy.initRevert", 16, 53064, ""},
        {"none+intrinsic+cancun", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+cancun", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+cancun", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+cancun", "store.add", 0, 26149, ""},
        {"none+intrinsic+cancun", "store.modify", 0, 26149, ""},
        {"none+intrinsic+cancun", "store.same", 0, 26149, ""},
        {"none+intrinsic+cancun", "store.delete", 0, 26137, ""},
        {"none+intrinsic+cancun", "store.readd", 0, 26149, ""},
        {"none+intrinsic+cancun", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic+cancun", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic+cancun", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+cancun", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+cancun", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+cancun", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+cancun", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+cancun", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+cancun", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+cancun", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+cancun", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+cancun", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+cancun", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+cancun", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+cancun", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+cancun", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+cancun", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+cancun", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"none+intrinsic+cancun", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+cancun", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"none+intrinsic+cancun", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"none+intrinsic+cancun", "nested.create", 0, 73059, "d5654a984863d38b"},
        {"none+intrinsic+cancun", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+cancun", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+intrinsic+storageStatus", "store", 0, 54668, "f1d613da346deb0e"},
        {"none+intrinsic+storageStatus", "store2", 0, 55952, "affe910ae6a3844c"},
        {"none+intrinsic+storageStatus", "revert", 0, 55328, "02ae13e9ef52f953"},
        {"none+intrinsic+storageStatus", "invalid", 0, 53408, "5ccca2665c729282"},
        {"none+intrinsic+storageStatus", "loop", 0, 54044, "1e12a3d8da75d2d6"},
        {"none+intrinsic+storageStatus", "gaslimit", 0, 55112, "483239edf0af4097"},
        {"none+intrinsic+storageStatus", "proxy", 0, 60008, "2fb128d8779af66f"},
        {"none+intrinsic+storageStatus", "caller", 0, 58064, "1de04d3ed47ca70c"},
        {"none+intrinsic+storageStatus", "factory", 0, 58952, "e36f46f4d164399c"},
        {"none+intrinsic+storageStatus", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+storageStatus", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+storageStatus", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic+storageStatus", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+storageStatus", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+storageStatus", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+storageStatus", "store.add", 0, 43249, ""},
        {"none+intrinsic+storageStatus", "store.modify", 0, 26149, ""},
        {"none+intrinsic+storageStatus", "store.same", 0, 26149, ""},
        {"none+intrinsic+storageStatus", "store.delete", 0, 26137, ""},
        {"none+intrinsic+storageStatus", "store.readd", 0, 43249, ""},
        {"none+intrinsic+storageStatus", "store2.addDelete", 0, 48386, ""},
        {"none+intrinsic+storageStatus", "store2.addModify", 0, 48398, ""},
        {"none+intrinsic+storageStatus", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+storageStatus", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+storageStatus", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"none+intrinsic+storageStatus", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+storageStatus", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+storageStatus", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+storageStatus", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+storageStatus", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+storageStatus", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+storageStatus", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+storageStatus", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+storageStatus", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+storageStatus", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+storageStatus", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+storageStatus", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+storageStatus", "nested.store", 0, 29003, "b10e2d527612073b"},
        {"none+intrinsic+storageStatus", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+storageStatus", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"none+intrinsic+storageStatus", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"none+intrinsic+storageStatus", "nested.create", 0, 73057, "ad8168c1213f6533"},
        {"none+intrinsic+storageStatus", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+storageStatus", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"none+intrinsic+exceptionGasUsed", "store", 0, 54668, "2f861a95a4f2b99e"},
        {"none+intrinsic+exceptionGasUsed", "store2", 0, 55952, "5d9f8fc5f735b2b7"},
        {"none+intrinsic+exceptionGasUsed", "revert", 0, 55328, "2651631625cea18d"},
        {"none+intrinsic+exceptionGasUsed", "invalid", 0, 53408, "cf89c51fbe626d19"},
        {"none+intrinsic+exceptionGasUsed", "loop", 0, 54044, "d0077eb8c529661d"},
        {"none+intrinsic+exceptionGasUsed", "gaslimit", 0, 55112, "60439cda6713136f"},
        {"none+intrinsic+exceptionGasUsed", "proxy", 0, 60008, "07676f22a0977bef"},
        {"none+intrinsic+exceptionGasUsed", "caller", 0, 58064, "b9c824d07786a5ab"},
        {"none+intrinsic+exceptionGasUsed", "factory", 0, 58952, "d7f810d84e986095"},
        {"none+intrinsic+exceptionGasUsed", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"none+intrinsic+exceptionGasUsed", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"none+intrinsic+exceptionGasUsed", "deploy.initRevert", 16, 53062, ""},
        {"none+intrinsic+exceptionGasUsed", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+exceptionGasUsed", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+exceptionGasUsed", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"none+intrinsic+exceptionGasUsed", "store.add", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store.modify", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store.same", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store.delete", 0, 26137, ""},
        {"none+intrinsic+exceptionGasUsed", "store.readd", 0, 26149, ""},
        {"none+intrinsic+exceptionGasUsed", "store2.addDelete", 0, 31286, ""},
        {"none+intrinsic+exceptionGasUsed", "store2.addModify", 0, 31298, ""},
        {"none+intrinsic+exceptionGasUsed", "store2.modifyRestore", 0, 31298, ""},
        {"none+intrinsic+exceptionGasUsed", "call.revert", 16, 21018, "beced09521047d05"},
        {"none+intrinsic+exceptionGasUsed", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"none+intrinsic+exceptionGasUsed", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"none+intrinsic+exceptionGasUsed", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecrecover", 0, 27332, ""},
        {"none+intrinsic+exceptionGasUsed", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"none+intrinsic+exceptionGasUsed", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"none+intrinsic+exceptionGasUsed", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"none+intrinsic+exceptionGasUsed", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"none+intrinsic+exceptionGasUsed", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"none+intrinsic+exceptionGasUsed", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"none+intrinsic+exceptionGasUsed", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"none+intrinsic+exceptionGasUsed", "nested.store", 0, 29003, "b10e2d527612073b"},
        {"none+intrinsic+exceptionGasUsed", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"none+intrinsic+exceptionGasUsed", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"none+intrinsic+exceptionGasUsed", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"none+intrinsic+exceptionGasUsed", "nested.create", 0, 73057, "0680b9f43bb8549e"},
        {"none+intrinsic+exceptionGasUsed", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"none+intrinsic+exceptionGasUsed", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis", "store", 0, 54668, "94e2c59e2dcf95bc"},
        {"genesis", "store2", 0, 55952, "56b65b7c44a5b0d5"},
        {"genesis", "revert", 0, 55328, "c0109911a9e80ee3"},
        {"genesis", "invalid", 0, 53408, "347361e2b3b683d7"},
        {"genesis", "loop", 0, 54044, "8939c7e831bb3908"},
        {"genesis", "gaslimit", 0, 55112, "1491b357d7f2d809"},
        {"genesis", "proxy", 0, 60008, "3891799a58efac3d"},
        {"genesis", "caller", 0, 58064, "e4ecdae2be708f89"},
        {"genesis", "factory", 0, 58952, "348057a110cc0f3c"},
        {"genesis", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis", "deploy.initRevert", 16, 53062, ""},
        {"genesis", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis", "store.add", 0, 43249, ""},
        {"genesis", "store.modify", 0, 26149, ""},
        {"genesis", "store.same", 0, 26149, ""},
        {"genesis", "store.delete", 0, 26137, ""},
        {"genesis", "store.readd", 0, 43249, ""},
        {"genesis", "store2.addDelete", 0, 48386, ""},
        {"genesis", "store2.addModify", 0, 48398, ""},
        {"genesis", "store2.modifyRestore", 0, 31298, ""},
        {"genesis", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis", "pre.ecrecover", 0, 27332, ""},
        {"genesis", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"genesis", "nested.create", 0, 73057, "0c98cee5c70afc27"},
        {"genesis", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis-intrinsic", "store", 0, 164, "ba78629a0e08a772"},
        {"genesis-intrinsic", "store2", 0, 284, "4357bab8fae73cb5"},
        {"genesis-intrinsic", "revert", 0, 224, "1406e5a3b1bb5208"},
        {"genesis-intrinsic", "invalid", 0, 44, "fa143197b5b65b18"},
        {"genesis-intrinsic", "loop", 0, 104, "bb8048910e043659"},
        {"genesis-intrinsic", "gaslimit", 0, 204, "b081b03b43401c50"},
        {"genesis-intrinsic", "proxy", 0, 664, "e015260950d226ce"},
        {"genesis-intrinsic", "caller", 0, 484, "22292e707fa0dc9a"},
        {"genesis-intrinsic", "factory", 0, 564, "caecb6dcd21ee634"},
        {"genesis-intrinsic", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"genesis-intrinsic", "deploy.depositPricey", 0, 660486, "11acc11b4f8226cc"},
        {"genesis-intrinsic", "deploy.initRevert", 16, 6, ""},
        {"genesis-intrinsic", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis-intrinsic", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"genesis-intrinsic", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"genesis-intrinsic", "store.add", 0, 22109, ""},
        {"genesis-intrinsic", "store.modify", 0, 5009, ""},
        {"genesis-intrinsic", "store.same", 0, 5009, ""},
        {"genesis-intrinsic", "store.delete", 0, 5009, ""},
        {"genesis-intrinsic", "store.readd", 0, 22109, ""},
        {"genesis-intrinsic", "store2.addDelete", 0, 27118, ""},
        {"genesis-intrinsic", "store2.addModify", 0, 27118, ""},
        {"genesis-intrinsic", "store2.modifyRestore", 0, 10018, ""},
        {"genesis-intrinsic", "call.revert", 16, 18, "beced09521047d05"},
        {"genesis-intrinsic", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis-intrinsic", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis-intrinsic", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"genesis-intrinsic", "pre.ecrecover", 0, 5680, ""},
        {"genesis-intrinsic", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"genesis-intrinsic", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"genesis-intrinsic", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"genesis-intrinsic", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"genesis-intrinsic", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"genesis-intrinsic", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"genesis-intrinsic", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"genesis-intrinsic", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"genesis-intrinsic", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"genesis-intrinsic", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"genesis-intrinsic", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"genesis-intrinsic", "nested.invalid", 0, 2953181, "290decd9548b62a8"},
        {"genesis-intrinsic", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"genesis-intrinsic", "nested.create", 0, 34057, "34cc08f555102326"},
        {"genesis-intrinsic", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"genesis-intrinsic", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"genesis+balance", "store", 0, 54668, "82d89b9bbac6ae86"},
        {"genesis+balance", "store2", 0, 55952, "d4914de1eca7ee85"},
        {"genesis+balance", "revert", 0, 55328, "f6ab5acb5c200efd"},
        {"genesis+balance", "invalid", 0, 53408, "73cba32b8cea9b4f"},
        {"genesis+balance", "loop", 0, 54044, "92a4893c74b3b143"},
        {"genesis+balance", "gaslimit", 0, 55112, "6b5b9c372e299646"},
        {"genesis+balance", "proxy", 0, 60008, "379f5e0aed455a1b"},
        {"genesis+balance", "caller", 0, 58064, "d7b89352e9670fd3"},
        {"genesis+balance", "factory", 0, 58952, "d00ceb43558f9ff8"},
        {"genesis+balance", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+balance", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+balance", "deploy.initRevert", 16, 53062, ""},
        {"genesis+balance", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+balance", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+balance", "transfer.value", 15, 21000, "8bb3f8f0805a3d18"},
        {"genesis+balance", "store.add", 0, 43249, ""},
        {"genesis+balance", "store.modify", 0, 26149, ""},
        {"genesis+balance", "store.same", 0, 26149, ""},
        {"genesis+balance", "store.delete", 0, 26137, ""},
        {"genesis+balance", "store.readd", 0, 43249, ""},
        {"genesis+balance", "store2.addDelete", 0, 48386, ""},
        {"genesis+balance", "store2.addModify", 0, 48398, ""},
        {"genesis+balance", "store2.modifyRestore", 0, 31298, ""},
        {"genesis+balance", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+balance", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+balance", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+balance", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+balance", "pre.ecrecover", 0, 27332, ""},
        {"genesis+balance", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis+balance", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis+balance", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis+balance", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis+balance", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis+balance", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis+balance", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis+balance", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis+balance", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis+balance", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis+balance", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis+balance", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis+balance", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"genesis+balance", "nested.create", 0, 73057, "6f3f543b80116a4e"},
        {"genesis+balance", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis+balance", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis+cancun", "store", 0, 54670, "08cd8da1eca1d0ee"},
        {"genesis+cancun", "store2", 0, 55954, "e7d4f8647c203231"},
        {"genesis+cancun", "revert", 0, 55330, "1c17b4d5687ef6e3"},
        {"genesis+cancun", "invalid", 0, 53410, "20419cbe6630acaf"},
        {"genesis+cancun", "loop", 0, 54046, "e71f2b3a44ba401d"},
        {"genesis+cancun", "gaslimit", 0, 55114, "12b922646f6160dc"},
        {"genesis+cancun", "proxy", 0, 60012, "1e4cde5ff81a4f68"},
        {"genesis+cancun", "caller", 0, 58068, "9df89b8772f0e970"},
        {"genesis+cancun", "factory", 0, 58956, "c6c9fac8a5bb4bb3"},
        {"genesis+cancun", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+cancun", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+cancun", "deploy.initRevert", 16, 53064, ""},
        {"genesis+cancun", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+cancun", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+cancun", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+cancun", "store.add", 0, 43249, ""},
        {"genesis+cancun", "store.modify", 0, 26149, ""},
        {"genesis+cancun", "store.same", 0, 26149, ""},
        {"genesis+cancun", "store.delete", 0, 26137, ""},
        {"genesis+cancun", "store.readd", 0, 43249, ""},
        {"genesis+cancun", "store2.addDelete", 0, 48386, ""},
        {"genesis+cancun", "store2.addModify", 0, 48398, ""},
        {"genesis+cancun", "store2.modifyRestore", 0, 31298, ""},
        {"genesis+cancun", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+cancun", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+cancun", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+cancun", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+cancun", "pre.ecrecover", 0, 27332, ""},
        {"genesis+cancun", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis+cancun", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis+cancun", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis+cancun", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis+cancun", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis+cancun", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis+cancun", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis+cancun", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis+cancun", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis+cancun", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis+cancun", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis+cancun", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis+cancun", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"genesis+cancun", "nested.create", 0, 73059, "210bf29dcc2361e7"},
        {"genesis+cancun", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis+cancun", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis+prague", "store", 0, 54670, "2c4c023568ff70d6"},
        {"genesis+prague", "store2", 0, 55954, "a1b4190894624ea5"},
        {"genesis+prague", "revert", 0, 55330, "7f60c66c1e747130"},
        {"genesis+prague", "invalid", 0, 53410, "8313220df2957792"},
        {"genesis+prague", "loop", 0, 54046, "5e38e832b24cafae"},
        {"genesis+prague", "gaslimit", 0, 55114, "3a20da9fb6d0ffaf"},
        {"genesis+prague", "proxy", 0, 60012, "a767033422710116"},
        {"genesis+prague", "caller", 0, 58068, "b4f024981414a76b"},
        {"genesis+prague", "factory", 0, 58956, "1b559b21e72bad69"},
        {"genesis+prague", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+prague", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+prague", "deploy.initRevert", 16, 53064, ""},
        {"genesis+prague", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+prague", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+prague", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+prague", "store.add", 0, 43459, ""},
        {"genesis+prague", "store.modify", 0, 26359, ""},
        {"genesis+prague", "store.same", 0, 26359, ""},
        {"genesis+prague", "store.delete", 0, 26329, ""},
        {"genesis+prague", "store.readd", 0, 43459, ""},
        {"genesis+prague", "store2.addDelete", 0, 48788, ""},
        {"genesis+prague", "store2.addModify", 0, 48818, ""},
        {"genesis+prague", "store2.modifyRestore", 0, 31718, ""},
        {"genesis+prague", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+prague", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+prague", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+prague", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+prague", "pre.ecrecover", 0, 28310, ""},
        {"genesis+prague", "pre.sha256", 0, 24207, "6b273558f4f016a3"},
        {"genesis+prague", "pre.ripemd160", 0, 24855, "592a516381074890"},
        {"genesis+prague", "pre.identity", 0, 26605, "f7363c7e1636e179"},
        {"genesis+prague", "pre.modexp", 0, 25203, "69c322e3248a5dfc"},
        {"genesis+prague", "pre.ecadd", 0, 25466, "ad3228b676f7d3cd"},
        {"genesis+prague", "pre.ecmul", 0, 30990, "ad3228b676f7d3cd"},
        {"genesis+prague", "pre.ecpairing", 0, 69012, "b10e2d527612073b"},
        {"genesis+prague", "pre.blake2f", 0, 26256, "516f9e1d688a5036"},
        {"genesis+prague", "pre.fiscoKeccak", 0, 25342, "b8e12eedbb60e532"},
        {"genesis+prague", "nested.store", 0, 29537, "b10e2d527612073b"},
        {"genesis+prague", "nested.revert", 0, 24576, "290decd9548b62a8"},
        {"genesis+prague", "nested.invalid", 0, 2953524, "290decd9548b62a8"},
        {"genesis+prague", "nested.noCode", 0, 23988, "290decd9548b62a8"},
        {"genesis+prague", "nested.create", 0, 73059, "d786a45a95c9f31d"},
        {"genesis+prague", "fisco.keccak", 0, 22279, "b8e12eedbb60e532"},
        {"genesis+prague", "fisco.createKVTable", 15, 24520, "0110a620bf3f5175"},
        {"genesis+osaka", "store", 0, 54670, "65ed38f281bfffd5"},
        {"genesis+osaka", "store2", 0, 55954, "89889f05d3b08acf"},
        {"genesis+osaka", "revert", 0, 55330, "b3d91da378bb3346"},
        {"genesis+osaka", "invalid", 0, 53410, "c7a947b8ce6dcb10"},
        {"genesis+osaka", "loop", 0, 54046, "57be466626f2451c"},
        {"genesis+osaka", "gaslimit", 0, 55114, "8f222e4bcb68001d"},
        {"genesis+osaka", "proxy", 0, 60012, "ee61bfa691d398ee"},
        {"genesis+osaka", "caller", 0, 58068, "cedc4765ebfe942f"},
        {"genesis+osaka", "factory", 0, 58956, "25664a03a8ffd8ba"},
        {"genesis+osaka", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis+osaka", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis+osaka", "deploy.initRevert", 16, 53064, ""},
        {"genesis+osaka", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis+osaka", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+osaka", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis+osaka", "store.add", 0, 43459, ""},
        {"genesis+osaka", "store.modify", 0, 26359, ""},
        {"genesis+osaka", "store.same", 0, 26359, ""},
        {"genesis+osaka", "store.delete", 0, 26329, ""},
        {"genesis+osaka", "store.readd", 0, 43459, ""},
        {"genesis+osaka", "store2.addDelete", 0, 48788, ""},
        {"genesis+osaka", "store2.addModify", 0, 48818, ""},
        {"genesis+osaka", "store2.modifyRestore", 0, 31718, ""},
        {"genesis+osaka", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis+osaka", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis+osaka", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis+osaka", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis+osaka", "pre.ecrecover", 0, 28310, ""},
        {"genesis+osaka", "pre.sha256", 0, 24207, "6b273558f4f016a3"},
        {"genesis+osaka", "pre.ripemd160", 0, 24855, "592a516381074890"},
        {"genesis+osaka", "pre.identity", 0, 26605, "f7363c7e1636e179"},
        {"genesis+osaka", "pre.modexp", 0, 25203, "69c322e3248a5dfc"},
        {"genesis+osaka", "pre.ecadd", 0, 25466, "ad3228b676f7d3cd"},
        {"genesis+osaka", "pre.ecmul", 0, 30990, "ad3228b676f7d3cd"},
        {"genesis+osaka", "pre.ecpairing", 0, 69012, "b10e2d527612073b"},
        {"genesis+osaka", "pre.blake2f", 0, 26256, "516f9e1d688a5036"},
        {"genesis+osaka", "pre.fiscoKeccak", 0, 25342, "b8e12eedbb60e532"},
        {"genesis+osaka", "nested.store", 0, 29567, "b10e2d527612073b"},
        {"genesis+osaka", "nested.revert", 0, 24576, "290decd9548b62a8"},
        {"genesis+osaka", "nested.invalid", 0, 2953524, "290decd9548b62a8"},
        {"genesis+osaka", "nested.noCode", 0, 23988, "290decd9548b62a8"},
        {"genesis+osaka", "nested.create", 0, 73059, "1b7dd5f4f0480319"},
        {"genesis+osaka", "fisco.keccak", 0, 22279, "b8e12eedbb60e532"},
        {"genesis+osaka", "fisco.createKVTable", 15, 24520, "0110a620bf3f5175"},
        {"genesis-storageStatus", "store", 0, 54668, "ffdc8e7f8423dbfd"},
        {"genesis-storageStatus", "store2", 0, 55952, "d7e88590c8cbbf09"},
        {"genesis-storageStatus", "revert", 0, 55328, "20d8103f9b342dc7"},
        {"genesis-storageStatus", "invalid", 0, 53408, "b061d2849acb97ea"},
        {"genesis-storageStatus", "loop", 0, 54044, "a912c0fb2798341e"},
        {"genesis-storageStatus", "gaslimit", 0, 55112, "670b8a370fcc396a"},
        {"genesis-storageStatus", "proxy", 0, 60008, "c78e48324f169c42"},
        {"genesis-storageStatus", "caller", 0, 58064, "b1ca9e128a972c21"},
        {"genesis-storageStatus", "factory", 0, 58952, "34603ec342d1f107"},
        {"genesis-storageStatus", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis-storageStatus", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis-storageStatus", "deploy.initRevert", 16, 53062, ""},
        {"genesis-storageStatus", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis-storageStatus", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-storageStatus", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-storageStatus", "store.add", 0, 26149, ""},
        {"genesis-storageStatus", "store.modify", 0, 26149, ""},
        {"genesis-storageStatus", "store.same", 0, 26149, ""},
        {"genesis-storageStatus", "store.delete", 0, 26137, ""},
        {"genesis-storageStatus", "store.readd", 0, 26149, ""},
        {"genesis-storageStatus", "store2.addDelete", 0, 31286, ""},
        {"genesis-storageStatus", "store2.addModify", 0, 31298, ""},
        {"genesis-storageStatus", "store2.modifyRestore", 0, 31298, ""},
        {"genesis-storageStatus", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis-storageStatus", "call.invalid", 10, 3000000, "d07a663483805d25"},
        {"genesis-storageStatus", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis-storageStatus", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis-storageStatus", "pre.ecrecover", 0, 27332, ""},
        {"genesis-storageStatus", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis-storageStatus", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis-storageStatus", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis-storageStatus", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis-storageStatus", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis-storageStatus", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis-storageStatus", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis-storageStatus", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis-storageStatus", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis-storageStatus", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis-storageStatus", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis-storageStatus", "nested.invalid", 0, 2953515, "290decd9548b62a8"},
        {"genesis-storageStatus", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"genesis-storageStatus", "nested.create", 0, 73057, "af6b2a99b62cb459"},
        {"genesis-storageStatus", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis-storageStatus", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"genesis-exceptionGasUsed", "store", 0, 54668, "10432116496f92ba"},
        {"genesis-exceptionGasUsed", "store2", 0, 55952, "b521bae2fab7960d"},
        {"genesis-exceptionGasUsed", "revert", 0, 55328, "6d09f9bb7d6979b3"},
        {"genesis-exceptionGasUsed", "invalid", 0, 53408, "3a74dbbeb4cf48cb"},
        {"genesis-exceptionGasUsed", "loop", 0, 54044, "64fe21a91e395af2"},
        {"genesis-exceptionGasUsed", "gaslimit", 0, 55112, "c4d1691e6cf36363"},
        {"genesis-exceptionGasUsed", "proxy", 0, 60008, "3c68dd7a6b8ca752"},
        {"genesis-exceptionGasUsed", "caller", 0, 58064, "352125dd0f6af578"},
        {"genesis-exceptionGasUsed", "factory", 0, 58952, "16d4b6cb04b103a3"},
        {"genesis-exceptionGasUsed", "deploy.overMaxSize", 12, 3000000, "f6ce409b8fe309fa"},
        {"genesis-exceptionGasUsed", "deploy.depositPricey", 12, 3000000, "ae528383702d50cf"},
        {"genesis-exceptionGasUsed", "deploy.initRevert", 16, 53062, ""},
        {"genesis-exceptionGasUsed", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"genesis-exceptionGasUsed", "transfer", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-exceptionGasUsed", "transfer.value", 19, 21000, "80fbc8f8f83d7a74"},
        {"genesis-exceptionGasUsed", "store.add", 0, 43249, ""},
        {"genesis-exceptionGasUsed", "store.modify", 0, 26149, ""},
        {"genesis-exceptionGasUsed", "store.same", 0, 26149, ""},
        {"genesis-exceptionGasUsed", "store.delete", 0, 26137, ""},
        {"genesis-exceptionGasUsed", "store.readd", 0, 43249, ""},
        {"genesis-exceptionGasUsed", "store2.addDelete", 0, 48386, ""},
        {"genesis-exceptionGasUsed", "store2.addModify", 0, 48398, ""},
        {"genesis-exceptionGasUsed", "store2.modifyRestore", 0, 31298, ""},
        {"genesis-exceptionGasUsed", "call.revert", 16, 21018, "beced09521047d05"},
        {"genesis-exceptionGasUsed", "call.invalid", 10, 21000, "d07a663483805d25"},
        {"genesis-exceptionGasUsed", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"genesis-exceptionGasUsed", "call.gaslimit", 0, 21017, "40ea3c03c8f719cb"},
        {"genesis-exceptionGasUsed", "pre.ecrecover", 0, 27332, ""},
        {"genesis-exceptionGasUsed", "pre.sha256", 0, 23925, "6b273558f4f016a3"},
        {"genesis-exceptionGasUsed", "pre.ripemd160", 0, 24573, "592a516381074890"},
        {"genesis-exceptionGasUsed", "pre.identity", 0, 24859, "f7363c7e1636e179"},
        {"genesis-exceptionGasUsed", "pre.modexp", 0, 24291, "69c322e3248a5dfc"},
        {"genesis-exceptionGasUsed", "pre.ecadd", 0, 24488, "ad3228b676f7d3cd"},
        {"genesis-exceptionGasUsed", "pre.ecmul", 0, 30204, "ad3228b676f7d3cd"},
        {"genesis-exceptionGasUsed", "pre.ecpairing", 0, 68802, "b10e2d527612073b"},
        {"genesis-exceptionGasUsed", "pre.blake2f", 0, 24732, "516f9e1d688a5036"},
        {"genesis-exceptionGasUsed", "pre.fiscoKeccak", 0, 24352, "b8e12eedbb60e532"},
        {"genesis-exceptionGasUsed", "nested.store", 0, 29015, "b10e2d527612073b"},
        {"genesis-exceptionGasUsed", "nested.revert", 0, 24024, "290decd9548b62a8"},
        {"genesis-exceptionGasUsed", "nested.invalid", 0, 24006, "290decd9548b62a8"},
        {"genesis-exceptionGasUsed", "nested.noCode", 0, 23778, "290decd9548b62a8"},
        {"genesis-exceptionGasUsed", "nested.create", 0, 73057, "6de47808d2b2cae6"},
        {"genesis-exceptionGasUsed", "fisco.keccak", 0, 21517, "b8e12eedbb60e532"},
        {"genesis-exceptionGasUsed", "fisco.createKVTable", 15, 22408, "0110a620bf3f5175"},
        {"v3.0:none", "store", 0, 164, "43755c06e310f7a5"},
        {"v3.0:none", "store2", 0, 284, "4dd91f22b6b97d38"},
        {"v3.0:none", "revert", 0, 224, "9987b561f4ad9718"},
        {"v3.0:none", "invalid", 0, 44, "4dcb6f6d2bf642de"},
        {"v3.0:none", "loop", 0, 104, "5f6f374853c20377"},
        {"v3.0:none", "gaslimit", 0, 204, "d3dbf9acdd5e0a4a"},
        {"v3.0:none", "proxy", 0, 664, "a3d0e8f76387c9a3"},
        {"v3.0:none", "caller", 0, 484, "0e92825cdb2f9e6b"},
        {"v3.0:none", "factory", 0, 564, "8435db01527a0845"},
        {"v3.0:none", "deploy.overMaxSize", 12, 2195593, "2e95c9ed2b9e5eba"},
        {"v3.0:none", "deploy.depositPricey", 0, 660486, "fea65080e766b0a8"},
        {"v3.0:none", "deploy.initRevert", 16, 6, ""},
        {"v3.0:none", "deploy.initLoop", 12, 3000000, "6e2fbd89d498da8e"},
        {"v3.0:none", "transfer", 19, 0, ""},
        {"v3.0:none", "transfer.value", 19, 0, ""},
        {"v3.0:none", "store.add", 0, 5009, ""},
        {"v3.0:none", "store.modify", 0, 5009, ""},
        {"v3.0:none", "store.same", 0, 5009, ""},
        {"v3.0:none", "store.delete", 0, 5009, ""},
        {"v3.0:none", "store.readd", 0, 5009, ""},
        {"v3.0:none", "store2.addDelete", 0, 10018, ""},
        {"v3.0:none", "store2.addModify", 0, 10018, ""},
        {"v3.0:none", "store2.modifyRestore", 0, 10018, ""},
        {"v3.0:none", "call.revert", 16, 18, "beced09521047d05"},
        {"v3.0:none", "call.invalid", 10, 0, ""},
        {"v3.0:none", "call.loop", 12, 3000000, ""},
        {"v3.0:none", "call.gaslimit", 0, 17, "91fac2e69f436220"},
        {"v3.0:none", "pre.ecrecover", 0, 2950183, ""},
        {"v3.0:none", "pre.sha256", 0, 2953114, "6b273558f4f016a3"},
        {"v3.0:none", "pre.ripemd160", 0, 2952466, "592a516381074890"},
        {"v3.0:none", "pre.identity", 0, 2953168, "f7363c7e1636e179"},
        {"v3.0:none", "pre.modexp", 0, 2953186, "69c322e3248a5dfc"},
        {"v3.0:none", "pre.ecadd", 0, 2953039, "ad3228b676f7d3cd"},
        {"v3.0:none", "pre.ecmul", 0, 2947189, "ad3228b676f7d3cd"},
        {"v3.0:none", "pre.ecpairing", 0, 2908189, "b10e2d527612073b"},
        {"v3.0:none", "pre.blake2f", 0, 2953177, "516f9e1d688a5036"},
        {"v3.0:none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"v3.0:none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"v3.0:none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"v3.0:none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"v3.0:none", "nested.noCode", 0, 2638, "290decd9548b62a8"},
        {"v3.0:none", "nested.create", 0, 34057, "c4efd4d1a36198ca"},
        {"v3.0:none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"v3.0:none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"v3.1:none", "store", 0, 164, "d4b6934fae13fea0"},
        {"v3.1:none", "store2", 0, 284, "f640ca704d545724"},
        {"v3.1:none", "revert", 0, 224, "3811a3249c89695b"},
        {"v3.1:none", "invalid", 0, 44, "2c0d75e7b7094642"},
        {"v3.1:none", "loop", 0, 104, "b9f9cd81114ed68a"},
        {"v3.1:none", "gaslimit", 0, 204, "36d12be48545a530"},
        {"v3.1:none", "proxy", 0, 664, "a7bd5e801bd9dc6d"},
        {"v3.1:none", "caller", 0, 484, "91f0f6b12b0b2168"},
        {"v3.1:none", "factory", 0, 564, "2abebc7cd6643f2f"},
        {"v3.1:none", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"v3.1:none", "deploy.depositPricey", 0, 660486, "cea78980f90ca408"},
        {"v3.1:none", "deploy.initRevert", 16, 6, ""},
        {"v3.1:none", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"v3.1:none", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.1:none", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.1:none", "store.add", 0, 5009, ""},
        {"v3.1:none", "store.modify", 0, 5009, ""},
        {"v3.1:none", "store.same", 0, 5009, ""},
        {"v3.1:none", "store.delete", 0, 5009, ""},
        {"v3.1:none", "store.readd", 0, 5009, ""},
        {"v3.1:none", "store2.addDelete", 0, 10018, ""},
        {"v3.1:none", "store2.addModify", 0, 10018, ""},
        {"v3.1:none", "store2.modifyRestore", 0, 10018, ""},
        {"v3.1:none", "call.revert", 16, 18, "beced09521047d05"},
        {"v3.1:none", "call.invalid", 10, 0, "d07a663483805d25"},
        {"v3.1:none", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"v3.1:none", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"v3.1:none", "pre.ecrecover", 0, 5680, ""},
        {"v3.1:none", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"v3.1:none", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"v3.1:none", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"v3.1:none", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"v3.1:none", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"v3.1:none", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"v3.1:none", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"v3.1:none", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"v3.1:none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"v3.1:none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"v3.1:none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"v3.1:none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"v3.1:none", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"v3.1:none", "nested.create", 0, 34057, "f8b01336ef4dd072"},
        {"v3.1:none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"v3.1:none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
        {"v3.2:none", "store", 0, 164, "0a9ae54bd014eaf6"},
        {"v3.2:none", "store2", 0, 284, "7140e21c537c1395"},
        {"v3.2:none", "revert", 0, 224, "9d34ae3f04694223"},
        {"v3.2:none", "invalid", 0, 44, "3ada3084617dc2ba"},
        {"v3.2:none", "loop", 0, 104, "1aaaea9d44a086f2"},
        {"v3.2:none", "gaslimit", 0, 204, "854d850031fb93ac"},
        {"v3.2:none", "proxy", 0, 664, "b6cbf10803b67579"},
        {"v3.2:none", "caller", 0, 484, "0a2a28e544530880"},
        {"v3.2:none", "factory", 0, 564, "1a00bec199bc9261"},
        {"v3.2:none", "deploy.overMaxSize", 12, 2195593, "f6ce409b8fe309fa"},
        {"v3.2:none", "deploy.depositPricey", 0, 660486, "391bec6636115d58"},
        {"v3.2:none", "deploy.initRevert", 16, 6, ""},
        {"v3.2:none", "deploy.initLoop", 12, 3000000, "984705b23b630c84"},
        {"v3.2:none", "transfer", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.2:none", "transfer.value", 19, 0, "80fbc8f8f83d7a74"},
        {"v3.2:none", "store.add", 0, 5009, ""},
        {"v3.2:none", "store.modify", 0, 5009, ""},
        {"v3.2:none", "store.same", 0, 5009, ""},
        {"v3.2:none", "store.delete", 0, 5009, ""},
        {"v3.2:none", "store.readd", 0, 5009, ""},
        {"v3.2:none", "store2.addDelete", 0, 10018, ""},
        {"v3.2:none", "store2.addModify", 0, 10018, ""},
        {"v3.2:none", "store2.modifyRestore", 0, 10018, ""},
        {"v3.2:none", "call.revert", 16, 18, "beced09521047d05"},
        {"v3.2:none", "call.invalid", 10, 0, "d07a663483805d25"},
        {"v3.2:none", "call.loop", 12, 3000000, "984705b23b630c84"},
        {"v3.2:none", "call.gaslimit", 0, 17, "40ea3c03c8f719cb"},
        {"v3.2:none", "pre.ecrecover", 0, 5680, ""},
        {"v3.2:none", "pre.sha256", 0, 2737, "6b273558f4f016a3"},
        {"v3.2:none", "pre.ripemd160", 0, 3385, "592a516381074890"},
        {"v3.2:none", "pre.identity", 0, 2695, "f7363c7e1636e179"},
        {"v3.2:none", "pre.modexp", 0, 2683, "69c322e3248a5dfc"},
        {"v3.2:none", "pre.ecadd", 0, 2836, "ad3228b676f7d3cd"},
        {"v3.2:none", "pre.ecmul", 0, 8680, "ad3228b676f7d3cd"},
        {"v3.2:none", "pre.ecpairing", 0, 47662, "b10e2d527612073b"},
        {"v3.2:none", "pre.blake2f", 0, 2716, "516f9e1d688a5036"},
        {"v3.2:none", "pre.fiscoKeccak", 0, 2692, "b8e12eedbb60e532"},
        {"v3.2:none", "nested.store", 0, 7647, "b10e2d527612073b"},
        {"v3.2:none", "nested.revert", 0, 2656, "290decd9548b62a8"},
        {"v3.2:none", "nested.invalid", 0, 2638, "290decd9548b62a8"},
        {"v3.2:none", "nested.noCode", 0, 2638, "b10e2d527612073b"},
        {"v3.2:none", "nested.create", 0, 34057, "7c72c92334f6b275"},
        {"v3.2:none", "fisco.keccak", 0, 9, "b8e12eedbb60e532"},
        {"v3.2:none", "fisco.createKVTable", 15, 0, "0110a620bf3f5175"},
};
// clang-format on
}  // namespace

BOOST_FIXTURE_TEST_SUITE(GasCharacterization_V0Test, GasCharacterizationV0Fixture)

BOOST_AUTO_TEST_CASE(serialScriptUnderEachConfiguration)
{
    Recorder recorder;
    runAll(Mode::serial, 12'002'000, recorder);
    recorder.check(c_expectedSerial);
}

BOOST_AUTO_TEST_CASE(dmcScriptUnderEachConfiguration)
{
    Recorder recorder;
    runAll(Mode::dmc, 12'003'000, recorder);
    recorder.check(c_expectedDmc);
}

BOOST_AUTO_TEST_CASE(valueTransferBalancesAndContractRevert)
{
    using protocol::ExecutionMessage;
    using protocol::TransactionStatus;
    constexpr auto recipient = "2222222222222222222222222222222222222222";
    constexpr uint64_t recipientInitialBalance = 40;
    constexpr uint64_t transferValue = 7;
    constexpr uint64_t revertValue = 11;
    constexpr int64_t baseGas = 21'000;
    constexpr int64_t revertExecutionGas = 20;
    constexpr int64_t nonzeroCalldataGas = 16;
    // SELFBALANCE, MSTORE at 0, and REVERT with the 32-byte word.
    const Step deploy("deploy.balanceRevert", "", constant(initCodeFor("4760005260206000fd")));
    const Step transfer("transfer.existingAccount", recipient, constant({}), Step::Lane::v0, "0x7");

    protocol::BlockNumber number = 12'005'000;
    for (auto mode : {Mode::serial, Mode::dmc})
    {
        for (bool intrinsic : {false, true})
        {
            BOOST_TEST_INFO_SCOPE("mode=" << static_cast<int>(mode) << " intrinsic=" << intrinsic);
            Config config{.name = "valueTransfer", .features = {}};
            config.features.set(Flag::feature_balance);
            // The balance writes run in child account frames, including in DMC.
            config.features.set(Flag::bugfix_revert);
            config.features.set(Flag::bugfix_dmc_revert);
            if (intrinsic)
            {
                config.features.set(Flag::bugfix_tx_intrinsic_gas);
            }
            auto env = chain(config, number);
            seedBalance(env, recipient, recipientInitialBalance);
            const auto execute = [&](Step const& step, int64_t contextID) {
                auto params = message(step, {}, contextID, number);
                return mode == Mode::serial ? serial(env, std::move(params)) :
                                              dmc(env, std::move(params), number,
                                                  config.features.get(Flag::bugfix_dmc_revert));
            };

            auto deployment = execute(deploy, 0);
            BOOST_REQUIRE_EQUAL(
                deployment->status(), static_cast<int32_t>(TransactionStatus::None));
            const auto contract = std::string(deployment->newEVMContractAddress());
            BOOST_REQUIRE(!contract.empty());

            auto transferred = execute(transfer, 1);
            BOOST_REQUIRE_EQUAL(transferred->type(), ExecutionMessage::FINISHED);
            BOOST_REQUIRE_EQUAL(
                transferred->status(), static_cast<int32_t>(TransactionStatus::None));
            BOOST_CHECK_EQUAL(c_chainGasLimit - transferred->gasAvailable(), baseGas);
            commitBlock(env, number++);
            BOOST_CHECK_EQUAL(
                committedBalance(env, c_sender), c_senderInitialBalance - transferValue);
            BOOST_CHECK_EQUAL(
                committedBalance(env, recipient), recipientInitialBalance + transferValue);
            BOOST_CHECK_EQUAL(committedBalance(env, contract), 0);

            openBlock(env, config, number);
            // Nonempty calldata takes the contract execution path after the transfer.
            const Step revert(
                "call.balanceRevert", contract, constant({0x01}), Step::Lane::v0, "0xb");
            auto reverted = execute(revert, 0);
            BOOST_REQUIRE_EQUAL(reverted->type(), ExecutionMessage::REVERT);
            BOOST_REQUIRE_EQUAL(
                reverted->status(), static_cast<int32_t>(TransactionStatus::RevertInstruction));
            BOOST_CHECK(reverted->data().toBytes() == uintWord(revertValue));
            BOOST_CHECK_EQUAL(c_chainGasLimit - reverted->gasAvailable(),
                baseGas + revertExecutionGas + (intrinsic ? nonzeroCalldataGas : 0));
            commitBlock(env, number++);
            BOOST_CHECK_EQUAL(
                committedBalance(env, c_sender), c_senderInitialBalance - transferValue);
            BOOST_CHECK_EQUAL(committedBalance(env, contract), 0);
        }
    }
}

BOOST_AUTO_TEST_CASE(successfulSystemConfigAndTables)
{
    Recorder recorder;
    for (auto mode : {Mode::serial, Mode::dmc})
    {
        const auto firstBlock = mode == Mode::serial ? 12'005'000 : 12'005'100;
        for (auto const& config : successfulPrecompileConfigs())
        {
            const auto number = blockNumberFor(config.name, c_configBlockIDs, firstBlock);
            const auto name = (mode == Mode::serial ? "serial:" : "dmc:") + config.name;
            BOOST_TEST_INFO_SCOPE(name);
            auto env = chain(config, number);
            createSystemConfigTable(*env.storage);
            int64_t contextID = 0;
            runSuccessfulPrecompiles(
                [&](Step const& step) {
                    BOOST_TEST_INFO_SCOPE(step.name);
                    auto params = message(step, {}, contextID++, number);
                    auto result = mode == Mode::serial ? serial(env, std::move(params)) :
                                                         dmc(env, std::move(params), number, false);
                    BOOST_REQUIRE_EQUAL(result->type(), protocol::ExecutionMessage::FINISHED);
                    BOOST_REQUIRE_EQUAL(
                        result->status(), static_cast<int32_t>(protocol::TransactionStatus::None));
                    recorder.add(name, step.name,
                        {.status = result->status(),
                            .gasUsed = c_chainGasLimit - result->gasAvailable(),
                            .digest = digest(result->data(), result->newEVMContractAddress())});
                    return result->takeData();
                },
                number);

            const protocol::TwoPCParams params{.number = number, .primaryKey = {}};
            std::promise<Error::Ptr> prepared;
            env.executor->prepare(
                params, [&prepared](Error::Ptr error) { prepared.set_value(std::move(error)); });
            BOOST_REQUIRE(!prepared.get_future().get());
            ledger->setBlockNumber(number);
            std::promise<Error::Ptr> committed;
            env.executor->commit(
                params, [&committed](Error::Ptr error) { committed.set_value(std::move(error)); });
            BOOST_REQUIRE(!committed.get_future().get());
            checkSuccessfulPrecompileState(*env.storage, number);
        }
    }
    recorder.check({
        {"serial:none", "bfs.init", 0, 0, ""},
        {"serial:none", "sysConfig.set", 0, 0, "290decd9548b62a8"},
        {"serial:none", "sysConfig.get", 0, 0, "1032af14b766accc"},
        {"serial:none", "table.create", 0, 16039, "290decd9548b62a8"},
        {"serial:none", "table.open", 0, 212, "6a8bf99887977ce1"},
        {"serial:none", "table.insert", 0, 10030, "b10e2d527612073b"},
        {"serial:none", "table.select", 0, 227, "654707a28691d031"},
        {"serial:none", "kvTable.create", 0, 16030, "290decd9548b62a8"},
        {"serial:none", "kvTable.open", 0, 212, "d1427b3789937dcf"},
        {"serial:none", "kvTable.set", 0, 10003, "b10e2d527612073b"},
        {"serial:none", "kvTable.get", 0, 233, "f03b21979d990578"},
        {"serial:none+intrinsic", "bfs.init", 0, 21064, ""},
        {"serial:none+intrinsic", "sysConfig.set", 0, 22096, "290decd9548b62a8"},
        {"serial:none+intrinsic", "sysConfig.get", 0, 21640, "5817c0974566e78d"},
        {"serial:none+intrinsic", "table.create", 0, 38927, "290decd9548b62a8"},
        {"serial:none+intrinsic", "table.open", 0, 21792, "6870537d832989e3"},
        {"serial:none+intrinsic", "table.insert", 0, 32438, "b10e2d527612073b"},
        {"serial:none+intrinsic", "table.select", 0, 21747, "654707a28691d031"},
        {"serial:none+intrinsic", "kvTable.create", 0, 38462, "290decd9548b62a8"},
        {"serial:none+intrinsic", "kvTable.open", 0, 21756, "799381c597da9794"},
        {"serial:none+intrinsic", "kvTable.set", 0, 31991, "b10e2d527612073b"},
        {"serial:none+intrinsic", "kvTable.get", 0, 21753, "f03b21979d990578"},
        {"dmc:none", "bfs.init", 0, 0, ""},
        {"dmc:none", "sysConfig.set", 0, 0, "290decd9548b62a8"},
        {"dmc:none", "sysConfig.get", 0, 0, "cfaf00c3e1e5911f"},
        {"dmc:none", "table.create", 0, 16039, "290decd9548b62a8"},
        {"dmc:none", "table.open", 0, 212, "5e92742764d9c22c"},
        {"dmc:none", "table.insert", 0, 10030, "b10e2d527612073b"},
        {"dmc:none", "table.select", 0, 227, "654707a28691d031"},
        {"dmc:none", "kvTable.create", 0, 16030, "290decd9548b62a8"},
        {"dmc:none", "kvTable.open", 0, 212, "c3ac90f404910162"},
        {"dmc:none", "kvTable.set", 0, 10003, "b10e2d527612073b"},
        {"dmc:none", "kvTable.get", 0, 233, "f03b21979d990578"},
        {"dmc:none+intrinsic", "bfs.init", 0, 21064, ""},
        {"dmc:none+intrinsic", "sysConfig.set", 0, 22096, "290decd9548b62a8"},
        {"dmc:none+intrinsic", "sysConfig.get", 0, 21640, "aef7e13da216be4f"},
        {"dmc:none+intrinsic", "table.create", 0, 38927, "290decd9548b62a8"},
        {"dmc:none+intrinsic", "table.open", 0, 21792, "3e0e7e3df244dba7"},
        {"dmc:none+intrinsic", "table.insert", 0, 32438, "b10e2d527612073b"},
        {"dmc:none+intrinsic", "table.select", 0, 21747, "654707a28691d031"},
        {"dmc:none+intrinsic", "kvTable.create", 0, 38462, "290decd9548b62a8"},
        {"dmc:none+intrinsic", "kvTable.open", 0, 21756, "7a0eb02030b7dc3a"},
        {"dmc:none+intrinsic", "kvTable.set", 0, 31991, "b10e2d527612073b"},
        {"dmc:none+intrinsic", "kvTable.get", 0, 21753, "f03b21979d990578"},
    });
}

BOOST_AUTO_TEST_CASE(codeSizeLimitAcrossBlockVersions)
{
    constexpr int64_t budget = 8'000'000;
    constexpr size_t runtimeSize = 0x50000;
    struct Expected
    {
        protocol::BlockVersion version;
        int32_t status;
        int64_t gasUsed;
    };
    // Intrinsic gas stays off: 20 gas/byte makes this deployment affordable after 3.2.
    constexpr std::array<Expected, 3> expected = {{
        {protocol::BlockVersion::V3_0_VERSION,
            static_cast<int32_t>(protocol::TransactionStatus::OutOfGas), 235'526},
        {protocol::BlockVersion::V3_1_VERSION,
            static_cast<int32_t>(protocol::TransactionStatus::OutOfGas), 235'526},
        {protocol::BlockVersion::V3_2_VERSION,
            static_cast<int32_t>(protocol::TransactionStatus::None), 6'789'126},
    }};
    const Step deploy("deploy.betweenCodeSizeLimits", "", constant(fromHex("620500006000f3")));
    protocol::BlockNumber number = 12'004'000;
    for (auto mode : {Mode::serial, Mode::dmc})
    {
        for (auto const& row : expected)
        {
            BOOST_TEST_INFO_SCOPE("mode=" << static_cast<int>(mode)
                                          << " version=" << static_cast<uint32_t>(row.version));
            Config config{.name = "codeSizeBoundary", .features = {}, .version = row.version};
            auto env = chain(config, number);
            auto params = message(deploy, {}, 0, number);
            auto const address = std::string(params->to());
            params->setGasAvailable(budget);
            auto result = mode == Mode::serial ? serial(env, std::move(params)) :
                                                 dmc(env, std::move(params), number, false);
            BOOST_CHECK_EQUAL(result->status(), row.status);
            BOOST_CHECK_EQUAL(budget - result->gasAvailable(), row.gasUsed);
            auto runtime = code(env, address);
            if (row.status == static_cast<int32_t>(protocol::TransactionStatus::None))
            {
                BOOST_CHECK_EQUAL(result->newEVMContractAddress(), address);
                BOOST_REQUIRE_EQUAL(runtime.size(), runtimeSize);
                BOOST_CHECK(std::all_of(
                    runtime.begin(), runtime.end(), [](byte value) { return value == 0; }));
            }
            else
            {
                BOOST_CHECK(result->newEVMContractAddress().empty());
                BOOST_CHECK(runtime.empty());
            }
            ++number;
        }
    }
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
