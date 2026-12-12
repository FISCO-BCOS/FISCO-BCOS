/*
 *  Copyright (C) 2021 FISCO BCOS.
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
 * @brief host context
 * @file HostContext.h
 * @author: ancelmo
 * @date: 2022-12-24
 */

#pragma once

#include "../precompiled/AuthCheck.h"
#include "../precompiled/PrecompiledImpl.h"
#include "../precompiled/PrecompiledManager.h"
#include "EVMHostInterface.h"
#include "VMInstance.h"
#include "bcos-codec/abi/ContractABICodec.h"
#include "bcos-crypto/interfaces/crypto/Hash.h"
#include "bcos-executor/src/Common.h"
#include "bcos-executor/src/precompiled/common/Utilities.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/protocol/BlockHeader.h"
#include "bcos-framework/protocol/Exceptions.h"
#include "bcos-framework/protocol/LogEntry.h"
#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-framework/protocol/TxGasModel.h"
#include "bcos-framework/storage/Entry.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-protocol/TransactionStatus.h"
#include "bcos-transaction-executor/EVMCResult.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/DataConvertUtility.h"
#include "bcos-utilities/FixedBytes.h"
#include <bcos-task/Wait.h>
#include <evmc/evmc.h>
#include <evmc/helpers.h>
#include <evmc/instructions.h>
#include <evmone/evmone.h>
#include <boost/algorithm/hex.hpp>
#include <boost/concept_archetype.hpp>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/functional/hash.hpp>
#include <boost/multiprecision/cpp_int/import_export.hpp>
#include <boost/throw_exception.hpp>
#include <functional>
#include <intx/intx.hpp>
#include <iterator>
#include <memory>
#include <range/v3/algorithm/equal.hpp>
#include <range/v3/algorithm/fill.hpp>
#include <range/v3/algorithm/move.hpp>
#include <string_view>

namespace bcos::executor_v1::hostcontext
{

#define HOST_CONTEXT_LOG(LEVEL) BCOS_LOG(LEVEL) << LOG_BADGE("HOST_CONTEXT")

// clang-format off
struct NotFoundCodeError : public bcos::Error {};
// clang-format on

evmc_bytes32 evm_hash_fn(const uint8_t* data, size_t size);

evmc_message getMessage(bool web3Tx, const evmc_message& inputMessage,
    protocol::BlockNumber blockNumber, int64_t contextID, int64_t seq, const u256& nonce,
    crypto::Hash const& hashImpl);

struct Executable
{
    Executable(storage::Entry code, evmc_revision revision);
    Executable(bytesConstRef code, evmc_revision revision);

    std::optional<storage::Entry> m_code;
    VMInstance m_vmInstance;
};

template <class Storage>
using Account = ledger::account::EVMAccount<Storage>;

// Key of the analyzed-code cache. It must name everything the cached
// Executable depends on, and nothing that depends on the storage view:
//   - codeHash identifies the bytecode itself. Code is content-addressed in
//     storage (the account table holds a code hash, s_code_binary holds the
//     bytes keyed by that hash), so the same hash always means the same bytes.
//   - revision selects the analysis, because evmone::baseline::analyze() builds
//     a revision-specific CodeAnalysis (see VMFactory::create).
// The account address is deliberately NOT part of the key: "which code does
// this address hold" is view-dependent state and must be read from the storage
// view on every call.
struct ExecutableKey
{
    h256 codeHash;
    evmc_revision revision{};

    friend bool operator==(const ExecutableKey& lhs, const ExecutableKey& rhs) noexcept = default;
};

struct ExecutableKeyHash
{
    size_t operator()(const ExecutableKey& key) const noexcept
    {
        size_t seed = std::hash<h256>{}(key.codeHash);
        boost::hash_combine(seed, static_cast<int>(key.revision));
        return seed;
    }
};

using CacheExecutables =
    storage2::memory_storage::MemoryStorage<ExecutableKey, std::shared_ptr<Executable>,
        storage2::memory_storage::Attribute(
            storage2::memory_storage::LRU | storage2::memory_storage::CONCURRENT),
        ExecutableKeyHash>;
CacheExecutables& getCacheExecutables();

// Turn the bytecode named by `codeHashEntry` into an analyzed Executable,
// reusing the process-wide analysis cache.
//
// getCacheExecutables() is a process-wide singleton shared by every execution,
// including speculative ones whose storage view is thrown away afterwards:
// eth_call / eth_estimateGas (BaselineScheduler::call forks a view and never
// pushes it), block execution that fails sync verification (returns before
// pushView), and abandoned consensus proposals. Keying that cache by address
// let such an execution publish "this address has code" to every later
// execution on the node, including consensus ones, which then executed bytecode
// absent from their own state view and diverged from the rest of the network.
//
// This is the only function that touches the cache. The key is built from
// `codeHashEntry` alone - the entry the caller already read from its storage
// view; `account` is passed only so a miss can fetch the bytes through
// EVMAccount::code(), and its address-derived table name must stay out of the
// key. The view-dependent step - which code hash does this address hold -
// belongs to resolveExecutable below.
task::Task<std::shared_ptr<Executable>> getExecutable(
    auto& account, const storage::Entry& codeHashEntry, evmc_revision revision)
{
    using AccountType = std::decay_t<decltype(account)>;
    ExecutableKey key{.codeHash = AccountType::toCodeHash(codeHashEntry), .revision = revision};
    if (auto executable = co_await storage2::readOne(getCacheExecutables(), key))
    {
        co_return std::move(*executable);
    }

    // On a miss the bytes come back through the account: EVMAccount::code()
    // reads s_code_binary by hash and falls back to the account table's own
    // code field when that misses.
    if (auto codeEntry = co_await account.code(&codeHashEntry))
    {
        auto executable = std::make_shared<Executable>(std::move(*codeEntry), revision);
        co_await storage2::writeOne(getCacheExecutables(), key, executable);
        co_return executable;
    }
    co_return {};
}

// Resolve an account's code and its analyzed form.
//
// This owns the view-dependent half of the lookup - which code does this
// address hold - and reads it from `storage` on every call, so nothing that
// depends on the view can reach the cache. It also owns the uncached branch for
// accounts that record no code hash.
//
// executeCall is the only production caller: it is about to run the bytecode,
// so the analysis it pays for is used. The EXTCODE* family reads the bytes
// straight off the account instead (see HostContext::code below) and analyzes
// nothing. prepareCreate also builds an Executable, but from the deploy init
// code it holds in hand, without going through the cache.
task::Task<std::shared_ptr<Executable>> resolveExecutable(
    auto& storage, const evmc_address& address, evmc_revision revision, bool binaryAddress)
{
    using AccountType = Account<std::decay_t<decltype(storage)>>;
    AccountType account(storage, address, binaryAddress);
    if (auto codeHashEntry = co_await account.codeHashEntry())
    {
        co_return co_await getExecutable(account, *codeHashEntry, revision);
    }

    // The account table holds no code hash. Most callers land here: an EOA or a
    // never-touched address has no code at all, account.code() comes back empty
    // and nothing is analyzed. It also covers the historical layout where code
    // sits in the account table's own code field with no hash beside it - every
    // writer in the tree records a code hash today, so that shape is not
    // produced any more, but EVMAccount::code() still falls back to it and this
    // branch keeps that reachable. Either way there is nothing content-addressed
    // to key the cache on, so no entry is published.
    if (auto codeEntry = co_await account.code(nullptr))
    {
        co_return std::make_shared<Executable>(std::move(*codeEntry), revision);
    }
    co_return {};
}

template <class Storage, class TransientStorage>
class HostContext : public evmc_host_context
{
private:
    std::reference_wrapper<Storage> m_rollbackableStorage;
    std::reference_wrapper<TransientStorage> m_rollbackableTransientStorage;
    std::reference_wrapper<const protocol::BlockHeader> m_blockHeader;
    std::reference_wrapper<const evmc_address> m_origin;
    std::string_view m_abi;
    int m_contextID;
    std::reference_wrapper<int64_t> m_seq;
    std::reference_wrapper<const PrecompiledManager> m_precompiledManager;
    std::reference_wrapper<const ledger::LedgerConfig> m_ledgerConfig;
    std::reference_wrapper<const crypto::Hash> m_hashImpl;
    evmc_message m_message;
    Account<Storage> m_recipientAccount;

    evmc_revision m_revision;
    std::vector<protocol::LogEntry> m_logs;
    std::shared_ptr<Executable> m_executable;
    const bcos::executor_v1::Precompiled* m_preparedPrecompiled{};
    bcos::bytes m_dynamicPrecompiledInput;
    bool m_enableTransfer = false;
    int64_t m_level;
    bool m_web3Tx;

    constexpr auto buildLegacyExternalCaller()
    {
        return
            [this](const evmc_message& message) { return task::syncWait(externalCall(message)); };
    }

    task::Task<void> transferBalance(const evmc_message& message)
    {
        if (message.code_address == message.sender || message.recipient == message.sender)
        {
            co_return;
        }

        auto value = fromEvmC(message.value);
        auto senderAccount = getAccount(*this, message.sender);
        auto fromBalance = co_await senderAccount.balance();

        if (fromBalance < value)
        {
            HOST_CONTEXT_LOG(DEBUG) << m_blockHeader.get().number() << " "
                                    << LOG_BADGE("AccountPrecompiled, subAccountBalance")
                                    << LOG_DESC("account balance not enough");
            BOOST_THROW_EXCEPTION(protocol::NotEnoughCashError{}
                                  << errinfo_comment("Account balance is not enough!"));
        }

        if (!co_await m_recipientAccount.exists())
        {
            co_await m_recipientAccount.create();
        }

        auto toBalance = co_await m_recipientAccount.balance();
        co_await senderAccount.setBalance(fromBalance - value);
        co_await m_recipientAccount.setBalance(toBalance + value);
    }

    constexpr static struct InnerConstructor
    {
    } innerConstructor{};

    HostContext(InnerConstructor /*unused*/, Storage& storage, TransientStorage& transientStorage,
        const protocol::BlockHeader& blockHeader, const evmc_message& message,
        const evmc_address& origin, std::string_view abi, int contextID, int64_t& seq,
        PrecompiledManager const& precompiledManager, ledger::LedgerConfig const& ledgerConfig,
        crypto::Hash const& hashImpl, bool web3Tx, const u256& nonce,
        const evmc_host_interface* hostInterface)
      : evmc_host_context{.interface = hostInterface,
            .wasm_interface = nullptr,
            .hash_fn = evm_hash_fn,
            .isSMCrypto = (hashImpl.getHashImplType() == crypto::HashImplType::Sm3Hash),
            .version = 0,
            .metrics = std::addressof(executor::ethMetrics)},
        m_rollbackableStorage(storage),
        m_rollbackableTransientStorage(transientStorage),
        m_blockHeader(blockHeader),
        m_origin(origin),
        m_abi(abi),
        m_contextID(contextID),
        m_seq(seq),
        m_precompiledManager(precompiledManager),
        m_ledgerConfig(ledgerConfig),
        m_hashImpl(hashImpl),
        m_message(getMessage(
            web3Tx, message, m_blockHeader.get().number(), m_contextID, m_seq, nonce, m_hashImpl)),
        m_recipientAccount(getAccount(*this, this->message().recipient)),
        m_revision(EVMC_CANCUN),
        m_level(seq),
        m_web3Tx(web3Tx)
    {}

public:
    HostContext(Storage& storage, TransientStorage& transientStorage,
        protocol::BlockHeader const& blockHeader, const evmc_message& message,
        const evmc_address& origin, std::string_view abi, int contextID, int64_t& seq,
        PrecompiledManager const& precompiledManager, ledger::LedgerConfig const& ledgerConfig,
        crypto::Hash const& hashImpl, bool web3Tx, const u256& nonce, auto&& waitOperator)
      : HostContext(innerConstructor, storage, transientStorage, blockHeader, message, origin, abi,
            contextID, seq, precompiledManager, ledgerConfig, hashImpl, web3Tx, nonce,
            getHostInterface<HostContext>(std::forward<decltype(waitOperator)>(waitOperator)))
    {}

    ~HostContext() noexcept = default;
    HostContext(HostContext const&) = default;
    HostContext& operator=(HostContext const&) = default;
    HostContext(HostContext&&) noexcept = default;
    HostContext& operator=(HostContext&&) noexcept = default;

    constexpr evmc_message const& message() const& { return m_message; }
    constexpr evmc_message& mutableMessage() & { return m_message; }
    constexpr evmc_revision revision() const noexcept { return m_revision; }
    bool intrinsicGasEnabled() const
    {
        return m_ledgerConfig.get().features().get(ledger::Features::Flag::bugfix_tx_intrinsic_gas);
    }
    constexpr ledger::LedgerConfig const& ledgerConfig() const& { return m_ledgerConfig.get(); }

    friend auto getAccount(HostContext& hostContext, const evmc_address& address)
    {
        return Account<std::decay_t<Storage>>(hostContext.m_rollbackableStorage.get(), address,
            hostContext.m_ledgerConfig.get().features().get(
                ledger::Features::Flag::feature_raw_address));
    }

    task::Task<evmc_bytes32> get(const evmc_bytes32* key, auto&&... /*unused*/)
    {
        co_return co_await m_recipientAccount.storage(*key);
    }

    // DIRECT-tagged variant: reads the underlying slot without populating the
    // ReadWriteSetStorage read set. Use only for internal metadata reads (e.g.
    // SSTORE status determination) that must not influence DAG conflict edges.
    task::Task<evmc_bytes32> get(const evmc_bytes32* key, storage2::DIRECT_TYPE direct)
    {
        co_return co_await m_recipientAccount.storage(*key, direct);
    }

    task::Task<void> set(const evmc_bytes32* key, const evmc_bytes32* value, auto&&... /*unused*/)
    {
        co_await m_recipientAccount.setStorage(*key, *value);
    }

    task::Task<u256> balance(evmc_address addr, auto&&... /*unused*/)
    {
        auto account = getAccount(*this, addr);
        co_return co_await account.balance();
    }

    task::Task<evmc_bytes32> getTransientStorage(const evmc_bytes32* key, auto&&... /*unused*/)
    {
        evmc_bytes32 value;
        if (auto valueEntry = co_await storage2::readOne(m_rollbackableTransientStorage.get(),
                executor_v1::StateKeyView{
                    concepts::bytebuffer::toView(co_await m_recipientAccount.path()),
                    concepts::bytebuffer::toView(key->bytes)}))
        {
            auto field = valueEntry->get();
            std::uninitialized_copy_n(field.data(), sizeof(value), value.bytes);
        }
        else
        {
            ::ranges::fill(value.bytes, 0);
        }
        HOST_CONTEXT_LOG(TRACE) << "getTransientStorage:"
                                << LOG_KV("key", concepts::bytebuffer::toView(key->bytes))
                                << LOG_KV("value", concepts::bytebuffer::toView(value.bytes));
        co_return value;
    }

    task::Task<void> setTransientStorage(
        const evmc_bytes32* key, const evmc_bytes32* value, auto&&... /*unused*/)
    {
        storage::Entry valueEntry(concepts::bytebuffer::toView(value->bytes));
        StateKey stateKey{concepts::bytebuffer::toView(co_await m_recipientAccount.path()),
            concepts::bytebuffer::toView(key->bytes)};
        HOST_CONTEXT_LOG(TRACE) << "setTransientStorage:"
                                << LOG_KV("key", concepts::bytebuffer::toView(key->bytes));
        co_await storage2::writeOne(
            m_rollbackableTransientStorage.get(), std::move(stateKey), std::move(valueEntry));
    }

    // EXTCODECOPY and EXTCODESIZE want the bytes, not an analysis, so this reads
    // them off the account and stops there. Going through resolveExecutable
    // would run evmone::baseline::analyze() over bytecode nobody is about to
    // execute and take an LRU slot for it - once per balance-only account,
    // whose marker string embeds its own table name and so never shares a slot
    // with anything.
    //
    // EVMAccount::code() keeps the two-step read this used to inherit: the
    // s_code_binary lookup by hash, falling back to the account table's own
    // code field.
    task::Task<std::optional<storage::Entry>> code(
        const evmc_address& address, auto&&... /*unused*/)
    {
        auto account = getAccount(*this, address);
        auto codeHashEntry = co_await account.codeHashEntry();
        if (auto codeEntry = co_await account.code(codeHashEntry ? &*codeHashEntry : nullptr);
            codeEntry &&
            !precompiled::hideDynamicAccountCode(m_ledgerConfig.get().features(), codeEntry->get()))
        {
            co_return codeEntry;
        }
        co_return {};
    }

    task::Task<size_t> codeSizeAt(const evmc_address& address, auto&&... /*unused*/)
    {
        if (auto const* precompiled =
                m_precompiledManager.get().getPrecompiled(address, m_ledgerConfig.get().features()))
        {
            co_return executor_v1::size(*precompiled);
        }

        if (auto codeEntry = co_await code(address))
        {
            co_return codeEntry->get().size();
        }
        co_return 0;
    }

    task::Task<h256> codeHashAt(const evmc_address& address, auto&&... /*unused*/)
    {
        auto account = getAccount(*this, address);
        auto codeHashEntry = co_await account.codeHashEntry();
        if (!codeHashEntry)
        {
            co_return {};
        }

        // Apply the same filter code() applies, so EXTCODESIZE and EXTCODEHASH
        // cannot disagree within one execution: an account whose code is hidden
        // reads as codeless and must hash as zero too, and so must one that
        // records a code hash whose bytes are missing. Deciding that needs the
        // bytes and nothing more, so this reads them without analyzing them.
        // With the feature off the hash entry alone answers the opcode and the
        // bytes are never read.
        if (m_ledgerConfig.get().features().get(ledger::Features::Flag::bugfix_v1_eoa_as_contract))
        {
            auto codeEntry = co_await account.code(codeHashEntry ? &*codeHashEntry : nullptr);
            if (!codeEntry || precompiled::hideDynamicAccountCode(
                                  m_ledgerConfig.get().features(), codeEntry->get()))
            {
                co_return {};
            }
        }
        co_return decltype(account)::toCodeHash(*codeHashEntry);
    }

    task::Task<bool> exists([[maybe_unused]] const evmc_address& address, auto&&... /*unused*/)
    {
        // TODO: impl the full support for solidity
        co_return true;
    }

    /// Hash of a block if within the last 256 blocks, or h256() otherwise.
    task::Task<h256> blockHash(int64_t number, auto&&... /*unused*/) const
    {
        if (number < blockNumber() && number >= 0)
        {
            if (auto blockHash = co_await ledger::getBlockHash(
                    m_rollbackableStorage.get(), number, ledger::fromStorage))
            {
                co_return *blockHash;
            }
        }
        co_return {};
    }
    int64_t blockNumber() const { return m_blockHeader.get().number(); }
    uint32_t blockVersion() const { return m_blockHeader.get().version(); }
    int64_t timestamp() const
    {
        if (m_ledgerConfig.get().features().get(ledger::Features::Flag::bugfix_v1_timestamp) &&
            m_ledgerConfig.get().features().get(ledger::Features::Flag::feature_evm_timestamp))
        {
            return std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::milliseconds(m_blockHeader.get().timestamp()))
                .count();
        }
        return m_blockHeader.get().timestamp();
    }
    evmc_address const& origin() const { return m_origin; }
    int64_t blockGasLimit() const { return std::get<0>(m_ledgerConfig.get().gasLimit()); }
    u256 gasPrice() const { return u256(std::get<0>(m_ledgerConfig.get().gasPrice())); }
    evmc_uint256be chainId() const
    {
        return m_ledgerConfig.get().chainId().value_or(evmc_uint256be{});
    }

    /// Revert any changes made (by any of the other calls).
    void log(const evmc_address& address, h256s topics, bytesConstRef data)
    {
        std::span view(address.bytes);
        m_logs.emplace_back(
            toHex<decltype(view), bcos::bytes>(view), std::move(topics), data.toBytes());
    }

    void suicide()
    {
        // suicide(m_myContractTable); // TODO: add suicide
    }

    task::Task<void> prepare()
    {
        auto const& ref = message();
        if (ref.kind == EVMC_CREATE || ref.kind == EVMC_CREATE2)
        {
            prepareCreate();
        }
        else
        {
            co_await prepareCall();
        }
    }

    task::Task<EVMCResult> execute()
    {
        const auto* ref = std::addressof(message());
        HOST_CONTEXT_LOG(TRACE) << "HostContext execute level: " << m_level << " " << *ref;

        auto savepoint = m_rollbackableStorage.get().current();
        auto transientSavepoint = m_rollbackableTransientStorage.get().current();

        std::optional<EVMCResult> evmResult;
        // FIB-76~92 (bugfix_v1_error_handling): read once, gates all receipt-affecting
        // error paths below for hard-fork compat
        const bool fixErrorHandling =
            m_ledgerConfig.get().features().get(ledger::Features::Flag::bugfix_v1_error_handling);
        try
        {
            // FIB-91: checkAuth() moved inside try block so exceptions
            // trigger rollback/cleanup instead of bypassing it
            if (m_ledgerConfig.get().authCheckStatus() != 0U)
            {
                HOST_CONTEXT_LOG(DEBUG)
                    << "Checking auth..." << m_ledgerConfig.get().authCheckStatus()
                    << " gas: " << ref->gas;

                if (auto result = checkAuth(m_rollbackableStorage.get(), m_blockHeader, *ref,
                        m_origin, buildLegacyExternalCaller(), m_precompiledManager.get(),
                        m_contextID, m_seq, m_hashImpl, m_ledgerConfig.get().features()))
                {
                    HOST_CONTEXT_LOG(DEBUG) << "Auth check failed";
                    evmResult = std::move(result);
                };
            }

            if (!evmResult)
            {
                // Transfer first, then proceed execute
                if (m_ledgerConfig.get().features().get(
                        ledger::Features::Flag::bugfix_delegatecall_transfer))
                {
                    if (((ref->kind == EVMC_CALL && (ref->flags & EVMC_STATIC) == 0) ||
                            (ref->kind == EVMC_CREATE) || ref->kind == EVMC_CREATE2) &&
                        !::ranges::equal(ref->value.bytes, executor::EMPTY_EVM_BYTES32.bytes) &&
                        m_ledgerConfig.get().balanceTransfer())
                    {
                        co_await transferBalance(*ref);
                    }
                }
                else
                {
                    if (!::ranges::equal(ref->value.bytes, executor::EMPTY_EVM_BYTES32.bytes) &&
                        m_ledgerConfig.get().balanceTransfer())
                    {
                        co_await transferBalance(*ref);
                    }
                }

                if (ref->kind == EVMC_CREATE || ref->kind == EVMC_CREATE2)
                {
                    evmResult.emplace(co_await executeCreate());
                }
                else
                {
                    evmResult.emplace(co_await executeCall());
                }
            }
        }
        catch (protocol::OutOfGas& e)
        {
            HOST_CONTEXT_LOG(DEBUG) << "OutOfGas exception: " << boost::diagnostic_information(e);
            // FIB-89: use 0 instead of potentially uninitialized evmResult->gas_left
            evmResult.emplace(makeErrorEVMCResult(m_hashImpl, protocol::TransactionStatus::OutOfGas,
                EVMC_OUT_OF_GAS, 0, e.what(), fixErrorHandling));
        }
        catch (protocol::NotEnoughCashError& e)
        {
            HOST_CONTEXT_LOG(DEBUG)
                << "NotEnoughCash exception: " << boost::diagnostic_information(e);
            // FIB-88: fatal error consumes all gas when bugfix flag enabled
            evmResult.emplace(
                makeErrorEVMCResult(m_hashImpl, protocol::TransactionStatus::NotEnoughCash,
                    EVMC_INSUFFICIENT_BALANCE, fixErrorHandling ? 0 : ref->gas, e.what()));
        }
        catch (NotFoundCodeError& e)
        {
            HOST_CONTEXT_LOG(DEBUG)
                << "Not found code exception: " << boost::diagnostic_information(e);
            // STATIC_CALL or DELEGATE_CALL, the EVMC_SUCCESS is returned when the contract does
            // not exist
            using namespace std::string_literals;
            if (ref->flags == EVMC_STATIC || ref->kind == EVMC_DELEGATECALL)
            {
                evmResult.emplace(makeErrorEVMCResult(
                    m_hashImpl, protocol::TransactionStatus::None, EVMC_SUCCESS, ref->gas, {}));
            }
            else
            {
                // FIB-88: EVMC_REVERT preserves ref->gas per EVM spec
                evmResult.emplace(
                    makeErrorEVMCResult(m_hashImpl, protocol::TransactionStatus::RevertInstruction,
                        EVMC_REVERT, ref->gas, "Call address error."s, fixErrorHandling));
            }
        }
        catch (std::exception& e)
        {
            HOST_CONTEXT_LOG(DEBUG) << "Execute exception: " << boost::diagnostic_information(e);
            // FIB-88: fatal error consumes all gas
            // FIB-92: use Unknown instead of OutOfGas for EVMC_INTERNAL_ERROR
            evmResult.emplace(makeErrorEVMCResult(m_hashImpl,
                fixErrorHandling ? protocol::TransactionStatus::Unknown :
                                   protocol::TransactionStatus::OutOfGas,
                EVMC_INTERNAL_ERROR, fixErrorHandling ? 0 : ref->gas, "", fixErrorHandling));
        }

        if (evmResult->gas_left < 0)
        {
            HOST_CONTEXT_LOG(DEBUG) << "Execute gas < 0: " << evmResult->gas_left;
            const bool consumeAllGas = fixErrorHandling || intrinsicGasEnabled();
            evmResult.emplace(makeErrorEVMCResult(m_hashImpl, protocol::TransactionStatus::OutOfGas,
                EVMC_OUT_OF_GAS, consumeAllGas ? 0 : ref->gas, "", consumeAllGas));
        }

        if (evmResult->status_code != EVMC_SUCCESS)
        {
            co_await m_rollbackableStorage.get().rollback(savepoint);
            co_await m_rollbackableTransientStorage.get().rollback(transientSavepoint);
            m_logs.clear();
        }

        HOST_CONTEXT_LOG(TRACE) << "HostContext execute finished, kind: " << ref->kind
                                << " level: " << m_level << " seq: " << m_seq << " " << *evmResult;
        co_return std::move(*evmResult);
    }

    task::Task<EVMCResult> externalCall(const evmc_message& message, auto&&... /*unused*/)
    {
        ++m_seq;
        HOST_CONTEXT_LOG(TRACE) << "External call, seq: " << m_seq;
        auto senderAccount = getAccount(*this, message.sender);

        auto nonceStr = co_await senderAccount.nonce();
        auto nonce = u256(nonceStr.value_or(std::string("0")));
        HostContext hostcontext(innerConstructor, m_rollbackableStorage.get(),
            m_rollbackableTransientStorage.get(), m_blockHeader, message, m_origin, {}, m_contextID,
            m_seq, m_precompiledManager.get(), m_ledgerConfig, m_hashImpl, m_web3Tx, nonce,
            interface);

        co_await hostcontext.prepare();
        auto result = co_await hostcontext.execute();
        auto& logs = hostcontext.logs();
        if (result.status_code == EVMC_SUCCESS && !logs.empty())
        {
            m_logs.reserve(m_logs.size() + ::ranges::size(logs));
            ::ranges::move(logs, std::back_inserter(m_logs));
        }
        co_return result;
    }

    std::vector<protocol::LogEntry>& logs() & { return m_logs; }

private:
    void prepareCreate()
    {
        auto& ref = message();
        bytesConstRef createCode(ref.input_data, ref.input_size);
        m_executable = std::make_shared<Executable>(createCode, m_revision);
    }

    task::Task<EVMCResult> executeCreate()
    {
        auto& ref = message();
        if (m_blockHeader.get().number() != 0)
        {
            std::string authTablePath;
            // FIB-82: when feature_raw_address is on, m_recipientAccount.path() returns a binary
            // path, but ContractAuthMgrPrecompiled always looks up auth tables using hex paths.
            // Force hex to match the lookup path.
            if (m_ledgerConfig.get().features().get(ledger::Features::Flag::bugfix_auth_check) &&
                m_ledgerConfig.get().features().get(ledger::Features::Flag::feature_raw_address))
            {
                authTablePath =
                    std::string(executor::USER_APPS_PREFIX) + address2HexString(ref.code_address);
            }
            else
            {
                authTablePath = std::string(co_await m_recipientAccount.path());
            }
            co_await createAuthTable(m_rollbackableStorage.get(), m_blockHeader, ref, m_origin,
                authTablePath, buildLegacyExternalCaller(), m_precompiledManager.get(), m_contextID,
                m_seq, m_ledgerConfig);
        }

        if (m_web3Tx && m_level != 0)
        {
            auto senderAccount = getAccount(*this, ref.sender);
            co_await senderAccount.increaseNonce();
        }

        co_await m_recipientAccount.create();
        auto bugfixNest =
            m_ledgerConfig.get().features().get(ledger::Features::Flag::bugfix_nonce_initialize);
        if (bugfixNest)
        {
            co_await m_recipientAccount.setNonce("1");
        }
        auto result = m_executable->m_vmInstance.execute(
            interface, this, m_revision, std::addressof(ref), ref.input_data, ref.input_size);
        if (result.status_code == 0)
        {
            auto code = bytesConstRef(result.output_data, result.output_size);
            auto codeHash = m_hashImpl.get().hash(code);
            co_await m_recipientAccount.setCode(code.toBytes(), std::string(m_abi), codeHash);
            if (!bugfixNest)
            {
                co_await m_recipientAccount.setNonce("1");
            }
            if (intrinsicGasEnabled())
            {
                result.gas_left -=
                    static_cast<int64_t>(result.output_size) * protocol::gas::CODE_DEPOSIT_GAS;
            }
            else
            {
                result.gas_left -= result.output_size * bcos::executor::VMSchedule().createDataGas;
            }
            result.create_address = ref.code_address;

            // Clear the output
            if (result.release)
            {
                result.release(std::addressof(result));
                result.release = nullptr;
            }
            result.output_data = nullptr;
            result.output_size = 0;
        }

        co_return result;
    }

    void consumeTransferGas(evmc_message& ref)
    {
        if (m_level == 0 && !intrinsicGasEnabled())
        {
            if (ref.gas < executor::BALANCE_TRANSFER_GAS)
            {
                BOOST_THROW_EXCEPTION(protocol::OutOfGas{});
            }
            ref.gas -= executor::BALANCE_TRANSFER_GAS;
        }
    }

    void processDynamicPrecompiled()
    {
        if (hasPrecompiledPrefix(m_executable->m_code->get()))
        {
            auto& message = mutableMessage();
            auto code = m_executable->m_code->get();

            std::vector<std::string> codeParameters{};
            boost::split(codeParameters, code, boost::is_any_of(","));
            if (codeParameters.size() < 3)
            {
                BOOST_THROW_EXCEPTION(BCOS_ERROR(-1, "CallDynamicPrecompiled error code field."));
            }
            message.code_address = message.recipient;
            // precompiled的地址，是不是写到code_address里更合理？考虑delegate call
            // Is it more reasonable to write the address of precompiled in the code_address?
            // Consider Delegate Call
            message.recipient = unhexAddress(codeParameters[1]);
            codeParameters.erase(codeParameters.begin(), codeParameters.begin() + 2);

            codec::abi::ContractABICodec codec(m_hashImpl);
            m_dynamicPrecompiledInput = codec.abiIn(
                "", codeParameters, bcos::bytesConstRef(message.input_data, message.input_size));

            message.input_data = m_dynamicPrecompiledInput.data();
            message.input_size = m_dynamicPrecompiledInput.size();

            HOST_CONTEXT_LOG(TRACE)
                << LOG_DESC("callDynamicPrecompiled") << LOG_KV("codeAddr", message.code_address)
                << LOG_KV("recvAddr", message.recipient) << LOG_KV("code", code);

            if (m_preparedPrecompiled = m_precompiledManager.get().getPrecompiled(
                    message.recipient, m_ledgerConfig.get().features());
                m_preparedPrecompiled == nullptr)
            {
                BOOST_THROW_EXCEPTION(NotFoundCodeError());
            }
        }
    }

    task::Task<void> prepareCall()
    {
        auto& ref = message();
        // delegatecall static precompiled is not allowed
        if (ref.kind != EVMC_DELEGATECALL)
        {
            auto const& features = m_ledgerConfig.get().features();
            if (auto const* precompiled =
                    m_precompiledManager.get().getPrecompiled(ref.code_address, features))
            {
                // FIB-84: preserve pre-fix manual feature check when bugfix flag is off,
                // since getPrecompiled(...) in that mode skips enforcement.
                if (features.get(ledger::Features::Flag::bugfix_precompiled_feature_gate))
                {
                    m_preparedPrecompiled = precompiled;
                    co_return;
                }
                if (auto flag = executor_v1::featureFlag(*precompiled);
                    !flag || features.get(*flag))
                {
                    m_preparedPrecompiled = precompiled;
                    co_return;
                }
            }
        }
    }

    task::Task<EVMCResult> executeCall()
    {
        auto& ref = mutableMessage();
        // 先扣除BALANCE_TRANSFER_GAS
        // First deduct the BALANCE_TRANSFER_GAS.
        consumeTransferGas(ref);

        if (m_preparedPrecompiled != nullptr)
        {
            co_return executor_v1::callPrecompiled(*m_preparedPrecompiled,
                m_rollbackableStorage.get(), m_blockHeader, ref, m_origin,
                buildLegacyExternalCaller(), m_precompiledManager.get(), m_contextID, m_seq,
                m_ledgerConfig.get().authCheckStatus(), m_ledgerConfig.get().features());
        }

        if (m_executable = co_await resolveExecutable(m_rollbackableStorage.get(), ref.code_address,
                m_revision,
                m_ledgerConfig.get().features().get(ledger::Features::Flag::feature_raw_address));
            !m_executable)
        {
            if (ref.input_size > 0)
            {
                BOOST_THROW_EXCEPTION(NotFoundCodeError());
            }

            co_return EVMCResult{evmc_result{.status_code = EVMC_SUCCESS,
                                     .gas_left = ref.gas,
                                     .gas_refund = 0,
                                     .output_data = nullptr,
                                     .output_size = 0,
                                     .release = nullptr,
                                     .create_address = {},
                                     .padding = {}},
                protocol::TransactionStatus::None};
        }
        processDynamicPrecompiled();

        if (m_preparedPrecompiled != nullptr)
        {
            co_return executor_v1::callPrecompiled(*m_preparedPrecompiled,
                m_rollbackableStorage.get(), m_blockHeader, ref, m_origin,
                buildLegacyExternalCaller(), m_precompiledManager.get(), m_contextID, m_seq,
                m_ledgerConfig.get().authCheckStatus(), m_ledgerConfig.get().features());
        }

        co_return m_executable->m_vmInstance.execute(interface, this, m_revision,
            std::addressof(ref), (const uint8_t*)m_executable->m_code->data(),
            m_executable->m_code->size());
    }
};

}  // namespace bcos::executor_v1::hostcontext
