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
 * @file TestBaselineWeb3ReplayAndOverflowGate.cpp
 * @brief End-to-end BaselineScheduler + TransactionExecutorImpl (v1) tests verifying:
 *        1. Full-block replay with inline Web3 transactions (including tampered Tars mirrors)
 *           produces identical receipts, account state, storage, and block roots as the
 *           metadata/txpool path for the exact same signed transactions.
 *        2. Chain-controlled activation of bugfix_v1_gas_balance_overflow via Features.cpp
 *           preserves legacy v1 settlement before activation and activates u512 overflow checks
 *           + refundGas rollback together at the defined activation block height.
 */

#include "TrivialCheckpointStorage.h"
#include "bcos-codec/rlp/Common.h"
#include "bcos-codec/rlp/RLPEncode.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-crypto/merkle/Merkle.h"
#include "bcos-crypto/signature/key/KeyImpl.h"
#include "bcos-crypto/signature/secp256k1/Secp256k1Crypto.h"
#include "bcos-crypto/signature/secp256k1/Secp256k1KeyPair.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/ledger/LedgerInterface.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/protocol/Protocol.h"
#include "bcos-framework/protocol/Transaction.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/testutils/GasCharacterization.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-framework/txpool/TxPoolInterface.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-protocol/TransactionSubmitResultFactoryImpl.h"
#include "bcos-rlp-protocol/Web3Transaction.h"
#include "bcos-tars-protocol/protocol/BlockFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockHeaderFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockHeaderImpl.h"
#include "bcos-tars-protocol/protocol/BlockImpl.h"
#include "bcos-tars-protocol/protocol/TransactionFactoryImpl.h"
#include "bcos-tars-protocol/protocol/TransactionImpl.h"
#include "bcos-tars-protocol/protocol/TransactionMetaDataImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptFactoryImpl.h"
#include "bcos-tars-protocol/protocol/Web3RawTransaction.h"
#include "bcos-task/Immediate.h"
#include "bcos-task/Wait.h"
#include "bcos-transaction-executor/TransactionExecutorImpl.h"
#include "bcos-transaction-executor/precompiled/PrecompiledManager.h"
#include "bcos-transaction-scheduler/BaselineScheduler-tpp.h"
#include "bcos-transaction-scheduler/SchedulerSerialImpl.h"
#include "bcos-tx-validator/Normalize.h"
#include "bcos-utilities/DataConvertUtility.h"
#include "bcos-utilities/IOServicePool.h"
#include <boost/algorithm/hex.hpp>
#include <boost/test/unit_test.hpp>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace bcos::test::web3_replay_gate
{
using BWRMutableStorage =
    storage2::memory_storage::MemoryStorage<executor_v1::StateKey, executor_v1::StateValue,
        storage2::memory_storage::Attribute(
            storage2::memory_storage::ORDERED | storage2::memory_storage::LOGICAL_DELETION)>;

struct BWRBackendStorage
  : storage2::memory_storage::MemoryStorage<executor_v1::StateKey, executor_v1::StateValue,
        storage2::memory_storage::Attribute(
            storage2::memory_storage::ORDERED | storage2::memory_storage::CONCURRENT),
        std::hash<executor_v1::StateKey>>
{
    std::function<void(ledger::LedgerConfig&, protocol::BlockNumber)> m_configureLedger;
};

using BWRCheckpointBackend = storage2::TrivialCheckpointStorage<executor_v1::StateKey,
    executor_v1::StateValue, BWRBackendStorage>;
using BWRMultiLayerStorage =
    storage2::MultiLayerStorage<BWRMutableStorage, void, BWRCheckpointBackend>;
using BWRBaselineScheduler =
    scheduler_v1::BaselineScheduler<BWRMultiLayerStorage, executor_v1::TransactionExecutorImpl,
        scheduler_v1::SchedulerSerialImpl, ledger::LedgerInterface>;

inline task::Immediate<void> tag_invoke(ledger::tag_t<ledger::getLedgerConfig> /*unused*/,
    BWRMultiLayerStorage::ViewType& view, ledger::LedgerConfig& ledgerConfig,
    protocol::BlockNumber blockNumber, protocol::BlockFactory& /*blockFactory*/)
{
    auto& backend = view.backendStorageRef();
    if (backend.m_configureLedger)
    {
        backend.m_configureLedger(ledgerConfig, blockNumber);
    }
    return {};
}

namespace
{
evmc_address makeAddress(uint8_t seed)
{
    evmc_address addr{};
    addr.bytes[18] = 0x58;
    addr.bytes[19] = seed;
    return addr;
}

crypto::KeyPairInterface::UniquePtr makeFixedKeyPair(uint8_t seed)
{
    bcos::bytes secret(crypto::SECP256K1_PRIVATE_LEN, 0);
    secret[30] = 0x58;
    secret[31] = seed;
    return std::make_unique<crypto::Secp256k1KeyPair>(
        std::make_shared<crypto::KeyImpl>(std::move(secret)));
}

protocol::BlockHeader::Ptr buildHistoricalHeader(protocol::BlockNumber number,
    protocol::BlockVersion version, int64_t timestamp, u256 const& gasUsed,
    std::string_view txsRootHex, std::string_view stateRootHex, std::string_view receiptsRootHex,
    std::string_view expectedBlockHashHex, crypto::Hash const& hashImpl)
{
    auto header = std::make_shared<bcostars::protocol::BlockHeaderImpl>();
    header->setNumber(number);
    header->setVersion(static_cast<uint32_t>(version));
    header->setTimestamp(timestamp);
    header->setParentInfo(protocol::ParentInfo{0, h256{}});
    header->setGasUsed(gasUsed);
    header->setTxsRoot(h256(std::string(txsRootHex)));
    header->setStateRoot(h256(std::string(stateRootHex)));
    header->setReceiptsRoot(h256(std::string(receiptsRootHex)));
    header->calculateHash(hashImpl);
    BOOST_REQUIRE_EQUAL(header->hash().hex(), expectedBlockHashHex);
    return header;
}

std::string addrHexPrefixed(evmc_address const& addr)
{
    return toHexStringWithPrefix(bytes(std::begin(addr.bytes), std::end(addr.bytes)));
}

bcos::bytes addressBytesFromKeyPair(
    crypto::KeyPairInterface const& keyPair, crypto::Hash const& hashImpl)
{
    auto pub = keyPair.publicKey();
    auto pubHash =
        hashImpl.hash(bytesConstRef(reinterpret_cast<const byte*>(pub->constData()), pub->size()));
    return bcos::bytes(pubHash.begin() + 12, pubHash.end());
}

evmc_address evmcAddressFromBytes(bcos::bytes const& raw)
{
    evmc_address addr{};
    BOOST_REQUIRE_EQUAL(raw.size(), sizeof(addr.bytes));
    std::copy(raw.begin(), raw.end(), addr.bytes);
    return addr;
}

std::shared_ptr<bcostars::protocol::TransactionImpl> buildSignedEip1559Tx(
    crypto::KeyPairInterface const& keyPair, crypto::Hash const& hashImpl, uint64_t chainId,
    uint64_t nonce, u256 const& maxPriorityFeePerGas, u256 const& maxFeePerGas, uint64_t gasLimit,
    evmc_address const& recipient, u256 const& value, bcos::bytes const& inputData)
{
    bcos::bytes body;
    codec::rlp::encode(body, chainId);
    codec::rlp::encode(body, nonce);
    codec::rlp::encode(body, maxPriorityFeePerGas);
    codec::rlp::encode(body, maxFeePerGas);
    codec::rlp::encode(body, gasLimit);
    codec::rlp::encode(body, Address(bytesConstRef(recipient.bytes, sizeof(recipient.bytes))));
    codec::rlp::encode(body, value);
    codec::rlp::encode(body, inputData);
    body.push_back(codec::rlp::LIST_HEAD_BASE);  // empty accessList

    bcos::bytes payloadBytes;
    payloadBytes.push_back(0x02);
    codec::rlp::encodeHeader(
        payloadBytes, codec::rlp::Header{.isList = true, .payloadLength = body.size()});
    payloadBytes.insert(payloadBytes.end(), body.begin(), body.end());

    auto signingHash =
        crypto::keccak256Hash(bytesConstRef(payloadBytes.data(), payloadBytes.size()));
    auto signature = crypto::secp256k1Sign(keyPair, signingHash);
    BOOST_REQUIRE_EQUAL(signature.size(), static_cast<size_t>(crypto::SECP256K1_SIGNATURE_LEN));

    auto fullRaw = bcostars::protocol::reassembleWeb3RawTransaction(
        bytesConstRef(payloadBytes.data(), payloadBytes.size()),
        bytesConstRef(signature.data(), signature.size()));
    auto tx =
        rpc::decodeWeb3RawTransaction(bytesConstRef(fullRaw.data(), fullRaw.size()), hashImpl);
    BOOST_REQUIRE(tx);
    return tx;
}

std::shared_ptr<bcostars::protocol::TransactionImpl> cloneTx(
    bcostars::protocol::TransactionImpl const& src)
{
    return std::make_shared<bcostars::protocol::TransactionImpl>(
        [inner = src.inner()]() mutable { return &inner; });
}

void tamperTarsMirrors(bcostars::protocol::TransactionImpl& tx, evmc_address const& attacker)
{
    auto& inner = tx.mutableInner();
    inner.data.to = addrHexPrefixed(attacker);
    inner.data.value = "0xffffffffffffffff";
    inner.data.input = {'\xde', '\xad', '\xbe', '\xef'};
    inner.data.gasLimit = 1;
    inner.data.maxFeePerGas = "0x1";
    inner.data.maxPriorityFeePerGas = "0x1";
    inner.data.gasPrice = "0xdeadbeef";
    inner.data.nonce = "0x7fffffff";
    inner.data.groupID = "forged-group";
    inner.data.blockLimit = 9999;
    inner.web3TypedTxKind = 0;
    inner.attribute = static_cast<int32_t>(protocol::Transaction::Attribute::LIQUID_SCALE_CODEC) |
                      static_cast<int32_t>(protocol::Transaction::Attribute::DAG);
    inner.extraData = "forged-extra";
    inner.dataHash.assign(32, static_cast<tars::Char>(0x11));
}

h256 expectedReceiptsMerkle(protocol::Block const& block, crypto::Hash const& hashImpl)
{
    crypto::merkle::Merkle merkle(hashImpl.hasher());
    std::vector<h256> hashes;
    for (auto receipt : block.receipts())
    {
        hashes.push_back(receipt->hash());
    }
    if (hashes.empty())
    {
        return {};
    }
    std::vector<h256> trie;
    merkle.generateMerkle(hashes, trie);
    return trie.back();
}

struct BWRMockTxPool : public txpool::TxPoolInterface
{
    std::map<h256, protocol::Transaction::ConstPtr> txPoolByHash;

    void start() override {}
    void stop() override {}
    task::Task<std::vector<protocol::Transaction::ConstPtr>> getTransactions(
        ::ranges::any_view<h256, ::ranges::category::mask | ::ranges::category::sized> hashes)
        override
    {
        std::vector<protocol::Transaction::ConstPtr> out;
        for (auto const& h : hashes)
        {
            auto it = txPoolByHash.find(h);
            out.push_back(it != txPoolByHash.end() ? it->second : nullptr);
        }
        co_return out;
    }
    std::tuple<std::vector<protocol::TransactionMetaData::Ptr>,
        std::vector<protocol::TransactionMetaData::Ptr>>
    sealTxs(uint64_t) override
    {
        return {};
    }
    void asyncMarkTxs(const crypto::HashList&, bool, protocol::BlockNumber, crypto::HashType const&,
        std::function<void(Error::Ptr)> cb) override
    {
        if (cb)
        {
            cb(nullptr);
        }
    }
    void asyncVerifyBlock(crypto::PublicPtr, protocol::Block::ConstPtr,
        std::function<void(Error::Ptr, bool)> cb) override
    {
        if (cb)
        {
            cb(nullptr, true);
        }
    }
    void asyncFillBlock(crypto::HashListPtr,
        std::function<void(Error::Ptr, protocol::ConstTransactionsPtr)> cb) override
    {
        if (cb)
        {
            cb(nullptr, nullptr);
        }
    }
    void asyncNotifyBlockResult(protocol::BlockNumber, protocol::TransactionSubmitResultsPtr,
        std::function<void(Error::Ptr)> cb) override
    {
        if (cb)
        {
            cb(nullptr);
        }
    }
    void asyncNotifyTxsSyncMessage(Error::Ptr, std::string const&, crypto::NodeIDPtr, bytesConstRef,
        std::function<void(Error::Ptr)> cb) override
    {
        if (cb)
        {
            cb(nullptr);
        }
    }
    void notifyConsensusNodeList(
        consensus::ConsensusNodeList const&, std::function<void(Error::Ptr)> cb) override
    {
        if (cb)
        {
            cb(nullptr);
        }
    }
    void notifyObserverNodeList(
        consensus::ConsensusNodeList const&, std::function<void(Error::Ptr)> cb) override
    {
        if (cb)
        {
            cb(nullptr);
        }
    }
    void asyncGetPendingTransactionSize(std::function<void(Error::Ptr, uint64_t)> cb) override
    {
        if (cb)
        {
            cb(nullptr, 0);
        }
    }
    void asyncResetTxPool(std::function<void(Error::Ptr)> cb) override
    {
        if (cb)
        {
            cb(nullptr);
        }
    }
    void notifyConnectedNodes(crypto::NodeIDSet const&, std::function<void(Error::Ptr)> cb) override
    {
        if (cb)
        {
            cb(nullptr);
        }
    }
};

struct BWRMockLedger : public ledger::LedgerInterface
{
    task::Task<void> preStoreBlockTxs(
        protocol::ConstTransactionsPtr, protocol::Block::ConstPtr) override
    {
        co_return;
    }
    task::Task<std::string> prewriteBlock(storage::StorageInterface::Ptr,
        protocol::ConstTransactionsPtr, protocol::Block::ConstPtr, bool,
        std::optional<crypto::HashType>, bool) override
    {
        co_return std::string{};
    }
    Error::Ptr storeTransactionsAndReceipts(
        protocol::ConstTransactionsPtr, protocol::Block::ConstPtr) override
    {
        return nullptr;
    }
    task::Task<protocol::Block::Ptr> getBlockDataByNumber(protocol::BlockNumber, int32_t) override
    {
        co_return nullptr;
    }
    task::Task<protocol::BlockNumber> getBlockNumber() override { co_return -1; }
    task::Task<crypto::HashType> getBlockHashByNumber(protocol::BlockNumber) override
    {
        co_return crypto::HashType{};
    }
    task::Task<protocol::BlockNumber> getBlockNumberByHash(crypto::HashType) override
    {
        co_return -1;
    }
    task::Task<ledger::BatchTransactionsResult> getBatchTxsByHashList(
        crypto::HashListPtr, bool) override
    {
        co_return {};
    }
    task::Task<ledger::TransactionReceiptResult> getTransactionReceiptByHash(
        crypto::HashType, bool) override
    {
        co_return {};
    }
    task::Task<ledger::TransactionCountResult> getTotalTransactionCount() override
    {
        co_return {0, 0, -1};
    }
    task::Task<std::optional<storage::Entry>> getCurrentStateByKey(std::string_view) override
    {
        co_return std::nullopt;
    }
    task::Task<ledger::SystemConfigEntry> getSystemConfigByKey(std::string_view) override
    {
        co_return {};
    }
    task::Task<consensus::ConsensusNodeList> getNodeListByType(std::string_view) override
    {
        co_return {};
    }
    task::Task<ledger::NonceListResult> getNonceList(protocol::BlockNumber, int64_t) override
    {
        co_return nullptr;
    }
    void removeExpiredNonce(protocol::BlockNumber, bool) override {}
};

struct BWRNode
{
    crypto::Hash::Ptr hashImpl = std::make_shared<crypto::Keccak256>();
    crypto::CryptoSuite::Ptr cryptoSuite =
        std::make_shared<crypto::CryptoSuite>(hashImpl, nullptr, nullptr);
    std::shared_ptr<bcostars::protocol::BlockHeaderFactoryImpl> blockHeaderFactory =
        std::make_shared<bcostars::protocol::BlockHeaderFactoryImpl>(cryptoSuite);
    std::shared_ptr<bcostars::protocol::TransactionFactoryImpl> transactionFactory =
        std::make_shared<bcostars::protocol::TransactionFactoryImpl>(cryptoSuite);
    std::shared_ptr<bcostars::protocol::TransactionReceiptFactoryImpl> receiptFactory =
        std::make_shared<bcostars::protocol::TransactionReceiptFactoryImpl>(cryptoSuite);
    std::shared_ptr<bcostars::protocol::BlockFactoryImpl> blockFactory =
        std::make_shared<bcostars::protocol::BlockFactoryImpl>(
            cryptoSuite, blockHeaderFactory, transactionFactory, receiptFactory);
    std::shared_ptr<protocol::TransactionSubmitResultFactoryImpl> submitResultFactory =
        std::make_shared<protocol::TransactionSubmitResultFactoryImpl>();

    BWRBackendStorage backendStorage;
    BWRCheckpointBackend checkpointBackend{backendStorage};
    BWRMultiLayerStorage multiLayerStorage{checkpointBackend};
    executor_v1::PrecompiledManager precompiledManager{hashImpl};
    executor_v1::TransactionExecutorImpl executor{*receiptFactory, hashImpl, precompiledManager};
    std::shared_ptr<IOServicePool> ioServicePool = std::make_shared<IOServicePool>(1, "testBWR");
    scheduler_v1::SchedulerSerialImpl serialScheduler{ioServicePool};

    BWRMockLedger mockLedger;
    BWRMockTxPool mockTxPool;
    BWRBaselineScheduler baselineScheduler{multiLayerStorage, serialScheduler, executor,
        *blockFactory, mockLedger, mockTxPool, *submitResultFactory, *hashImpl};

    explicit BWRNode(std::function<void(ledger::LedgerConfig&, protocol::BlockNumber)> configure)
    {
        backendStorage.m_configureLedger = std::move(configure);
        baselineScheduler.registerBlockNumberNotifier([](protocol::BlockNumber) {});
        baselineScheduler.registerTransactionNotifier(
            [](protocol::BlockNumber, protocol::TransactionSubmitResultsPtr,
                std::function<void(Error::Ptr)> callback) { callback(nullptr); });
    }

    void fundAccount(evmc_address const& addr, u256 const& balance, std::string const& nonce = "0")
    {
        task::syncWait([&]() -> task::Task<void> {
            ledger::account::EVMAccount<BWRBackendStorage> acc(
                backendStorage, addr, ledger::account::AddressTableMode::Hex);
            if (!co_await acc.exists())
            {
                co_await acc.create();
            }
            co_await acc.setBalance(balance);
            co_await acc.setNonce(nonce);
        }());
    }

    void deployCode(evmc_address const& addr, std::string_view codeHex, u256 const& balance)
    {
        task::syncWait([&]() -> task::Task<void> {
            bcos::bytes code;
            boost::algorithm::unhex(codeHex, std::back_inserter(code));
            auto codeHash = hashImpl->hash(code);
            ledger::account::EVMAccount<BWRBackendStorage> acc(
                backendStorage, addr, ledger::account::AddressTableMode::Hex);
            if (!co_await acc.exists())
            {
                co_await acc.create();
            }
            co_await acc.setCode(code, "", codeHash);
            co_await acc.setBalance(balance);
        }());
    }

    u256 readBalance(evmc_address const& addr)
    {
        return task::syncWait([&]() -> task::Task<u256> {
            auto view = multiLayerStorage.fork();
            ledger::account::EVMAccount acc(view, addr, ledger::account::AddressTableMode::Hex);
            co_return co_await acc.balance();
        }());
    }

    std::string readNonce(evmc_address const& addr)
    {
        return task::syncWait([&]() -> task::Task<std::string> {
            auto view = multiLayerStorage.fork();
            ledger::account::EVMAccount acc(view, addr, ledger::account::AddressTableMode::Hex);
            auto n = co_await acc.nonce();
            co_return n.value_or("");
        }());
    }

    evmc_bytes32 readSlot(evmc_address const& addr, evmc_bytes32 const& slot)
    {
        return task::syncWait([&]() -> task::Task<evmc_bytes32> {
            auto view = multiLayerStorage.fork();
            ledger::account::EVMAccount acc(view, addr, ledger::account::AddressTableMode::Hex);
            co_return co_await acc.storage(slot);
        }());
    }

    std::pair<Error::Ptr, protocol::BlockHeader::Ptr> execute(
        protocol::Block::Ptr const& block, bool verify = false)
    {
        Error::Ptr execError;
        protocol::BlockHeader::Ptr executedHeader;
        baselineScheduler.executeBlock(
            block, verify, [&](Error::Ptr error, protocol::BlockHeader::Ptr header, bool) {
                execError = std::move(error);
                executedHeader = std::move(header);
            });
        return {std::move(execError), std::move(executedHeader)};
    }

    void commit(protocol::BlockHeader::Ptr const& header)
    {
        Error::Ptr commitError;
        baselineScheduler.commitBlock(header,
            [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { commitError = std::move(error); });
        BOOST_REQUIRE_MESSAGE(!commitError,
            "commitBlock failed: " + (commitError ? commitError->errorMessage() : ""));
    }
};

}  // namespace

BOOST_AUTO_TEST_SUITE(TestBaselineWeb3ReplayAndOverflowGate)

// Full-block replay through BaselineScheduler carrying inline Web3 transactions (with every
// unauthenticated Tars mirror field forged) must produce byte-identical receipts, logs,
// account balances/nonces/storage, and block roots compared to the metadata/txpool path for
// the exact same signed transactions.
BOOST_AUTO_TEST_CASE(fullBlockInlineWeb3ReplayMatchesMetadataTxPoolPath)
{
    auto const configure = [](ledger::LedgerConfig& cfg, protocol::BlockNumber) {
        ledger::Features features;
        features.setGenesisFeatures(protocol::BlockVersion::V3_18_0_VERSION);
        gas_characterization::enableWithDependencies(
            features, ledger::Features::Flag::feature_balance_policy1);
        BOOST_REQUIRE_NO_THROW(features.validate(ledger::Features::Flag::feature_balance_policy1));
        cfg.setFeatures(features);
        cfg.setBalanceTransfer(true);
        cfg.setGasLimit({30'000'000, 0});
        cfg.setGasPrice({"1", 0});
    };

    BWRNode poolNode(configure);
    BWRNode inlineNode(configure);

    auto aliceKey = crypto::secp256k1GenerateKeyPair();
    auto aliceRaw = addressBytesFromKeyPair(*aliceKey, *poolNode.hashImpl);
    auto alice = evmcAddressFromBytes(aliceRaw);
    auto bob = makeAddress(0xb0);
    auto attacker = makeAddress(0xde);
    auto contractAddr = makeAddress(0xa1);

    // Runtime bytecode:
    //   PUSH1 0x42 PUSH1 0x00 SSTORE (writes 0x42 to slot 0)
    //   PUSH1 0xab PUSH1 0x00 PUSH1 0x00 LOG1 (emits LOG1 with topic 0x00..ab)
    //   STOP
    constexpr std::string_view kStoreAndLogCode = "604260005560ab60006000a100";

    const u256 aliceInit = u256(10'000'000'000ULL);
    poolNode.fundAccount(alice, aliceInit, "0");
    inlineNode.fundAccount(alice, aliceInit, "0");
    poolNode.deployCode(contractAddr, kStoreAndLogCode, u256(0));
    inlineNode.deployCode(contractAddr, kStoreAndLogCode, u256(0));

    auto tx1 = buildSignedEip1559Tx(
        *aliceKey, *poolNode.hashImpl, 1, 0, u256(10), u256(1'000), 100'000, bob, u256(50'000), {});
    auto tx2 = buildSignedEip1559Tx(*aliceKey, *poolNode.hashImpl, 1, 1, u256(10), u256(1'000),
        100'000, contractAddr, u256(0), {});

    // Path A: metadata-only block + txpool serving transactions normalized by
    // txvalidator::normalize.
    auto poolTx1 = cloneTx(*tx1);
    auto poolTx2 = cloneTx(*tx2);
    tamperTarsMirrors(*poolTx1, attacker);
    tamperTarsMirrors(*poolTx2, attacker);
    BOOST_REQUIRE(txvalidator::normalize(*poolTx1) == protocol::TransactionStatus::None);
    BOOST_REQUIRE(txvalidator::normalize(*poolTx2) == protocol::TransactionStatus::None);
    poolNode.mockTxPool.txPoolByHash[poolTx1->hash()] = poolTx1;
    poolNode.mockTxPool.txPoolByHash[poolTx2->hash()] = poolTx2;

    auto poolBlock = std::make_shared<bcostars::protocol::BlockImpl>();
    poolBlock->blockHeader()->setNumber(1);
    poolBlock->blockHeader()->setVersion(
        static_cast<uint32_t>(protocol::BlockVersion::V3_18_0_VERSION));
    poolBlock->blockHeader()->setTimestamp(1700000001000LL);
    poolBlock->blockHeader()->calculateHash(*poolNode.hashImpl);
    poolBlock->appendTransactionMetaData(
        std::make_shared<bcostars::protocol::TransactionMetaDataImpl>(
            poolTx1->hash(), std::string(poolTx1->to())));
    poolBlock->appendTransactionMetaData(
        std::make_shared<bcostars::protocol::TransactionMetaDataImpl>(
            poolTx2->hash(), std::string(poolTx2->to())));

    // Path B: full block with inline transactions whose Tars mirrors are all tampered.
    auto inlineTx1 = cloneTx(*tx1);
    auto inlineTx2 = cloneTx(*tx2);
    tamperTarsMirrors(*inlineTx1, attacker);
    tamperTarsMirrors(*inlineTx2, attacker);

    auto inlineBlock = std::make_shared<bcostars::protocol::BlockImpl>();
    inlineBlock->blockHeader()->setNumber(1);
    inlineBlock->blockHeader()->setVersion(
        static_cast<uint32_t>(protocol::BlockVersion::V3_18_0_VERSION));
    inlineBlock->blockHeader()->setTimestamp(1700000001000LL);
    inlineBlock->blockHeader()->calculateHash(*inlineNode.hashImpl);
    inlineBlock->appendTransaction(inlineTx1);
    inlineBlock->appendTransaction(inlineTx2);

    auto [poolErr, poolHeader] = poolNode.execute(poolBlock);
    BOOST_REQUIRE_MESSAGE(
        !poolErr, "pool executeBlock failed: " + (poolErr ? poolErr->errorMessage() : ""));
    BOOST_REQUIRE(poolHeader);

    auto [inlineErr, inlineHeader] = inlineNode.execute(inlineBlock);
    BOOST_REQUIRE_MESSAGE(
        !inlineErr, "inline executeBlock failed: " + (inlineErr ? inlineErr->errorMessage() : ""));
    BOOST_REQUIRE(inlineHeader);

    // Block headers and roots must match byte-for-byte.
    BOOST_CHECK_NE(poolHeader->stateRoot(), h256{});
    BOOST_CHECK_NE(poolHeader->receiptsRoot(), h256{});
    BOOST_CHECK_NE(poolHeader->txsRoot(), h256{});
    BOOST_CHECK_GT(poolHeader->gasUsed(), u256(0));
    BOOST_CHECK_EQUAL(inlineHeader->stateRoot(), poolHeader->stateRoot());
    BOOST_CHECK_EQUAL(inlineHeader->receiptsRoot(), poolHeader->receiptsRoot());
    BOOST_CHECK_EQUAL(inlineHeader->txsRoot(), poolHeader->txsRoot());
    BOOST_CHECK_EQUAL(inlineHeader->gasUsed(), poolHeader->gasUsed());
    BOOST_CHECK_EQUAL(inlineHeader->hash(), poolHeader->hash());

    // Every receipt must match in status, gasUsed, logs, logsBloom, and hash.
    BOOST_REQUIRE_EQUAL(poolBlock->receiptsSize(), 2U);
    BOOST_REQUIRE_EQUAL(inlineBlock->receiptsSize(), 2U);
    for (size_t i = 0; i < 2; ++i)
    {
        auto rPool = poolBlock->receipts()[i];
        auto rInline = inlineBlock->receipts()[i];
        BOOST_CHECK_EQUAL(rPool->status(), 0);
        BOOST_CHECK_EQUAL(rInline->status(), rPool->status());
        BOOST_CHECK_EQUAL(rInline->gasUsed(), rPool->gasUsed());
        BOOST_CHECK_EQUAL(rInline->hash(), rPool->hash());
        auto poolLogs = rPool->logEntries();
        auto inlineLogs = rInline->logEntries();
        BOOST_REQUIRE_EQUAL(inlineLogs.size(), poolLogs.size());
        for (size_t j = 0; j < poolLogs.size(); ++j)
        {
            BOOST_CHECK_EQUAL(inlineLogs[j].address(), poolLogs[j].address());
            BOOST_CHECK(inlineLogs[j].topics() == poolLogs[j].topics());
            BOOST_CHECK(inlineLogs[j].data().toBytes() == poolLogs[j].data().toBytes());
        }
    }
    // Receipt 1 emitted our LOG1 event.
    BOOST_CHECK_EQUAL(inlineBlock->receipts()[1]->logEntries().size(), 1U);

    // Final account state (balances, nonces, contract storage) must match identically.
    BOOST_CHECK_EQUAL(inlineNode.readBalance(alice), poolNode.readBalance(alice));
    BOOST_CHECK_EQUAL(inlineNode.readNonce(alice), "2");
    BOOST_CHECK_EQUAL(inlineNode.readNonce(alice), poolNode.readNonce(alice));
    BOOST_CHECK_EQUAL(inlineNode.readBalance(bob), u256(50'000));
    BOOST_CHECK_EQUAL(inlineNode.readBalance(bob), poolNode.readBalance(bob));
    BOOST_CHECK_EQUAL(inlineNode.readBalance(attacker), u256(0));

    evmc_bytes32 slot0{};
    auto poolSlotVal = poolNode.readSlot(contractAddr, slot0);
    auto inlineSlotVal = inlineNode.readSlot(contractAddr, slot0);
    BOOST_CHECK_EQUAL(inlineSlotVal.bytes[31], 0x42);
    BOOST_CHECK(std::memcmp(inlineSlotVal.bytes, poolSlotVal.bytes, sizeof(slot0.bytes)) == 0);

    // Negative check: an inline full block with a tampered wire extraTransactionHash must fail.
    BWRNode badHashNode(configure);
    badHashNode.fundAccount(alice, aliceInit, "0");
    auto badTx = cloneTx(*tx1);
    badTx->mutableInner().extraTransactionHash.assign(32, static_cast<tars::Char>(0x99));
    auto badBlock = std::make_shared<bcostars::protocol::BlockImpl>();
    badBlock->blockHeader()->setNumber(1);
    badBlock->blockHeader()->setVersion(
        static_cast<uint32_t>(protocol::BlockVersion::V3_18_0_VERSION));
    badBlock->blockHeader()->calculateHash(*badHashNode.hashImpl);
    badBlock->appendTransaction(badTx);
    auto [badErr, badHeader] = badHashNode.execute(badBlock);
    BOOST_CHECK(badErr != nullptr);
    BOOST_CHECK(badHeader == nullptr);
}

// Replay across a defined feature activation boundary (height 1 pre-activation V3_17_0 ->
// height 2 post-activation V3_18_0 via Features::setUpgradeFeatures) checking:
//   1. Independent historical replay of pre-activation block 1 with fixed signed transactions
//      against the header (stateRoot, receiptsRoot, txsRoot, gasUsed, hash) recorded from the
//      unmodified release-3.18.0 base revision (cf044b2f2).
//   2. Post-activation enforcement at height 2 and verify=true replay across the upgrade boundary.
//   3. Isolated single-flag control on the same block 2 using the full V3_18_0 feature set with
//      only bugfix_v1_gas_balance_overflow cleared via gas_characterization::withoutFlag().
BOOST_AUTO_TEST_CASE(v1SettlementOverflowFeatureActivationReplay)
{
    constexpr protocol::BlockNumber kActivationHeight = 2;
    auto const makeConfigFn = [](protocol::BlockNumber activationHeight,
                                  bool stripOverflowFixAtActivation = false) {
        return [activationHeight, stripOverflowFixAtActivation](
                   ledger::LedgerConfig& cfg, protocol::BlockNumber blockNumber) {
            ledger::Features features;
            features.setGenesisFeatures(protocol::BlockVersion::V3_17_0_VERSION);
            if (blockNumber >= activationHeight)
            {
                features.setUpgradeFeatures(protocol::BlockVersion::V3_17_0_VERSION,
                    protocol::BlockVersion::V3_18_0_VERSION);
            }
            gas_characterization::enableWithDependencies(
                features, ledger::Features::Flag::feature_balance_policy1);
            BOOST_REQUIRE_NO_THROW(
                features.validate(ledger::Features::Flag::feature_balance_policy1));
            if (stripOverflowFixAtActivation && blockNumber >= activationHeight)
            {
                features = gas_characterization::withoutFlag(
                    features, ledger::Features::Flag::bugfix_v1_gas_balance_overflow);
                BOOST_REQUIRE(features.get(ledger::Features::Flag::bugfix_tx_intrinsic_gas));
                BOOST_REQUIRE(
                    features.get(ledger::Features::Flag::bugfix_eip161_1052_account_semantics));
                BOOST_REQUIRE(
                    !features.get(ledger::Features::Flag::bugfix_v1_gas_balance_overflow));
            }
            cfg.setFeatures(features);
            cfg.setBalanceTransfer(true);
            cfg.setGasLimit({30'000'000, 0});
            cfg.setGasPrice({"1", 0});
        };
    };

    // Runtime bytecode: transfers contract's full balance to msg.sender.
    constexpr std::string_view kSendAllCode = "60006000600060003031335af100";
    const u256 maxU256 = std::numeric_limits<u256>::max();
    const u256 buyGasOverflowPrice = u256(1) << 239;
    constexpr int64_t buyGasOverflowLimit = 1LL << 17;  // 131072 * 2^239 == 2^256
    constexpr int64_t refundGasLimit = 100'000;
    const u256 refundGasPrice = 1'000;
    const u256 refundSenderInit = maxU256 - u256(50'000'000);
    const u256 refundContractInit = u256(140'000'000);
    const u256 transferRecipientInit = maxU256 - u256(10);

    // Independent historical header & transaction hashes recorded from unmodified
    // upstream/release-3.18.0 (cf044b2f2) for height 1 (V3_17_0 + feature_balance_policy1
    // with dependencies) executing the fixed signed transactions below.
    constexpr std::string_view kBaseTx0Hash =
        "3f1f100bbd5051661ed327c7b4504150720c4cca4ad35cb9d8a3ae048560e951";
    constexpr std::string_view kBaseTx1Hash =
        "724d52a79edb7361120fc1f92efd66efaeb84b0ade3bd5e4ebb2d94472cb5941";
    constexpr std::string_view kBaseTx2Hash =
        "cd4c1b99410a7e4974bd10a632f95466c1df5c584f0c0666b058e7d3d8f30a69";
    constexpr std::string_view kBaseStateRoot =
        "4c42b517361f76d88302a59241a462a6a688e235e7e7014d5aca54e4452883a6";
    constexpr std::string_view kBaseReceiptsRoot =
        "484783df0ba09e0774472ed1b105466a96fe85f156e2079e7480e8b20f2a98f1";
    constexpr std::string_view kBaseTxsRoot =
        "a5923fa72bf6fe32b2661cf7b1806ea67bd4595cdff9b69edf09e3ccfc73f19e";
    constexpr std::string_view kBaseBlockHash =
        "21b3c35750fc435a309993bd3d3f1648e768ddb271a3c92c04fe02cca6e75b75";
    constexpr uint64_t kBaseBuyGasUsed = 21'000;
    constexpr uint64_t kBaseRefundGasUsed = 32'918;
    constexpr uint64_t kBaseTransferGasUsed = 21'000;
    constexpr uint64_t kBaseBlockGasUsed = 74'918;

    // Fixed deterministic keys per height so every signed transaction is reproducible across runs.
    auto keyBuyPre = makeFixedKeyPair(0x11);
    auto keyBuyPost = makeFixedKeyPair(0x12);
    auto keyRefundPre = makeFixedKeyPair(0x13);
    auto keyRefundPost = makeFixedKeyPair(0x14);
    auto keyTransferPre = makeFixedKeyPair(0x15);
    auto keyTransferPost = makeFixedKeyPair(0x16);

    auto const initState = [&](BWRNode& node) {
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyBuyPre, *node.hashImpl)), u256(1));
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyBuyPost, *node.hashImpl)), u256(1));
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyRefundPre, *node.hashImpl)),
            refundSenderInit);
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyRefundPost, *node.hashImpl)),
            refundSenderInit);
        node.deployCode(makeAddress(0xc1), kSendAllCode, refundContractInit);
        node.deployCode(makeAddress(0xc2), kSendAllCode, refundContractInit);
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyTransferPre, *node.hashImpl)),
            u256(100));
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyTransferPost, *node.hashImpl)),
            u256(100));
        node.fundAccount(makeAddress(0xe1), transferRecipientInit);
        node.fundAccount(makeAddress(0xe2), transferRecipientInit);
    };

    BWRNode node(makeConfigFn(kActivationHeight));
    initState(node);

    auto const buildHeightBlock =
        [&](protocol::BlockNumber number, protocol::BlockVersion version,
            crypto::KeyPairInterface const& kBuy, crypto::KeyPairInterface const& kRefund,
            evmc_address const& contractAddr, crypto::KeyPairInterface const& kTransfer,
            evmc_address const& recipientAddr) {
            auto block = std::make_shared<bcostars::protocol::BlockImpl>();
            block->blockHeader()->setNumber(number);
            block->blockHeader()->setVersion(static_cast<uint32_t>(version));
            block->blockHeader()->setTimestamp(1700000000000LL + number * 1000);
            block->blockHeader()->calculateHash(*node.hashImpl);
            block->appendTransaction(
                buildSignedEip1559Tx(kBuy, *node.hashImpl, 1, 0, buyGasOverflowPrice,
                    buyGasOverflowPrice, buyGasOverflowLimit, makeAddress(0xee), u256(0), {}));
            block->appendTransaction(buildSignedEip1559Tx(kRefund, *node.hashImpl, 1, 0,
                refundGasPrice, refundGasPrice, refundGasLimit, contractAddr, u256(0), {}));
            block->appendTransaction(buildSignedEip1559Tx(kTransfer, *node.hashImpl, 1, 0, u256(0),
                u256(0), 100'000, recipientAddr, u256(20), {}));
            return block;
        };

    auto const buyPreAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyBuyPre, *node.hashImpl));
    auto const refundPreAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyRefundPre, *node.hashImpl));
    auto const transferPreAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyTransferPre, *node.hashImpl));
    const u256 expectedPreBuyBalance =
        u256(1) + u256(buyGasOverflowLimit - kBaseBuyGasUsed) * buyGasOverflowPrice;
    const u256 expectedPreRefundBalance =
        (refundSenderInit - u256(refundGasLimit) * refundGasPrice + refundContractInit) +
        u256(refundGasLimit - kBaseRefundGasUsed) * refundGasPrice;
    const u256 expectedPreTransferRecipientBalance = u256(transferRecipientInit + u256(20));

    auto const historicalHeader1 = buildHistoricalHeader(1, protocol::BlockVersion::V3_17_0_VERSION,
        1700000001000LL, u256(kBaseBlockGasUsed), kBaseTxsRoot, kBaseStateRoot, kBaseReceiptsRoot,
        kBaseBlockHash, *node.hashImpl);

    // Height 1: pre-activation (V3_17_0, bugfix_v1_gas_balance_overflow OFF).
    auto block1 = buildHeightBlock(1, protocol::BlockVersion::V3_17_0_VERSION, *keyBuyPre,
        *keyRefundPre, makeAddress(0xc1), *keyTransferPre, makeAddress(0xe1));
    BOOST_REQUIRE_EQUAL(block1->transactions()[0]->hash().hex(), kBaseTx0Hash);
    BOOST_REQUIRE_EQUAL(block1->transactions()[1]->hash().hex(), kBaseTx1Hash);
    BOOST_REQUIRE_EQUAL(block1->transactions()[2]->hash().hex(), kBaseTx2Hash);

    auto [err1, header1] = node.execute(block1);
    BOOST_REQUIRE_MESSAGE(!err1, "block 1 failed: " + (err1 ? err1->errorMessage() : ""));
    BOOST_REQUIRE(header1);
    BOOST_REQUIRE_EQUAL(block1->receiptsSize(), 3U);

    // Pre-activation assertions against the independent base-recorded (cf044b2f2) fixture.
    auto r1Buy = block1->receipts()[0];
    auto r1Refund = block1->receipts()[1];
    auto r1Transfer = block1->receipts()[2];
    BOOST_CHECK_EQUAL(r1Buy->status(), 0);
    BOOST_CHECK_EQUAL(r1Refund->status(), 0);
    BOOST_CHECK_EQUAL(r1Transfer->status(), 0);
    BOOST_CHECK_EQUAL(r1Buy->gasUsed(), u256(kBaseBuyGasUsed));
    BOOST_CHECK_EQUAL(r1Refund->gasUsed(), u256(kBaseRefundGasUsed));
    BOOST_CHECK_EQUAL(r1Transfer->gasUsed(), u256(kBaseTransferGasUsed));
    BOOST_CHECK_EQUAL(header1->gasUsed(), u256(kBaseBlockGasUsed));
    BOOST_CHECK_EQUAL(header1->txsRoot().hex(), kBaseTxsRoot);
    BOOST_CHECK_EQUAL(header1->stateRoot().hex(), kBaseStateRoot);
    BOOST_CHECK_EQUAL(header1->receiptsRoot().hex(), kBaseReceiptsRoot);
    BOOST_CHECK_EQUAL(header1->receiptsRoot(), expectedReceiptsMerkle(*block1, *node.hashImpl));
    BOOST_CHECK_EQUAL(header1->hash().hex(), kBaseBlockHash);

    BOOST_CHECK_EQUAL(node.readBalance(buyPreAddr), expectedPreBuyBalance);
    BOOST_CHECK_EQUAL(node.readBalance(makeAddress(0xc1)), u256(0));
    BOOST_CHECK_EQUAL(node.readBalance(refundPreAddr), expectedPreRefundBalance);
    BOOST_CHECK_EQUAL(node.readBalance(transferPreAddr), u256(80));
    BOOST_CHECK_EQUAL(node.readBalance(makeAddress(0xe1)), expectedPreTransferRecipientBalance);
    node.commit(header1);

    // Height 2: activation height (V3_18_0, bugfix_v1_gas_balance_overflow ON).
    auto block2 = buildHeightBlock(2, protocol::BlockVersion::V3_18_0_VERSION, *keyBuyPost,
        *keyRefundPost, makeAddress(0xc2), *keyTransferPost, makeAddress(0xe2));
    auto [err2, header2] = node.execute(block2);
    BOOST_REQUIRE_MESSAGE(!err2, "block 2 failed: " + (err2 ? err2->errorMessage() : ""));
    BOOST_REQUIRE(header2);
    BOOST_REQUIRE_EQUAL(block2->receiptsSize(), 3U);

    // Post-activation assertions: all 3 overflow paths rejected/rolled back with conservation.
    auto r2Buy = block2->receipts()[0];
    auto r2Refund = block2->receipts()[1];
    auto r2Transfer = block2->receipts()[2];
    const auto notEnoughCash = static_cast<int32_t>(protocol::TransactionStatus::NotEnoughCash);
    BOOST_CHECK_EQUAL(r2Buy->status(), notEnoughCash);
    BOOST_CHECK_EQUAL(r2Buy->gasUsed(), u256(0));
    BOOST_CHECK_EQUAL(r2Refund->status(), notEnoughCash);
    BOOST_CHECK_GT(r2Refund->gasUsed(), u256(0));
    BOOST_CHECK_LT(r2Refund->gasUsed(), u256(refundGasLimit));
    BOOST_CHECK_EQUAL(r2Transfer->status(), notEnoughCash);
    BOOST_CHECK_EQUAL(
        header2->gasUsed(), r2Buy->gasUsed() + r2Refund->gasUsed() + r2Transfer->gasUsed());
    BOOST_CHECK_EQUAL(header2->receiptsRoot(), expectedReceiptsMerkle(*block2, *node.hashImpl));
    BOOST_CHECK_NE(header2->stateRoot(), h256{});

    auto const buyPostAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyBuyPost, *node.hashImpl));
    auto const refundPostAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyRefundPost, *node.hashImpl));
    auto const transferPostAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyTransferPost, *node.hashImpl));
    BOOST_CHECK_EQUAL(node.readBalance(buyPostAddr), u256(0));
    BOOST_CHECK_EQUAL(node.readBalance(makeAddress(0xc2)), refundContractInit);
    BOOST_CHECK_EQUAL(node.readBalance(refundPostAddr),
        refundSenderInit - u256(r2Refund->gasUsed()) * refundGasPrice);
    BOOST_CHECK_EQUAL(node.readBalance(transferPostAddr), u256(100));
    BOOST_CHECK_EQUAL(node.readBalance(makeAddress(0xe2)), transferRecipientInit);
    node.commit(header2);

    // Deterministic replay verification on a fresh node:
    //   - Height 1 verifies (verify=true) against the independent base-recorded historicalHeader1
    //     so any regression shared by both new nodes fails immediately.
    //   - Height 2 verifies (verify=true) across the V3_17_0 -> V3_18_0 upgrade boundary.
    BWRNode replayNode(makeConfigFn(kActivationHeight));
    initState(replayNode);

    auto replayBlock1 = buildHeightBlock(1, protocol::BlockVersion::V3_17_0_VERSION, *keyBuyPre,
        *keyRefundPre, makeAddress(0xc1), *keyTransferPre, makeAddress(0xe1));
    replayBlock1->setBlockHeader(historicalHeader1);
    auto [repErr1, repHeader1] = replayNode.execute(replayBlock1, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(
        !repErr1, "pre-activation replay failed: " + (repErr1 ? repErr1->errorMessage() : ""));
    BOOST_CHECK_EQUAL(repHeader1->stateRoot().hex(), kBaseStateRoot);
    BOOST_CHECK_EQUAL(repHeader1->receiptsRoot().hex(), kBaseReceiptsRoot);
    BOOST_CHECK_EQUAL(repHeader1->txsRoot().hex(), kBaseTxsRoot);
    BOOST_CHECK_EQUAL(repHeader1->gasUsed(), u256(kBaseBlockGasUsed));
    BOOST_CHECK_EQUAL(repHeader1->hash().hex(), kBaseBlockHash);
    BOOST_REQUIRE_EQUAL(replayBlock1->receiptsSize(), 3U);
    BOOST_CHECK_EQUAL(replayBlock1->receipts()[0]->status(), 0);
    BOOST_CHECK_EQUAL(replayBlock1->receipts()[1]->status(), 0);
    BOOST_CHECK_EQUAL(replayBlock1->receipts()[2]->status(), 0);
    BOOST_CHECK_EQUAL(replayBlock1->receipts()[0]->gasUsed(), u256(kBaseBuyGasUsed));
    BOOST_CHECK_EQUAL(replayBlock1->receipts()[1]->gasUsed(), u256(kBaseRefundGasUsed));
    BOOST_CHECK_EQUAL(replayBlock1->receipts()[2]->gasUsed(), u256(kBaseTransferGasUsed));
    BOOST_CHECK_EQUAL(replayNode.readBalance(buyPreAddr), expectedPreBuyBalance);
    BOOST_CHECK_EQUAL(replayNode.readBalance(makeAddress(0xc1)), u256(0));
    BOOST_CHECK_EQUAL(replayNode.readBalance(refundPreAddr), expectedPreRefundBalance);
    BOOST_CHECK_EQUAL(replayNode.readBalance(transferPreAddr), u256(80));
    BOOST_CHECK_EQUAL(
        replayNode.readBalance(makeAddress(0xe1)), expectedPreTransferRecipientBalance);
    replayNode.commit(repHeader1);

    auto replayBlock2 = buildHeightBlock(2, protocol::BlockVersion::V3_18_0_VERSION, *keyBuyPost,
        *keyRefundPost, makeAddress(0xc2), *keyTransferPost, makeAddress(0xe2));
    replayBlock2->setBlockHeader(header2);
    auto [repErr2, repHeader2] = replayNode.execute(replayBlock2, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(
        !repErr2, "post-activation replay failed: " + (repErr2 ? repErr2->errorMessage() : ""));
    BOOST_CHECK_EQUAL(repHeader2->stateRoot(), header2->stateRoot());
    BOOST_CHECK_EQUAL(repHeader2->receiptsRoot(), header2->receiptsRoot());
    BOOST_CHECK_EQUAL(repHeader2->hash(), header2->hash());

    // Isolated single-flag control: run the EXACT same block 2 under the full V3_18_0 feature set
    // (bugfix_tx_intrinsic_gas and bugfix_eip161_1052_account_semantics remain ON) with ONLY
    // bugfix_v1_gas_balance_overflow cleared via withoutFlag().
    {
        BWRNode controlVerifyNode(
            makeConfigFn(kActivationHeight, /*stripOverflowFixAtActivation=*/true));
        initState(controlVerifyNode);
        auto ctrlBlock1 = buildHeightBlock(1, protocol::BlockVersion::V3_17_0_VERSION, *keyBuyPre,
            *keyRefundPre, makeAddress(0xc1), *keyTransferPre, makeAddress(0xe1));
        ctrlBlock1->setBlockHeader(historicalHeader1);
        auto [ctrlErr1, ctrlHdr1] = controlVerifyNode.execute(ctrlBlock1, /*verify=*/true);
        BOOST_REQUIRE(!ctrlErr1);
        controlVerifyNode.commit(ctrlHdr1);

        auto ctrlBlock2 = buildHeightBlock(2, protocol::BlockVersion::V3_18_0_VERSION, *keyBuyPost,
            *keyRefundPost, makeAddress(0xc2), *keyTransferPost, makeAddress(0xe2));
        ctrlBlock2->setBlockHeader(header2);
        auto [ctrlErr2, ctrlHdr2] = controlVerifyNode.execute(ctrlBlock2, /*verify=*/true);
        BOOST_CHECK(ctrlErr2 != nullptr);
        BOOST_CHECK(ctrlHdr2 == nullptr);
    }
    {
        BWRNode controlExecNode(
            makeConfigFn(kActivationHeight, /*stripOverflowFixAtActivation=*/true));
        initState(controlExecNode);
        auto ctrlBlock1 = buildHeightBlock(1, protocol::BlockVersion::V3_17_0_VERSION, *keyBuyPre,
            *keyRefundPre, makeAddress(0xc1), *keyTransferPre, makeAddress(0xe1));
        ctrlBlock1->setBlockHeader(historicalHeader1);
        auto [ctrlErr1, ctrlHdr1] = controlExecNode.execute(ctrlBlock1, /*verify=*/true);
        BOOST_REQUIRE(!ctrlErr1);
        controlExecNode.commit(ctrlHdr1);

        auto ctrlBlock2 = buildHeightBlock(2, protocol::BlockVersion::V3_18_0_VERSION, *keyBuyPost,
            *keyRefundPost, makeAddress(0xc2), *keyTransferPost, makeAddress(0xe2));
        auto [ctrlErr2, ctrlHdr2] = controlExecNode.execute(ctrlBlock2, /*verify=*/false);
        BOOST_REQUIRE(!ctrlErr2);
        BOOST_REQUIRE(ctrlHdr2);
        BOOST_REQUIRE_EQUAL(ctrlBlock2->receiptsSize(), 3U);
        BOOST_CHECK_EQUAL(ctrlBlock2->receipts()[0]->status(), 0);
        BOOST_CHECK_EQUAL(ctrlBlock2->receipts()[1]->status(), 0);
        BOOST_CHECK_EQUAL(ctrlBlock2->receipts()[2]->status(), 0);
        BOOST_CHECK_NE(ctrlHdr2->stateRoot(), header2->stateRoot());
        BOOST_CHECK_NE(ctrlHdr2->receiptsRoot(), header2->receiptsRoot());
        BOOST_CHECK_NE(ctrlHdr2->hash(), header2->hash());
        BOOST_CHECK_EQUAL(controlExecNode.readBalance(buyPostAddr),
            u256(1) + u256(buyGasOverflowLimit - ctrlBlock2->receipts()[0]->gasUsed()) *
                          buyGasOverflowPrice);
        BOOST_CHECK_EQUAL(controlExecNode.readBalance(makeAddress(0xc2)), u256(0));
        BOOST_CHECK_EQUAL(controlExecNode.readBalance(transferPostAddr), u256(80));
        BOOST_CHECK_EQUAL(
            controlExecNode.readBalance(makeAddress(0xe2)), expectedPreTransferRecipientBalance);
    }

    // Confirm upgrade-height boundary: deferring V3_18_0 activation past height 2 fails
    // verify=true.
    BWRNode unupgradedNode(makeConfigFn(/*activationHeight=*/999));
    initState(unupgradedNode);
    auto unupBlock1 = buildHeightBlock(1, protocol::BlockVersion::V3_17_0_VERSION, *keyBuyPre,
        *keyRefundPre, makeAddress(0xc1), *keyTransferPre, makeAddress(0xe1));
    unupBlock1->setBlockHeader(historicalHeader1);
    auto [unupErr1, unupHeader1] = unupgradedNode.execute(unupBlock1, /*verify=*/true);
    BOOST_REQUIRE(!unupErr1);
    unupgradedNode.commit(unupHeader1);

    auto unupBlock2 = buildHeightBlock(2, protocol::BlockVersion::V3_18_0_VERSION, *keyBuyPost,
        *keyRefundPost, makeAddress(0xc2), *keyTransferPost, makeAddress(0xe2));
    unupBlock2->setBlockHeader(header2);
    auto [unupErr2, unupHeader2] = unupgradedNode.execute(unupBlock2, /*verify=*/true);
    BOOST_CHECK(unupErr2 != nullptr);
    BOOST_CHECK(unupHeader2 == nullptr);
}

// Replay across feature activation for the legacy consumeBalance() path
// (bugfix_gas_payment_balance_precheck OFF) at height 1 vs height 2, including
// independent base-recorded (cf044b2f2) historical header verification at height 1 and a
// withoutFlag() single-flag control at height 2.
BOOST_AUTO_TEST_CASE(v1LegacyConsumeBalanceOverflowFeatureActivationReplay)
{
    const u256 hugeGasPrice = u256(1) << 253;  // 21000 * 2^253 == 0 mod 2^256
    auto const makeConfigure = [hugeGasPrice](bool stripOverflowFixAtHeight2 = false) {
        return [hugeGasPrice, stripOverflowFixAtHeight2](
                   ledger::LedgerConfig& cfg, protocol::BlockNumber blockNumber) {
            ledger::Features features;
            gas_characterization::enableWithDependencies(
                features, ledger::Features::Flag::feature_balance_policy1);
            BOOST_REQUIRE_NO_THROW(
                features.validate(ledger::Features::Flag::feature_balance_policy1));
            if (blockNumber >= 2)
            {
                features.set(ledger::Features::Flag::bugfix_v1_gas_balance_overflow);
            }
            if (stripOverflowFixAtHeight2 && blockNumber >= 2)
            {
                features = gas_characterization::withoutFlag(
                    features, ledger::Features::Flag::bugfix_v1_gas_balance_overflow);
                BOOST_REQUIRE(
                    !features.get(ledger::Features::Flag::bugfix_v1_gas_balance_overflow));
            }
            cfg.setFeatures(features);
            cfg.setBalanceTransfer(true);
            cfg.setGasLimit({30'000'000, 0});
            cfg.setGasPrice({hugeGasPrice.str(), 0});
        };
    };

    // Independent historical header & transaction hash recorded from unmodified
    // upstream/release-3.18.0 (cf044b2f2) for height 1.
    constexpr std::string_view kBaseLegacyTxHash =
        "c75463564f383acb3e4aead5c7e45425f70e7bc06f4ca44765cfed2dd1d2f0e1";
    constexpr std::string_view kBaseLegacyStateRoot =
        "4be3c759b4f62fdb82ad88bac965231b12b4f5d15564ce13ee35c8f7aea0ea28";
    constexpr std::string_view kBaseLegacyReceiptsRoot =
        "a390624dd899e90da6a04a6ed27a62daf558796e58f0fb2fcce8d5990bcd9279";
    constexpr std::string_view kBaseLegacyTxsRoot =
        "c75463564f383acb3e4aead5c7e45425f70e7bc06f4ca44765cfed2dd1d2f0e1";
    constexpr std::string_view kBaseLegacyBlockHash =
        "a3cadb9a178ff06cb31d2060f37bd5ba6b5f7c3f28d3c31a6ae5a8f989b62b1a";
    constexpr uint64_t kBaseLegacyGasUsed = 21'000;

    auto keyPre = makeFixedKeyPair(0x21);
    auto keyPost = makeFixedKeyPair(0x22);
    auto recipientPre = makeAddress(0xf1);
    auto recipientPost = makeAddress(0xf2);

    auto const initState = [&](BWRNode& node) {
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyPre, *node.hashImpl)), u256(100));
        node.fundAccount(
            evmcAddressFromBytes(addressBytesFromKeyPair(*keyPost, *node.hashImpl)), u256(100));
    };

    BWRNode node(makeConfigure());
    initState(node);

    auto const buildBlock = [&](protocol::BlockNumber number, crypto::KeyPairInterface const& key,
                                evmc_address const& to) {
        auto block = std::make_shared<bcostars::protocol::BlockImpl>();
        block->blockHeader()->setNumber(number);
        block->blockHeader()->setVersion(
            static_cast<uint32_t>(protocol::BlockVersion::V3_18_0_VERSION));
        block->blockHeader()->setTimestamp(1700000010000LL + number * 1000);
        block->blockHeader()->calculateHash(*node.hashImpl);
        block->appendTransaction(buildSignedEip1559Tx(
            key, *node.hashImpl, 1, 0, u256(0), u256(0), 100'000, to, u256(16), {}));
        return block;
    };

    auto const preSenderAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyPre, *node.hashImpl));
    auto const postSenderAddr =
        evmcAddressFromBytes(addressBytesFromKeyPair(*keyPost, *node.hashImpl));
    auto const historicalLegacyHeader1 =
        buildHistoricalHeader(1, protocol::BlockVersion::V3_18_0_VERSION, 1700000011000LL,
            u256(kBaseLegacyGasUsed), kBaseLegacyTxsRoot, kBaseLegacyStateRoot,
            kBaseLegacyReceiptsRoot, kBaseLegacyBlockHash, *node.hashImpl);

    // Height 1: pre-activation (u256 wrap -> balanceUsed == 0, tx succeeds).
    auto block1 = buildBlock(1, *keyPre, recipientPre);
    BOOST_REQUIRE_EQUAL(block1->transactions()[0]->hash().hex(), kBaseLegacyTxHash);
    auto [err1, header1] = node.execute(block1);
    BOOST_REQUIRE(!err1);
    BOOST_REQUIRE_EQUAL(block1->receiptsSize(), 1U);
    BOOST_CHECK_EQUAL(block1->receipts()[0]->status(), 0);
    BOOST_CHECK_EQUAL(block1->receipts()[0]->gasUsed(), u256(kBaseLegacyGasUsed));
    BOOST_CHECK_EQUAL(header1->gasUsed(), u256(kBaseLegacyGasUsed));
    BOOST_CHECK_EQUAL(header1->stateRoot().hex(), kBaseLegacyStateRoot);
    BOOST_CHECK_EQUAL(header1->receiptsRoot().hex(), kBaseLegacyReceiptsRoot);
    BOOST_CHECK_EQUAL(header1->txsRoot().hex(), kBaseLegacyTxsRoot);
    BOOST_CHECK_EQUAL(header1->receiptsRoot(), expectedReceiptsMerkle(*block1, *node.hashImpl));
    BOOST_CHECK_EQUAL(header1->hash().hex(), kBaseLegacyBlockHash);
    BOOST_CHECK_EQUAL(node.readBalance(preSenderAddr), u256(84));
    BOOST_CHECK_EQUAL(node.readBalance(recipientPre), u256(16));
    node.commit(header1);

    // Height 2: post-activation (u512 check catches overflow -> NotEnoughCash + rollback).
    auto block2 = buildBlock(2, *keyPost, recipientPost);
    auto [err2, header2] = node.execute(block2);
    BOOST_REQUIRE(!err2);
    BOOST_REQUIRE_EQUAL(block2->receiptsSize(), 1U);
    BOOST_CHECK_EQUAL(block2->receipts()[0]->status(),
        static_cast<int32_t>(protocol::TransactionStatus::NotEnoughCash));
    BOOST_CHECK_EQUAL(block2->receipts()[0]->gasUsed(), u256(kBaseLegacyGasUsed));
    BOOST_CHECK_EQUAL(header2->gasUsed(), u256(kBaseLegacyGasUsed));
    BOOST_CHECK_EQUAL(header2->receiptsRoot(), expectedReceiptsMerkle(*block2, *node.hashImpl));
    BOOST_CHECK_EQUAL(node.readBalance(postSenderAddr), u256(100));
    BOOST_CHECK_EQUAL(node.readBalance(recipientPost), u256(0));
    node.commit(header2);

    // Independent historical verify=true replay at height 1 against base cf044b2f2 header,
    // followed by post-activation verify=true replay at height 2.
    BWRNode replayNode(makeConfigure());
    initState(replayNode);
    auto rep1 = buildBlock(1, *keyPre, recipientPre);
    rep1->setBlockHeader(historicalLegacyHeader1);
    auto [repErr1, repHeader1] = replayNode.execute(rep1, /*verify=*/true);
    BOOST_REQUIRE(!repErr1);
    BOOST_CHECK_EQUAL(repHeader1->stateRoot().hex(), kBaseLegacyStateRoot);
    BOOST_CHECK_EQUAL(repHeader1->receiptsRoot().hex(), kBaseLegacyReceiptsRoot);
    BOOST_CHECK_EQUAL(repHeader1->gasUsed(), u256(kBaseLegacyGasUsed));
    BOOST_CHECK_EQUAL(repHeader1->hash().hex(), kBaseLegacyBlockHash);
    BOOST_CHECK_EQUAL(rep1->receipts()[0]->status(), 0);
    BOOST_CHECK_EQUAL(replayNode.readBalance(preSenderAddr), u256(84));
    BOOST_CHECK_EQUAL(replayNode.readBalance(recipientPre), u256(16));
    replayNode.commit(repHeader1);

    auto rep2 = buildBlock(2, *keyPost, recipientPost);
    rep2->setBlockHeader(header2);
    auto [repErr2, repHeader2] = replayNode.execute(rep2, /*verify=*/true);
    BOOST_REQUIRE(!repErr2);
    BOOST_CHECK_EQUAL(repHeader2->hash(), header2->hash());

    // Single-flag control on height 2: clearing only bugfix_v1_gas_balance_overflow via
    // withoutFlag() fails verify=true against header2.
    BWRNode controlNode(makeConfigure(/*stripOverflowFixAtHeight2=*/true));
    initState(controlNode);
    auto ctrl1 = buildBlock(1, *keyPre, recipientPre);
    ctrl1->setBlockHeader(historicalLegacyHeader1);
    auto [ctrlErr1, ctrlHdr1] = controlNode.execute(ctrl1, /*verify=*/true);
    BOOST_REQUIRE(!ctrlErr1);
    controlNode.commit(ctrlHdr1);

    auto ctrl2 = buildBlock(2, *keyPost, recipientPost);
    ctrl2->setBlockHeader(header2);
    auto [ctrlErr2, ctrlHdr2] = controlNode.execute(ctrl2, /*verify=*/true);
    BOOST_CHECK(ctrlErr2 != nullptr);
    BOOST_CHECK(ctrlHdr2 == nullptr);
}

BOOST_AUTO_TEST_SUITE_END()

}  // namespace bcos::test::web3_replay_gate
