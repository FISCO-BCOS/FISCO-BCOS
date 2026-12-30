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
 * @file TestEthereumChainRollback.cpp
 * @brief Phase 3 EL shallow-reorg (EthereumChainRollback.h) end-to-end over the
 *        devp2p-sync commit lane — same harness idiom as TestMPTPrunerSyncWiring
 *        (synthetic Ethereum headers, funded accounts, decoder map, FakeLedger,
 *        memory-backed MultiLayerStorage). Asserts:
 *          (a) the stale-reorg retry: a fork block at a committed height whose parent IS
 *              the canonical block at number-1 rolls the chain back inside
 *              verifyAndCommit and commits on top — flat balances, the ledger head and
 *              the number/hash ledger rows all reflect the fork afterwards;
 *          (b) the explicit rollbackChain entry point restores the target block's state
 *              (balances back to the target height, rolled-back blocks' rows deleted,
 *              consumed journals removed);
 *          (c) refusals: a target beyond the reorg window, a target not behind the head,
 *              and a target whose journal the window already pruned all throw
 *              RollbackRefused WITHOUT touching the committed state;
 *          (d) a stale block whose parent is NOT canonical still throws
 *              StaleOrOutOfOrderBlock (no rollback happens);
 *          (e) window 0 keeps the pre-Phase-3 behavior: no journal rows are written and a
 *              stale replay throws StaleOrOutOfOrderBlock;
 *          (f) a rolled-back blob block's SYS_NUMBER_2_BLOBS row is deleted with the rest
 *              of the number-keyed rows, and a fork block at the same height lands its own.
 */

#include "EthereumBlockHashLookup.h"
#include "TrivialCheckpointStorage.h"
#include "bcos-codec/rlp/RLPEncode.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/protocol/BlockFactory.h"
#include "bcos-framework/storage/Serialize.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/storage2/VersionedMultiLayerStorage.h"
#include "bcos-framework/testutils/faker/FakeBlock.h"
#include "bcos-framework/testutils/faker/FakeLedger.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-ledger/GenesisStateRoot.h"
#include "bcos-ledger/Ledger.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-ledger/mpt/EthTrieRoots.h"
#include "bcos-rlp-protocol/EthBlockHeader.h"
#include "bcos-tars-protocol/protocol/TransactionImpl.h"
#include "bcos-tars-protocol/protocol/Web3RawTransaction.h"
#include "bcos-task/Wait.h"
#include "bcos-transaction-scheduler/EthereumBlockVerifier.h"
#include "bcos-transaction-scheduler/EthereumChainRollback.h"
#include "bcos-transaction-scheduler/SchedulerSerialImpl.h"
#include "bcos-utilities/IOServicePool.h"
#include "ethereum-executor/EthereumExecutor.h"
#include <bcos-devp2p/sync/HeaderValidator.h>
#include <boost/test/unit_test.hpp>
#include <limits>
#include <magic_enum/magic_enum.hpp>
#include <map>
#include <memory>
#include <sstream>
#include <vector>

// Anonymous namespace + RB prefix: this TU is compiled standalone (it defines the same
// MultiLayerStorage aliases as the other verifier harness TUs).
namespace
{
using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using bcos::executor_v1::eth::EthereumExecutor;
using namespace bcos::scheduler_v1;

using RBMutableStorage = memory_storage::MemoryStorage<StateKey, StateValue,
    memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
using RBBackendStorage = memory_storage::MemoryStorage<StateKey, StateValue,
    memory_storage::Attribute(memory_storage::ORDERED | memory_storage::CONCURRENT),
    std::hash<StateKey>>;
using RBCheckpointBackend = TrivialCheckpointStorage<StateKey, StateValue, RBBackendStorage>;
using RBMultiLayerStorage = MultiLayerStorage<RBMutableStorage, void, RBCheckpointBackend>;

static const u256 RBFunding = u256(1000000000000000000ULL);  // 1 ETH
static const u256 RBBaseFee = u256(1000000000);              // 1 gwei

evmc_address RBAddress(uint8_t seed)
{
    evmc_address addr{};
    addr.bytes[19] = seed;
    return addr;
}

class RBTestTransactionImpl : public bcostars::protocol::TransactionImpl
{
public:
    void markClean() { setTainted(false); }
};

task::Task<void> RBFundAccount(RBBackendStorage& storage, evmc_address const& addr, u256 balance)
{
    using namespace bcos::ledger::account;
    EVMAccount<RBBackendStorage> acc(storage, addr, nodeAddressTableMode());
    if (!co_await acc.exists())
    {
        co_await acc.create();
    }
    co_await acc.setNonce("0");
    co_await acc.setBalance(balance);
}

task::Task<u256> RBReadBalance(RBBackendStorage& storage, evmc_address const& addr)
{
    using namespace bcos::ledger::account;
    EVMAccount<RBBackendStorage> acc(storage, addr, nodeAddressTableMode());
    co_return co_await acc.balance();
}

task::Task<void> RBWriteBlockHash(
    RBBackendStorage& storage, int64_t number, crypto::HashType const& hash)
{
    storage::Entry entry;
    entry.set(hash.asBytes());
    co_await storage2::writeOne(
        storage, StateKey{ledger::SYS_NUMBER_2_HASH, std::to_string(number)}, std::move(entry));
    storage::Entry numberEntry;
    numberEntry.set(std::to_string(number));
    co_await storage2::writeOne(storage,
        StateKey{ledger::SYS_HASH_2_NUMBER, bcos::concepts::bytebuffer::toView(hash)},
        std::move(numberEntry));
}

task::Task<void> RBWriteCurrentNumber(RBBackendStorage& storage, int64_t number)
{
    storage::Entry entry(std::to_string(number));
    co_await storage2::writeOne(storage,
        StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER}, std::move(entry));
}

task::Task<void> RBWriteSystemConfig(
    RBBackendStorage& storage, std::string_view key, std::string const& value)
{
    storage::Entry entry;
    entry.set(storage::serialize::encode(ledger::SystemConfigEntry{value, 0}));
    co_await storage2::writeOne(
        storage, StateKey{ledger::SYS_CONFIG, std::string(key)}, std::move(entry));
}

/// Web3-shaped EIP-1559 value-transfer tx (same builder idiom as TestMPTPrunerSyncWiring).
std::shared_ptr<RBTestTransactionImpl> RBMakeWeb3TransferTx(evmc_address const& sender,
    evmc_address const& recipient, uint64_t value, std::string const& nonce, uint64_t maxFeePerGas)
{
    auto tx = std::make_shared<RBTestTransactionImpl>();
    auto& inner = tx->mutableInner();
    inner.data.version = 1;
    inner.data.to = bcos::toHexStringWithPrefix(
        bcos::bytes(std::begin(recipient.bytes), std::end(recipient.bytes)));
    inner.data.blockLimit = 1000;
    inner.data.chainID = "0x1";
    inner.data.nonce = nonce;
    inner.data.value = [&] {
        std::ostringstream oss;
        oss << "0x" << std::hex << value;
        return oss.str();
    }();
    inner.data.gasPrice = "0x0";
    inner.data.gasLimit = 100000;
    inner.data.maxFeePerGas = [&] {
        std::ostringstream oss;
        oss << "0x" << std::hex << maxFeePerGas;
        return oss.str();
    }();
    inner.data.maxPriorityFeePerGas = "0x0";
    inner.type = static_cast<int>(bcos::protocol::TransactionType::Web3Transaction);
    inner.web3TypedTxKind = 2;  // EIP-1559

    bcos::bytes body;
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(1));             // chainId
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(0));             // nonce
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(0));             // maxPriorityFeePerGas
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(maxFeePerGas));  // maxFeePerGas
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(100000));        // gasLimit
    bcos::codec::rlp::encode(
        body, bcos::Address(bcos::bytesConstRef(recipient.bytes, sizeof(recipient.bytes))));
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(value));  // value
    bcos::codec::rlp::encode(body, bcos::bytes{});                 // data
    body.push_back(bcos::codec::rlp::LIST_HEAD_BASE);              // empty accessList
    bcos::bytes payloadBytes;
    payloadBytes.push_back(0x02);
    bcos::codec::rlp::encodeHeader(
        payloadBytes, bcos::codec::rlp::Header{.isList = true, .payloadLength = body.size()});
    payloadBytes.insert(payloadBytes.end(), body.begin(), body.end());
    inner.extraTransactionBytes.assign(payloadBytes.begin(), payloadBytes.end());

    bcos::bytes signature(65, 0);
    signature[31] = 0x12;
    signature[63] = 0x34;
    signature[64] = 0x01;
    inner.signature.assign(signature.begin(), signature.end());

    tx->forceSender(bcos::bytes(std::begin(sender.bytes), std::end(sender.bytes)));
    tx->calculateHash(*bcos::test::createNormalCryptoSuite()->hashImpl());
    tx->markClean();
    return tx;
}

/// A PoS header skeleton with real per-block roots filled in by the caller.
bcos::protocol::EthBlockHeaderData RBBaseHeader(
    int64_t number, int64_t timestamp, bcos::h256 parentHash, uint64_t gasLimit, bcos::u256 baseFee)
{
    bcos::protocol::EthBlockHeaderData header;
    header.number = number;
    header.timestamp = timestamp;
    header.parentInfo.blockNumber = number - 1;
    header.parentInfo.blockHash = parentHash;
    header.difficulty = 0;
    header.uncleHash = bcos::protocol::c_emptyOmmersHash;
    header.gasLimit = gasLimit;
    header.gasUsed = 0;
    header.baseFee = baseFee;
    header.prevRandao = bcos::h256{};
    header.coinbase = bcos::Address{};
    header.nonce = bcos::h64{};
    header.stateRoot = ledger::mpt::emptyRootHash();
    header.txsRoot = ledger::mpt::emptyRootHash();
    header.receiptsRoot = ledger::mpt::emptyRootHash();
    // Shanghai is active from genesis in this suite: every block commits to the
    // empty withdrawals trie and carries an empty withdrawals list.
    header.withdrawalsHash = ledger::mpt::emptyRootHash();
    return header;
}

task::Task<void> RBWriteHeaderRow(RBBackendStorage& storage, protocol::BlockFactory& blockFactory,
    protocol::EthBlockHeaderData const& ethHeader)
{
    bcos::bytes rlp;
    bcos::codec::rlp::encode(rlp, ethHeader);
    auto header = blockFactory.blockHeaderFactory()->createBlockHeader();
    protocol::EthBlockHeader::toTarsHeader(header, bcos::bytesConstRef(rlp.data(), rlp.size()));
    bcos::bytes encoded;
    header->encode(encoded);
    storage::Entry entry;
    entry.set(std::move(encoded));
    co_await storage2::writeOne(storage,
        StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(ethHeader.number)},
        std::move(entry));
}

/// An EMPTY fork block on top of @p parent (no transactions): the state root is the
/// parent's, every deterministic root is the empty value, and the base fee follows
/// EIP-1559 from the parent header.
bcos::protocol::EthBlockHeaderData RBEmptyChildHeader(
    bcos::protocol::EthBlockHeaderData const& parent, uint64_t gasLimit)
{
    auto header =
        RBBaseHeader(parent.number + 1, parent.timestamp + 1, bcos::protocol::ethHeaderHash(parent),
            gasLimit, bcos::devp2p::sync::computeNextBaseFee(parent));
    header.stateRoot = parent.stateRoot;
    return header;
}

/// Whether a row physically exists in the committed backend.
bool rowInBackend(RBBackendStorage& backend, std::string_view table, std::string_view key)
{
    return task::syncWait(storage2::existsOne(backend, StateKeyView{table, key}));
}

class RBFixture
{
public:
    bcos::crypto::CryptoSuite::Ptr cryptoSuite = std::make_shared<bcos::crypto::CryptoSuite>(
        std::make_shared<bcos::crypto::Keccak256>(), nullptr, nullptr);
    bcostars::protocol::TransactionReceiptFactoryImpl receiptFactory{cryptoSuite};
    RBBackendStorage backendStorage;
    RBCheckpointBackend checkpointBackend{backendStorage};
    RBMultiLayerStorage multiLayerStorage{checkpointBackend};
    eth::BlockHashLookup blockHashLookup;
    std::shared_ptr<EthereumExecutor> executor;
    bcos::protocol::BlockFactory::Ptr blockFactory;

    RBFixture()
    {
        blockHashLookup = [&backend = backendStorage](
                              int64_t blockNumber, int64_t currentHeight) -> evmc::bytes32 {
            return initializer::ethBlockHashLookupFromStorage(backend, blockNumber, currentHeight);
        };
        executor = std::make_shared<EthereumExecutor>(receiptFactory, blockHashLookup);
        blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    }
};

/// Everything one chain-building run needs, bundled so several tests can share the
/// scenario: a funded sender, genesis rows, and a driveChain() that produces + commits
/// `count` transfer blocks through the verifier (the devp2p-sync lane), returning the
/// per-block headers/roots for later assertions.
struct RBChain
{
    evmc_address sender = RBAddress(7);
    evmc_address recipient = RBAddress(0x21);
    bcos::protocol::EthBlockHeaderData genesisHeader;
    bcos::h256 genesisHash;
    std::vector<bcos::protocol::EthBlockHeaderData> headers;  // headers[i-1] = block i
    std::map<protocol::BlockNumber, bcos::h256> hashes;
    std::map<protocol::BlockNumber, bcos::h256> roots;
    std::map<bcos::bytes, protocol::Transaction::Ptr> rawToTx;
    u256 gasCost = 0;
};

constexpr uint64_t kGasLimit = 30000000;

task::Task<void> RBSetupGenesis(RBFixture& fixture, RBChain& chain)
{
    co_await RBFundAccount(fixture.backendStorage, chain.sender, RBFunding);
    co_await RBFundAccount(fixture.backendStorage, chain.recipient, 0);
    chain.genesisHeader = RBBaseHeader(0, 1600000000, bcos::h256{}, kGasLimit, RBBaseFee);
    chain.genesisHash = bcos::protocol::ethHeaderHash(chain.genesisHeader);
    co_await RBWriteBlockHash(fixture.backendStorage, 0, chain.genesisHash);
    co_await RBWriteHeaderRow(fixture.backendStorage, *fixture.blockFactory, chain.genesisHeader);
    co_await RBWriteCurrentNumber(fixture.backendStorage, 0);
    co_await RBWriteSystemConfig(fixture.backendStorage,
        std::string(magic_enum::enum_name(ledger::SystemConfig::executor_version)),
        std::to_string(ledger::ETHEREUM_EXECUTOR_VERSION));
    co_await RBWriteSystemConfig(fixture.backendStorage,
        std::string(magic_enum::enum_name(ledger::SystemConfig::tx_gas_limit)), "30000000");
    chain.roots[0] = chain.genesisHeader.stateRoot;
    chain.hashes[0] = chain.genesisHash;
}

/// Produce + commit blocks 1..count through @p verifier (each one sender->recipient
/// transfer of 100 wei), exactly like TestMPTPrunerSyncWiring's loop: the production side
/// runs on a SEPARATE MultiLayerStorage over the same backend, then the block replays
/// through verifyAndCommit on the fixture's storage.
task::Task<void> RBDriveChain(RBFixture& fixture, SchedulerSerialImpl& scheduler,
    EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>& verifier,
    bcos::test::FakeLedger& fakeLedger, RBChain& chain, protocol::BlockNumber count)
{
    scheduler_v1::EvmcForkTimestamps forks;
    forks.londonTime = 0;
    forks.parisTime = 0;
    forks.shanghaiTime = 0;
    using ViewType = RBMultiLayerStorage::ViewType;
    EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>::StateRootCalculator<ViewType>
        stateRootCalc = [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
        BOOST_THROW_EXCEPTION(
            std::runtime_error{"legacy state-root fold must not run for executor v2"});
    };
    auto decoder = [&chain](bcos::bytes const& raw) -> protocol::Transaction::Ptr {
        return chain.rawToTx.at(raw);
    };

    RBCheckpointBackend prodCheckpoint{fixture.backendStorage};
    RBMultiLayerStorage prodStorage{prodCheckpoint};

    auto prevEthHeader = chain.genesisHeader;
    for (protocol::BlockNumber number = 1; number <= count; ++number)
    {
        auto const timestamp = 1600000000 + number;
        auto tx = RBMakeWeb3TransferTx(
            chain.sender, chain.recipient, 100, std::to_string(number - 1), 1000000000);
        auto raw = bcostars::protocol::reassembleWeb3RawTransaction(
            tx->extraTransactionBytes(), tx->signatureData());
        chain.rawToTx[raw] = tx;

        auto baseFee = bcos::devp2p::sync::computeNextBaseFee(prevEthHeader);
        chain.gasCost += u256(21000) * baseFee;

        ledger::LedgerConfig prodConfig;
        prodConfig.setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
        prodConfig.setEVMCRevision(EVMC_SHANGHAI);
        prodConfig.setGasLimit({kGasLimit, number});
        prodConfig.setGasPrice({scheduler_v1::u256ToHexString(baseFee), number});
        prodConfig.setDifficulty(0);

        bcostars::protocol::BlockHeaderImpl prodHeader;
        prodHeader.setNumber(number);
        prodHeader.setTimestamp(timestamp * 1000L);
        prodHeader.setParentInfo({number - 1, bcos::protocol::ethHeaderHash(prevEthHeader)});
        prodHeader.setGasLimit(u256(kGasLimit));
        prodHeader.calculateHash(*fixture.cryptoSuite->hashImpl());

        auto view = prodStorage.fork();
        view.newMutable();
        std::vector<protocol::Transaction::Ptr> txs{tx};
        auto receipts = co_await scheduler.executeBlock(
            view, *fixture.executor, prodHeader, txs | ::ranges::views::indirect, prodConfig);
        BOOST_REQUIRE_EQUAL(receipts.size(), 1u);
        BOOST_CHECK_EQUAL(receipts[0]->status(), 0);
        auto comp = co_await std::remove_reference_t<decltype(verifier)>::computeEthereumRoots(
            receipts, txs | ::ranges::views::indirect, std::vector<bcos::bytes>{raw});
        auto stateRoot = co_await std::remove_reference_t<decltype(verifier)>::computeMptStateRoot(
            view, prevEthHeader.stateRoot, prodConfig);
        prodStorage.pushView(std::move(view));

        auto ethHeader = RBBaseHeader(
            number, timestamp, bcos::protocol::ethHeaderHash(prevEthHeader), kGasLimit, baseFee);
        ethHeader.stateRoot = stateRoot;
        ethHeader.txsRoot = comp.txsRoot;
        ethHeader.receiptsRoot = comp.receiptsRoot;
        ethHeader.gasUsed = comp.gasUsed;
        ethHeader.logsBloom = comp.logsBloom;

        auto result = co_await verifier.verifyAndCommit(fixture.multiLayerStorage, fakeLedger,
            ethHeader, prevEthHeader, std::vector<bcos::bytes>{raw}, std::vector<bcos::bytes>{},
            forks, 1, std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc);
        BOOST_REQUIRE_MESSAGE(result.valid, "block " << number << " invalid: " << result.error);
        // FakeLedger::prewriteBlock is a no-op: write the ledger metadata rows the real
        // Ledger::prewriteBlock would have written (same as TestMPTPrunerSyncWiring).
        co_await RBWriteCurrentNumber(fixture.backendStorage, number);
        co_await RBWriteBlockHash(
            fixture.backendStorage, number, bcos::protocol::ethHeaderHash(ethHeader));

        chain.headers.push_back(ethHeader);
        chain.hashes[number] = bcos::protocol::ethHeaderHash(ethHeader);
        chain.roots[number] = stateRoot;
        prevEthHeader = ethHeader;
    }
}
}  // namespace

BOOST_AUTO_TEST_SUITE(EthereumChainRollbackSuite)

// (a) The stale-reorg retry: commit chain A1..A4, then feed the verifier a fork block B3
// whose parent is the canonical A2 — the verifier must rewind to 2 and commit B3, all
// inside verifyAndCommit.
BOOST_FIXTURE_TEST_CASE(staleReorgRetryRollsBackAndCommits, RBFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBStale");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);

        constexpr int64_t c_reorgWindow = 4;
        auto fakeLedger = std::make_shared<bcos::test::FakeLedger>();
        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory, nullptr, c_reorgWindow);
        co_await RBDriveChain(*this, scheduler, verifier, *fakeLedger, chain, 4);

        // Pre-reorg sanity: head 4, the recipient holds 4x100 wei, journals 1..4 exist.
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(400));
        for (protocol::BlockNumber n = 1; n <= 4; ++n)
        {
            BOOST_CHECK_MESSAGE(
                rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, std::to_string(n)),
                "journal missing before the reorg at block " << n);
        }

        // The fork block: EMPTY block B3 on the canonical A2 (state root = root(A2)).
        auto forkHeader = RBEmptyChildHeader(chain.headers[1], kGasLimit);
        scheduler_v1::EvmcForkTimestamps forks;
        forks.londonTime = 0;
        forks.parisTime = 0;
        forks.shanghaiTime = 0;
        using ViewType = RBMultiLayerStorage::ViewType;
        Verifier::StateRootCalculator<ViewType> stateRootCalc =
            [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
            BOOST_THROW_EXCEPTION(
                std::runtime_error{"legacy state-root fold must not run for executor v2"});
        };
        auto decoder = [&chain](bcos::bytes const& raw) -> protocol::Transaction::Ptr {
            return chain.rawToTx.at(raw);
        };
        auto result = co_await verifier.verifyAndCommit(multiLayerStorage, *fakeLedger, forkHeader,
            chain.headers[1], std::vector<bcos::bytes>{}, std::vector<bcos::bytes>{}, forks, 1,
            std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc);
        BOOST_REQUIRE_MESSAGE(result.valid, "fork block invalid: " << result.error);
        BOOST_CHECK_EQUAL(result.stateRoot, chain.roots[2]);

        // The rollback rewound flat state to block 2: the recipient is back to 200 wei.
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));

        // The rolled-back blocks' number-keyed rows are gone: A3/A4's number->hash,
        // A3/A4's hash->number (the engine idempotence invariant) and A4's journal.
        // Journal row 3 EXISTS again — it is B3's own journal, written by the fork block's
        // commit after the rollback consumed A3's.
        for (protocol::BlockNumber n = 3; n <= 4; ++n)
        {
            BOOST_CHECK_MESSAGE(
                !rowInBackend(backendStorage, ledger::SYS_NUMBER_2_HASH, std::to_string(n)),
                "number->hash of rolled-back block " << n << " survived");
            auto const hashBinary = chain.hashes[n].asBytes();
            BOOST_CHECK_MESSAGE(
                !rowInBackend(backendStorage, ledger::SYS_HASH_2_NUMBER,
                    std::string_view(
                        reinterpret_cast<char const*>(hashBinary.data()), hashBinary.size())),
                "hash->number of rolled-back block " << n << " survived");
        }
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "3"));
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "4"));
        // Blocks 1..2 keep their rows.
        for (protocol::BlockNumber n = 1; n <= 2; ++n)
        {
            BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_NUMBER_2_HASH, std::to_string(n)));
            BOOST_CHECK(
                rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, std::to_string(n)));
        }
        // FakeLedger never wrote current_number for the fork block — the rollback set it to
        // 2 and the (no-op) FakeLedger prewrite left it there; the next block's height guard
        // must see head 3 only after the test writes the row the real ledger would. Here
        // the rollback's own write is what's stored:
        {
            auto view = multiLayerStorage.forkCommitted();
            auto head = co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
            BOOST_CHECK_EQUAL(head, 2);
        }
    }());
}

// (b)+(c) The explicit rollbackChain entry point and every refusal shape.
BOOST_FIXTURE_TEST_CASE(rollbackChainRestoresAndRefuses, RBFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBExplicit");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);

        constexpr int64_t c_reorgWindow = 2;
        auto fakeLedger = std::make_shared<bcos::test::FakeLedger>();
        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory, nullptr, c_reorgWindow);
        co_await RBDriveChain(*this, scheduler, verifier, *fakeLedger, chain, 4);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(400));

        // Window pruning: commits 3 and 4 deleted the journals of blocks 1 and 2
        // (expired = N - window).
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "3"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "4"));

        // (c1) Beyond the window: depth 3 > 2 — refused, state untouched.
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(multiLayerStorage, 1), RollbackRefused);
        // (c2) Not behind the head — refused.
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(multiLayerStorage, 4), RollbackRefused);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(400));

        // (b) The good rollback: 4 -> 2 (depth 2 == window, journals 3 and 4 present).
        auto result = co_await verifier.rollbackChain(multiLayerStorage, 2);
        BOOST_CHECK_EQUAL(result.oldHead, 4);
        BOOST_CHECK_EQUAL(result.newHead, 2);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        {
            auto view = multiLayerStorage.forkCommitted();
            auto head = co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
            BOOST_CHECK_EQUAL(head, 2);
        }
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "3"));
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "4"));
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_NUMBER_2_HASH, "3"));
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_NUMBER_2_HASH, "4"));

        // (c3) Journal pruned by the window: rolling further to block 1 needs journal 2,
        //      which commit 4 already deleted — refused, and block 2's state stays.
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(multiLayerStorage, 1), RollbackRefused);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        {
            auto view = multiLayerStorage.forkCommitted();
            auto head = co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
            BOOST_CHECK_EQUAL(head, 2);
        }
    }());
}

// (d) A stale block whose parent is NOT canonical gets no retry: StaleOrOutOfOrderBlock,
// and the committed chain is untouched.
BOOST_FIXTURE_TEST_CASE(staleNonCanonicalParentStillThrows, RBFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBNonCanon");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);

        constexpr int64_t c_reorgWindow = 4;
        auto fakeLedger = std::make_shared<bcos::test::FakeLedger>();
        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory, nullptr, c_reorgWindow);
        co_await RBDriveChain(*this, scheduler, verifier, *fakeLedger, chain, 4);

        // A "block 3" that follows a NON-canonical parent cleanly: B2 is a plausible
        // block-2 header (A2 with different extraData, hence a different hash) that is
        // NOT the canonical A2. The stateless parent-relative check (step 1b) passes;
        // the retry's canonical-parent check (B2's hash != the canonical A2 at
        // number-1 = 2) fails, so the original stale throw must surface.
        auto nonCanonicalParent = chain.headers[1];
        nonCanonicalParent.extraData = bcos::bytes{bcos::byte{0x42}};
        auto bogus = RBEmptyChildHeader(nonCanonicalParent, kGasLimit);
        scheduler_v1::EvmcForkTimestamps forks;
        forks.londonTime = 0;
        forks.parisTime = 0;
        forks.shanghaiTime = 0;
        using ViewType = RBMultiLayerStorage::ViewType;
        Verifier::StateRootCalculator<ViewType> stateRootCalc =
            [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
            BOOST_THROW_EXCEPTION(
                std::runtime_error{"legacy state-root fold must not run for executor v2"});
        };
        auto decoder = [&chain](bcos::bytes const& raw) -> protocol::Transaction::Ptr {
            return chain.rawToTx.at(raw);
        };
        BOOST_CHECK_THROW(
            co_await verifier.verifyAndCommit(multiLayerStorage, *fakeLedger, bogus,
                nonCanonicalParent, std::vector<bcos::bytes>{}, std::vector<bcos::bytes>{}, forks,
                1, std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc),
            StaleOrOutOfOrderBlock);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(400));
        {
            auto view = multiLayerStorage.forkCommitted();
            auto head = co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
            BOOST_CHECK_EQUAL(head, 4);
        }
    }());
}

// (e) Window 0 (the default) writes no journals and keeps the plain stale throw.
BOOST_FIXTURE_TEST_CASE(disabledWindowJournalsNothing, RBFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBDisabled");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);

        auto fakeLedger = std::make_shared<bcos::test::FakeLedger>();
        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory);  // reorgWindow defaults to 0
        co_await RBDriveChain(*this, scheduler, verifier, *fakeLedger, chain, 2);

        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));

        // A canonical-parent fork block gets NO retry with the window disabled.
        auto forkHeader = RBEmptyChildHeader(chain.headers[0], kGasLimit);
        scheduler_v1::EvmcForkTimestamps forks;
        forks.londonTime = 0;
        forks.parisTime = 0;
        forks.shanghaiTime = 0;
        using ViewType = RBMultiLayerStorage::ViewType;
        Verifier::StateRootCalculator<ViewType> stateRootCalc =
            [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
            BOOST_THROW_EXCEPTION(
                std::runtime_error{"legacy state-root fold must not run for executor v2"});
        };
        auto decoder = [&chain](bcos::bytes const& raw) -> protocol::Transaction::Ptr {
            return chain.rawToTx.at(raw);
        };
        BOOST_CHECK_THROW(
            co_await verifier.verifyAndCommit(multiLayerStorage, *fakeLedger, forkHeader,
                chain.headers[0], std::vector<bcos::bytes>{}, std::vector<bcos::bytes>{}, forks, 1,
                std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc),
            StaleOrOutOfOrderBlock);
        // And the explicit entry point refuses immediately.
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(multiLayerStorage, 0), RollbackRefused);
    }());
}

// (f) A blob-carrying block's SYS_NUMBER_2_BLOBS row (written by the engine lane's commit
// for locally built blocks, served by engine_getBlobsV*) must not survive a rollback:
// the rolled-back heights lose the row, and a fork block committing at the same height
// afterwards lands its own row cleanly.
BOOST_FIXTURE_TEST_CASE(rollbackDeletesBlobRows, RBFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBBlobs");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);

        constexpr int64_t c_reorgWindow = 4;
        auto fakeLedger = std::make_shared<bcos::test::FakeLedger>();
        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory, nullptr, c_reorgWindow);
        co_await RBDriveChain(*this, scheduler, verifier, *fakeLedger, chain, 4);

        // Simulate the engine-lane commit rows for blob-carrying blocks 3 and 4
        // (FakeLedger::prewriteBlock is a no-op, so the test writes them the same
        // way it writes the number/hash rows).
        auto writeBlobRow = [this](protocol::BlockNumber number,
                                bcos::bytes payload) -> task::Task<void> {
            storage::Entry entry;
            entry.set(std::move(payload));
            co_await storage2::writeOne(backendStorage,
                StateKey{ledger::SYS_NUMBER_2_BLOBS, std::to_string(number)}, std::move(entry));
        };
        auto readBlobRow = [this](protocol::BlockNumber number) -> task::Task<bcos::bytes> {
            auto entry = co_await storage2::readOne(
                backendStorage, StateKeyView{ledger::SYS_NUMBER_2_BLOBS, std::to_string(number)});
            BOOST_REQUIRE(entry);
            co_return bcos::bytes(entry->get().begin(), entry->get().end());
        };
        co_await writeBlobRow(3, {bcos::byte{0xA3}});
        co_await writeBlobRow(4, {bcos::byte{0xA4}});
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_NUMBER_2_BLOBS, "3"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_NUMBER_2_BLOBS, "4"));

        auto result = co_await verifier.rollbackChain(multiLayerStorage, 2);
        BOOST_CHECK_EQUAL(result.oldHead, 4);
        BOOST_CHECK_EQUAL(result.newHead, 2);
        BOOST_CHECK_MESSAGE(!rowInBackend(backendStorage, ledger::SYS_NUMBER_2_BLOBS, "3"),
            "blob row of rolled-back block 3 survived");
        BOOST_CHECK_MESSAGE(!rowInBackend(backendStorage, ledger::SYS_NUMBER_2_BLOBS, "4"),
            "blob row of rolled-back block 4 survived");

        // The fork block committing at height 3 writes its own row; nothing stale
        // lingers underneath it.
        co_await writeBlobRow(3, {bcos::byte{0xB3}});
        BOOST_CHECK((co_await readBlobRow(3)) == bcos::bytes{bcos::byte{0xB3}});
    }());
}


namespace
{
using RBVersionedMultiLayerStorage =
    VersionedMultiLayerStorage<RBMutableStorage, void, RBCheckpointBackend>;

task::Task<void> RBSeedCurrentStateTable(RBBackendStorage& storage)
{
    storage::Entry meta;
    meta.set(std::string(ledger::SYS_VALUE));
    co_await storage2::writeOne(
        storage, StateKey{ledger::SYS_TABLES, ledger::SYS_CURRENT_STATE}, std::move(meta));
}

task::Task<void> RBDeployRevertContract(RBBackendStorage& storage, evmc_address const& addr)
{
    using namespace bcos::ledger::account;
    EVMAccount<RBBackendStorage> acc(storage, addr, nodeAddressTableMode());
    if (!co_await acc.exists())
    {
        co_await acc.create();
    }
    bcos::bytes code{0x60, 0x00, 0x60, 0x00, 0xfd};
    auto codeHash = bcos::crypto::keccak256Hash(bcos::bytesConstRef(code.data(), code.size()));
    co_await acc.setCode(std::move(code), std::string{}, codeHash);
}

class RBVersionedFixture : public RBFixture
{
public:
    RBVersionedMultiLayerStorage versionedStorage{checkpointBackend};
};

task::Task<void> RBDriveVersionedChain(RBVersionedFixture& fixture, SchedulerSerialImpl& scheduler,
    EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>& verifier,
    bcos::ledger::Ledger& ledger, RBChain& chain, protocol::BlockNumber count)
{
    scheduler_v1::EvmcForkTimestamps forks;
    forks.londonTime = 0;
    forks.parisTime = 0;
    forks.shanghaiTime = 0;
    using ViewType = RBVersionedMultiLayerStorage::ViewType;
    EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>::StateRootCalculator<ViewType>
        stateRootCalc = [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
        BOOST_THROW_EXCEPTION(
            std::runtime_error{"legacy state-root fold must not run for executor v2"});
    };
    auto decoder = [&chain](bcos::bytes const& raw) -> protocol::Transaction::Ptr {
        return chain.rawToTx.at(raw);
    };

    auto prevEthHeader = chain.genesisHeader;
    for (protocol::BlockNumber number = 1; number <= count; ++number)
    {
        auto const timestamp = 1600000000 + number;
        auto tx = RBMakeWeb3TransferTx(
            chain.sender, chain.recipient, 100, std::to_string(number - 1), 1000000000);
        auto raw = bcostars::protocol::reassembleWeb3RawTransaction(
            tx->extraTransactionBytes(), tx->signatureData());
        chain.rawToTx[raw] = tx;

        auto baseFee = bcos::devp2p::sync::computeNextBaseFee(prevEthHeader);
        chain.gasCost += u256(21000) * baseFee;

        ledger::LedgerConfig prodConfig;
        prodConfig.setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
        prodConfig.setEVMCRevision(EVMC_SHANGHAI);
        prodConfig.setGasLimit({kGasLimit, number});
        prodConfig.setGasPrice({scheduler_v1::u256ToHexString(baseFee), number});
        prodConfig.setDifficulty(0);

        bcostars::protocol::BlockHeaderImpl prodHeader;
        prodHeader.setNumber(number);
        prodHeader.setTimestamp(timestamp * 1000L);
        prodHeader.setVersion(prodConfig.compatibilityVersion());
        prodHeader.setParentInfo({number - 1, bcos::protocol::ethHeaderHash(prevEthHeader)});
        prodHeader.setGasLimit(u256(kGasLimit));
        prodHeader.calculateHash(*fixture.cryptoSuite->hashImpl());

        auto view = fixture.versionedStorage.finalizedView();
        view.newMutable();
        std::vector<protocol::Transaction::Ptr> txs{tx};
        auto receipts = co_await scheduler.executeBlock(
            view, *fixture.executor, prodHeader, txs | ::ranges::views::indirect, prodConfig);
        BOOST_REQUIRE_EQUAL(receipts.size(), 1u);
        auto comp = co_await EthereumBlockVerifier<SchedulerSerialImpl,
            EthereumExecutor>::computeEthereumRoots(receipts, txs | ::ranges::views::indirect,
            std::vector<bcos::bytes>{raw});
        auto stateRoot = co_await EthereumBlockVerifier<SchedulerSerialImpl,
            EthereumExecutor>::computeMptStateRoot(view, prevEthHeader.stateRoot, prodConfig);

        auto ethHeader = RBBaseHeader(
            number, timestamp, bcos::protocol::ethHeaderHash(prevEthHeader), kGasLimit, baseFee);
        ethHeader.stateRoot = stateRoot;
        ethHeader.txsRoot = comp.txsRoot;
        ethHeader.receiptsRoot = comp.receiptsRoot;
        ethHeader.gasUsed = comp.gasUsed;
        ethHeader.logsBloom = comp.logsBloom;

        auto result = co_await verifier.verifyAndCommit(fixture.versionedStorage, ledger, ethHeader,
            prevEthHeader, std::vector<bcos::bytes>{raw}, std::vector<bcos::bytes>{}, forks, 1,
            std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc);
        BOOST_REQUIRE_MESSAGE(result.valid, "block " << number << " invalid: " << result.error);

        chain.headers.push_back(ethHeader);
        chain.hashes[number] = bcos::protocol::ethHeaderHash(ethHeader);
        chain.roots[number] = stateRoot;
        prevEthHeader = ethHeader;
    }
}
}  // namespace

BOOST_FIXTURE_TEST_CASE(versionedStaleReorgRequiresExplicitRollbackThenCommits, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBVersionedStale");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);
        co_await RBSeedCurrentStateTable(backendStorage);

        auto legacyLedgerStorage =
            std::make_shared<bcos::storage::LegacyStorageWrapper<RBBackendStorage>>(backendStorage);
        auto realLedger =
            std::make_shared<bcos::ledger::Ledger>(blockFactory, legacyLedgerStorage, 1000);

        constexpr int64_t c_reorgWindow = 4;
        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory, nullptr, c_reorgWindow);
        co_await RBDriveVersionedChain(*this, scheduler, verifier, *realLedger, chain, 4);

        BOOST_CHECK(versionedStorage.empty());
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(400));

        auto forkHeader = RBEmptyChildHeader(chain.headers[1], kGasLimit);
        scheduler_v1::EvmcForkTimestamps forks;
        forks.londonTime = 0;
        forks.parisTime = 0;
        forks.shanghaiTime = 0;
        using ViewType = RBVersionedMultiLayerStorage::ViewType;
        Verifier::StateRootCalculator<ViewType> stateRootCalc =
            [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
            BOOST_THROW_EXCEPTION(
                std::runtime_error{"legacy state-root fold must not run for executor v2"});
        };
        auto decoder = [&chain](bcos::bytes const& raw) -> protocol::Transaction::Ptr {
            return chain.rawToTx.at(raw);
        };
        BOOST_CHECK_THROW(
            co_await verifier.verifyAndCommit(versionedStorage, *realLedger, forkHeader,
                chain.headers[1], std::vector<bcos::bytes>{}, std::vector<bcos::bytes>{}, forks, 1,
                std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc),
            StaleOrOutOfOrderBlock);
        BOOST_CHECK(versionedStorage.empty());
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(400));

        auto rollback = co_await verifier.rollbackChain(versionedStorage, 2);
        BOOST_CHECK_EQUAL(rollback.oldHead, 4);
        BOOST_CHECK_EQUAL(rollback.newHead, 2);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), chain.hashes[2]);

        auto result = co_await verifier.verifyAndCommit(versionedStorage, *realLedger, forkHeader,
            chain.headers[1], std::vector<bcos::bytes>{}, std::vector<bcos::bytes>{}, forks, 1,
            std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc);
        BOOST_REQUIRE_MESSAGE(result.valid, "fork block invalid: " << result.error);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        BOOST_CHECK(!rowInBackend(backendStorage, ledger::SYS_NUMBER_2_HASH, "4"));
        auto finalizedView = versionedStorage.finalizedView();
        BOOST_CHECK_EQUAL(
            co_await ledger::getCurrentBlockNumber(finalizedView, ledger::fromStorage), 3);
    }());
}

BOOST_FIXTURE_TEST_CASE(versionedRollbackRefusesWhileCandidatesAttached, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBVersionedRefuse");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);
        co_await RBSeedCurrentStateTable(backendStorage);

        auto legacyLedgerStorage =
            std::make_shared<bcos::storage::LegacyStorageWrapper<RBBackendStorage>>(backendStorage);
        auto realLedger =
            std::make_shared<bcos::ledger::Ledger>(blockFactory, legacyLedgerStorage, 1000);

        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory, nullptr, 4);
        co_await RBDriveVersionedChain(*this, scheduler, verifier, *realLedger, chain, 2);

        auto block3 = RBEmptyChildHeader(chain.headers[1], kGasLimit);
        auto const hash3 = bcos::protocol::ethHeaderHash(block3);
        scheduler_v1::EvmcForkTimestamps forks;
        forks.londonTime = 0;
        forks.parisTime = 0;
        forks.shanghaiTime = 0;
        using ViewType = RBVersionedMultiLayerStorage::ViewType;
        Verifier::StateRootCalculator<ViewType> stateRootCalc =
            [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
            BOOST_THROW_EXCEPTION(std::runtime_error{"legacy fold must not run"});
        };
        auto result = co_await verifier.verifyAndCommit(
            versionedStorage, *realLedger, block3, chain.headers[1], std::vector<bcos::bytes>{},
            std::vector<bcos::bytes>{}, forks, 1, std::vector<bcos::bytes>{}, 0,
            [](bcos::bytes const&) -> protocol::Transaction::Ptr { return {}; }, stateRootCalc,
            /*finalize=*/false);
        BOOST_REQUIRE_MESSAGE(result.valid, result.error);
        BOOST_REQUIRE(!versionedStorage.empty());

        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);
        auto viewBefore = versionedStorage.finalizedView();
        auto headBefore = co_await ledger::getCurrentBlockNumber(viewBefore, ledger::fromStorage);
        BOOST_CHECK_EQUAL(headBefore, 2);

        auto discarded = co_await verifier.discardBranch(versionedStorage, hash3);
        BOOST_CHECK_EQUAL(discarded.size(), 1U);
        BOOST_CHECK(versionedStorage.empty());

        auto rollback = co_await verifier.rollbackChain(versionedStorage, 1);
        BOOST_CHECK_EQUAL(rollback.oldHead, 2);
        BOOST_CHECK_EQUAL(rollback.newHead, 1);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), chain.hashes[1]);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(100));
    }());
}

BOOST_FIXTURE_TEST_CASE(realLedgerParentTotalsAcrossPendingEmptyChildVersioned, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBRealLedgerTotals");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupGenesis(*this, chain);

        co_await RBSeedCurrentStateTable(backendStorage);
        co_await RBDeployRevertContract(backendStorage, chain.recipient);

        auto legacyLedgerStorage =
            std::make_shared<bcos::storage::LegacyStorageWrapper<RBBackendStorage>>(backendStorage);
        auto realLedger =
            std::make_shared<bcos::ledger::Ledger>(blockFactory, legacyLedgerStorage, 1000);

        constexpr int64_t c_reorgWindow = 4;
        using Verifier = EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor>;
        Verifier verifier(scheduler, *executor, *blockFactory, nullptr, c_reorgWindow);

        scheduler_v1::EvmcForkTimestamps forks;
        forks.londonTime = 0;
        forks.parisTime = 0;
        forks.shanghaiTime = 0;
        using ViewType = RBVersionedMultiLayerStorage::ViewType;
        Verifier::StateRootCalculator<ViewType> stateRootCalc =
            [](ViewType&, uint32_t) -> task::Task<crypto::HashType> {
            BOOST_THROW_EXCEPTION(
                std::runtime_error{"legacy state-root fold must not run for executor v2"});
        };
        auto decoder = [&chain](bcos::bytes const& raw) -> protocol::Transaction::Ptr {
            return chain.rawToTx.at(raw);
        };

        auto tx = RBMakeWeb3TransferTx(chain.sender, chain.recipient, 100, "0", 1000000000);
        auto raw = bcostars::protocol::reassembleWeb3RawTransaction(
            tx->extraTransactionBytes(), tx->signatureData());
        chain.rawToTx[raw] = tx;
        auto const baseFee1 = bcos::devp2p::sync::computeNextBaseFee(chain.genesisHeader);

        ledger::LedgerConfig prodConfig;
        prodConfig.setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
        prodConfig.setEVMCRevision(EVMC_SHANGHAI);
        prodConfig.setGasLimit({kGasLimit, 1});
        prodConfig.setGasPrice({scheduler_v1::u256ToHexString(baseFee1), 1});
        prodConfig.setDifficulty(0);

        bcostars::protocol::BlockHeaderImpl prodHeader;
        prodHeader.setNumber(1);
        prodHeader.setTimestamp((chain.genesisHeader.timestamp + 1) * 1000L);
        prodHeader.setParentInfo({0, chain.genesisHash});
        prodHeader.setGasLimit(u256(kGasLimit));
        prodHeader.calculateHash(*cryptoSuite->hashImpl());

        auto view = versionedStorage.finalizedView();
        view.newMutable();
        std::vector<protocol::Transaction::Ptr> txs{tx};
        auto receipts = co_await scheduler.executeBlock(
            view, *executor, prodHeader, txs | ::ranges::views::indirect, prodConfig);
        BOOST_REQUIRE_EQUAL(receipts.size(), 1u);
        BOOST_CHECK(receipts[0]->status() != 0);

        auto comp = co_await Verifier::computeEthereumRoots(
            receipts, txs | ::ranges::views::indirect, std::vector<bcos::bytes>{raw});
        auto const stateRoot1 =
            co_await Verifier::computeMptStateRoot(view, chain.genesisHeader.stateRoot, prodConfig);

        auto ethHeader1 = RBBaseHeader(
            1, chain.genesisHeader.timestamp + 1, chain.genesisHash, kGasLimit, baseFee1);
        ethHeader1.stateRoot = stateRoot1;
        ethHeader1.txsRoot = comp.txsRoot;
        ethHeader1.receiptsRoot = comp.receiptsRoot;
        ethHeader1.gasUsed = comp.gasUsed;
        ethHeader1.logsBloom = comp.logsBloom;

        auto result1 = co_await verifier.verifyAndCommit(versionedStorage, *realLedger, ethHeader1,
            chain.genesisHeader, std::vector<bcos::bytes>{raw}, std::vector<bcos::bytes>{}, forks,
            1, std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc, /*finalize=*/false);
        BOOST_REQUIRE_MESSAGE(result1.valid, "block 1 invalid: " << result1.error);

        auto ethHeader2 = RBEmptyChildHeader(ethHeader1, kGasLimit);
        auto const hash2 = bcos::protocol::ethHeaderHash(ethHeader2);
        auto result2 = co_await verifier.verifyAndCommit(versionedStorage, *realLedger, ethHeader2,
            ethHeader1, std::vector<bcos::bytes>{}, std::vector<bcos::bytes>{}, forks, 1,
            std::vector<bcos::bytes>{}, 0, decoder, stateRootCalc, /*finalize=*/false);
        BOOST_REQUIRE_MESSAGE(result2.valid, "block 2 invalid: " << result2.error);

        {
            auto pendingView = versionedStorage.viewAt(hash2);
            BOOST_REQUIRE(pendingView.has_value());
            auto pending = co_await ledger::getTransactionCount(*pendingView, ledger::fromStorage);
            BOOST_CHECK_EQUAL(pending.total, 1);
            BOOST_CHECK_EQUAL(pending.failed, 1);
            BOOST_CHECK_EQUAL(pending.blockNumber, 2);
        }
        {
            auto [total, failed, number] = co_await realLedger->getTotalTransactionCount();
            BOOST_CHECK_EQUAL(total, 0);
            BOOST_CHECK_EQUAL(failed, 0);
            BOOST_CHECK_EQUAL(number, 0);
        }

        auto finalized = co_await verifier.finalizeUpTo(versionedStorage, hash2);
        BOOST_REQUIRE_EQUAL(finalized.finalized.size(), 2U);
        {
            auto [total, failed, number] = co_await realLedger->getTotalTransactionCount();
            BOOST_CHECK_EQUAL(total, 1);
            BOOST_CHECK_EQUAL(failed, 1);
            BOOST_CHECK_EQUAL(number, 2);
        }

        auto rollback = co_await verifier.rollbackChain(versionedStorage, 0);
        BOOST_CHECK_EQUAL(rollback.oldHead, 2);
        BOOST_CHECK_EQUAL(rollback.newHead, 0);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), chain.genesisHash);
        {
            auto [total, failed, number] = co_await realLedger->getTotalTransactionCount();
            BOOST_CHECK_EQUAL(total, 0);
            BOOST_CHECK_EQUAL(failed, 0);
            BOOST_CHECK_EQUAL(number, 0);
        }
    }());
}

BOOST_FIXTURE_TEST_CASE(negativeVersionedRollbackTargetThrowsRollbackRefused, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBNegativeVersioned");
        SchedulerSerialImpl scheduler(ioServicePool);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, -1), RollbackRefused);
        BOOST_CHECK(versionedStorage.empty());
    }());
}


namespace
{
task::Task<std::shared_ptr<bcos::ledger::Ledger>> RBSetupTwoVersionedBlocks(
    RBVersionedFixture& fixture, SchedulerSerialImpl& scheduler, RBChain& chain)
{
    co_await RBSetupGenesis(fixture, chain);
    co_await RBSeedCurrentStateTable(fixture.backendStorage);
    auto legacyLedgerStorage =
        std::make_shared<bcos::storage::LegacyStorageWrapper<RBBackendStorage>>(
            fixture.backendStorage);
    auto realLedger =
        std::make_shared<bcos::ledger::Ledger>(fixture.blockFactory, legacyLedgerStorage, 1000);
    EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
        scheduler, *fixture.executor, *fixture.blockFactory, nullptr, 4);
    co_await RBDriveVersionedChain(fixture, scheduler, verifier, *realLedger, chain, 2);
    co_return realLedger;
}
}  // namespace

BOOST_FIXTURE_TEST_CASE(versionedRollbackRefusesMissingReverseHashMapping, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBMissRevHash");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);

        auto const genBefore = versionedStorage.generation();
        auto const tipBefore = versionedStorage.finalizedTip();
        task::syncWait(storage2::removeOne(
            backendStorage, StateKey{ledger::SYS_HASH_2_NUMBER,
                                bcos::concepts::bytebuffer::toView(chain.hashes[1])}));

        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);
        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), chain.hashes[2]);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        auto view = versionedStorage.finalizedView();
        BOOST_CHECK_EQUAL(co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage), 2);
    }());
}

BOOST_FIXTURE_TEST_CASE(versionedRollbackRefusesStaleForwardHashMapping, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBStaleFwdHash");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);

        // Corrupt forward number->hash at height 1 to point to block 2's hash (a later block).
        storage::Entry badForward;
        badForward.set(chain.hashes[2].asBytes());
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_NUMBER_2_HASH, std::string("1")}, std::move(badForward)));

        auto const genBefore = versionedStorage.generation();
        auto const tipBefore = versionedStorage.finalizedTip();
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);
        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        BOOST_CHECK(co_await storage2::existsOne(
            backendStorage, StateKey{ledger::SYS_HASH_2_NUMBER,
                                bcos::concepts::bytebuffer::toView(chain.hashes[2])}));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
    }());
}


BOOST_FIXTURE_TEST_CASE(versionedRollbackCleanupKeepsTargetReverse, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBCleanTgtMap");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);

        // Keep target mappings 1 -> H1 and H1 -> 1 correct, but make stale forward row 2 -> H1.
        storage::Entry staleForward;
        staleForward.set(chain.hashes[1].asBytes());
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_NUMBER_2_HASH, std::string("2")}, std::move(staleForward)));

        auto const genBefore = versionedStorage.generation();
        auto const tipBefore = versionedStorage.finalizedTip();
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);
        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        // Target reverse mapping H1 -> 1 survived untouched, head and journals unchanged.
        BOOST_CHECK(task::syncWait(storage2::readOne(
            backendStorage, StateKey{ledger::SYS_HASH_2_NUMBER,
                                bcos::concepts::bytebuffer::toView(chain.hashes[1])})));
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        auto view = versionedStorage.finalizedView();
        BOOST_CHECK_EQUAL(co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage), 2);
    }());
}


BOOST_FIXTURE_TEST_CASE(versionedRollbackValidatesRetainedTargetHeader, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBTargetHeader");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);
        auto const genBefore = versionedStorage.generation();
        auto const tipBefore = versionedStorage.finalizedTip();

        task::syncWait(storage2::removeOne(
            backendStorage, StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::string("1")}));
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);
        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));

        auto alternate = chain.headers.front();
        ++alternate.timestamp;
        co_await RBWriteHeaderRow(backendStorage, *blockFactory, alternate);
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);
        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        auto view = versionedStorage.finalizedView();
        BOOST_CHECK_EQUAL(co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage), 2);
    }());
}

BOOST_FIXTURE_TEST_CASE(versionedRollbackRejectsAlternateForkTarget, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBAltForkTgt");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);

        auto alternateHeader = chain.headers.front();
        ++alternateHeader.timestamp;
        auto const alternateHash = bcos::protocol::ethHeaderHash(alternateHeader);
        co_await RBWriteHeaderRow(backendStorage, *blockFactory, alternateHeader);
        co_await RBWriteBlockHash(backendStorage, 1, alternateHash);

        auto const genBefore = versionedStorage.generation();
        auto const tipBefore = versionedStorage.finalizedTip();
        try
        {
            co_await verifier.rollbackChain(versionedStorage, 1);
            BOOST_FAIL("alternate-fork rollback unexpectedly succeeded");
        }
        catch (RollbackRefused const& e)
        {
            std::string const message = e.what();
            BOOST_CHECK(message.find("first removed header") != std::string::npos);
        }
        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        auto view = versionedStorage.finalizedView();
        BOOST_CHECK_EQUAL(co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage), 2);
        BOOST_CHECK(task::syncWait(storage2::existsOne(
            backendStorage, StateKey{ledger::SYS_NUMBER_2_HASH, std::string("2")})));
    }());
}


BOOST_FIXTURE_TEST_CASE(versionedBootstrapRejectsAlternatePersistedTip, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBAltTipHeader");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);

        auto alternate = chain.hashes[1];
        alternate[0] ^= 0x01;
        storage::Entry alternateHash;
        alternateHash.set(alternate.asBytes());
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_NUMBER_2_HASH, std::string("2")}, std::move(alternateHash)));
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_HASH_2_NUMBER, bcos::concepts::bytebuffer::toView(alternate)},
            storage::Entry{"2"}));

        RBVersionedMultiLayerStorage freshTree{checkpointBackend};
        auto preSnap = freshTree.finalizedViewSnapshot();
        BOOST_REQUIRE(preSnap.has_value());
        auto rejected = task::syncWait(
            scheduler_v1::viewAtParentSnapshot(freshTree, *blockFactory, alternate, 2));
        BOOST_CHECK(!rejected.has_value());
        auto postSnap = freshTree.finalizedViewSnapshot();
        BOOST_REQUIRE(postSnap.has_value());
        BOOST_CHECK(!postSnap->rootInitialized);
        BOOST_CHECK_EQUAL(postSnap->generation, preSnap->generation);

        co_await RBWriteBlockHash(backendStorage, 2, chain.hashes[2]);
        auto accepted = task::syncWait(
            scheduler_v1::viewAtParentSnapshot(freshTree, *blockFactory, chain.hashes[2], 2));
        BOOST_REQUIRE(accepted.has_value());
        BOOST_CHECK(accepted->rootInitialized);
        BOOST_CHECK(accepted->root == chain.hashes[2]);
    }());
}

BOOST_FIXTURE_TEST_CASE(versionedSuccessorRejectsEveryNumberKeyedRow, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBSuccessorRows");
        SchedulerSerialImpl scheduler(ioServicePool);
        for (auto table : kRollbackNumberKeyedTables)
        {
            RBVersionedFixture fixture;
            RBChain chain;
            co_await RBSetupTwoVersionedBlocks(fixture, scheduler, chain);
            EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(scheduler,
                *fixture.executor, *fixture.blockFactory,
                std::make_shared<ledger::mpt::NoopCommitObserver>(), 4);
            co_await RBWriteCurrentNumber(fixture.backendStorage, 1);
            task::syncWait(storage2::removeOne(
                fixture.backendStorage, StateKey{ledger::SYS_NUMBER_2_HASH, std::string("2")}));
            task::syncWait(storage2::removeOne(fixture.backendStorage,
                StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::string("2")}));
            task::syncWait(storage2::removeOne(
                fixture.backendStorage, StateKey{ledger::SYS_ROLLBACK_JOURNAL, std::string("2")}));
            co_await storage2::writeOne(fixture.backendStorage, StateKey{table, std::string("2")},
                storage::Entry{"surviving"});

            RBVersionedMultiLayerStorage freshTree{fixture.checkpointBackend};
            auto preSnap = freshTree.finalizedViewSnapshot();
            BOOST_REQUIRE(preSnap.has_value());
            BOOST_CHECK_THROW(co_await verifier.rollbackChain(freshTree, 0), RollbackRefused);
            auto postSnap = freshTree.finalizedViewSnapshot();
            BOOST_REQUIRE(postSnap.has_value());
            BOOST_CHECK(!postSnap->rootInitialized);
            BOOST_CHECK_EQUAL(postSnap->generation, preSnap->generation);
            auto parent = task::syncWait(scheduler_v1::viewAtParentSnapshot(
                freshTree, *fixture.blockFactory, chain.hashes[1], 1));
            BOOST_CHECK(!parent.has_value());
            postSnap = freshTree.finalizedViewSnapshot();
            BOOST_REQUIRE(postSnap.has_value());
            BOOST_CHECK(!postSnap->rootInitialized);
            BOOST_CHECK_EQUAL(postSnap->generation, preSnap->generation);
            BOOST_CHECK_EQUAL(
                co_await RBReadBalance(fixture.backendStorage, chain.recipient), u256(200));
            BOOST_CHECK(rowInBackend(fixture.backendStorage, table, "2"));
            auto view = freshTree.finalizedView();
            BOOST_CHECK_EQUAL(co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage), 1);
        }
    }());
}

BOOST_FIXTURE_TEST_CASE(versionedRollbackRejectsStaleHeadHeightRow, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBStaleHeadRow");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);

        // Keep tree finalized root at H2, set only SYS_KEY_CURRENT_NUMBER to 1.
        storage::Entry staleNumber("1");
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER},
            std::move(staleNumber)));

        auto const genBefore = versionedStorage.generation();
        auto const tipBefore = versionedStorage.finalizedTip();
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 0), RollbackRefused);
        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        BOOST_CHECK(task::syncWait(storage2::existsOne(
            backendStorage, StateKey{ledger::SYS_NUMBER_2_HASH, std::string("2")})));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));

        RBVersionedMultiLayerStorage staleFreshTree{checkpointBackend};
        auto stalePreSnap = staleFreshTree.finalizedViewSnapshot();
        BOOST_REQUIRE(stalePreSnap.has_value());
        BOOST_CHECK(!stalePreSnap->rootInitialized);
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(staleFreshTree, 0), RollbackRefused);
        auto stalePostSnap = staleFreshTree.finalizedViewSnapshot();
        BOOST_REQUIRE(stalePostSnap.has_value());
        BOOST_CHECK(!stalePostSnap->rootInitialized);
        BOOST_CHECK_EQUAL(stalePostSnap->generation, stalePreSnap->generation);
        auto staleView = staleFreshTree.finalizedView();
        BOOST_CHECK_EQUAL(
            co_await ledger::getCurrentBlockNumber(staleView, ledger::fromStorage), 1);
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));

        task::syncWait(storage2::removeOne(
            backendStorage, StateKey{ledger::SYS_NUMBER_2_HASH, std::string("2")}));
        RBVersionedMultiLayerStorage missingForwardTree{checkpointBackend};
        auto missingPreSnap = missingForwardTree.finalizedViewSnapshot();
        BOOST_REQUIRE(missingPreSnap.has_value());
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(missingForwardTree, 0), RollbackRefused);
        auto missingPostSnap = missingForwardTree.finalizedViewSnapshot();
        BOOST_REQUIRE(missingPostSnap.has_value());
        BOOST_CHECK(!missingPostSnap->rootInitialized);
        BOOST_CHECK_EQUAL(missingPostSnap->generation, missingPreSnap->generation);
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        co_await RBWriteBlockHash(backendStorage, 2, chain.hashes[2]);

        // Restore backend current_number to real committed head 2, then roll back on a
        // fresh uninitialized tree (restart-before-bootstrap case).
        storage::Entry restoredHead("2");
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER},
            std::move(restoredHead)));
        RBVersionedMultiLayerStorage freshTree{checkpointBackend};
        auto preSnap = freshTree.finalizedViewSnapshot();
        BOOST_REQUIRE(preSnap.has_value());
        BOOST_CHECK(!preSnap->rootInitialized);
        auto rollback = co_await verifier.rollbackChain(freshTree, 1);
        BOOST_CHECK_EQUAL(rollback.oldHead, 2);
        BOOST_CHECK_EQUAL(rollback.newHead, 1);
        BOOST_CHECK_EQUAL(freshTree.finalizedTip(), chain.hashes[1]);
    }());
}

BOOST_FIXTURE_TEST_CASE(versionedRollbackRefusesBadReverseRows, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBBadRevNum");
        SchedulerSerialImpl scheduler(ioServicePool);
        RBChain chain;
        co_await RBSetupTwoVersionedBlocks(*this, scheduler, chain);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 4);

        auto writeReverse = [&](bcos::h256 const& hash, std::string value) -> task::Task<void> {
            co_await storage2::writeOne(backendStorage,
                StateKey{ledger::SYS_HASH_2_NUMBER, bcos::concepts::bytebuffer::toView(hash)},
                storage::Entry{std::move(value)});
        };
        auto const genBefore = versionedStorage.generation();
        auto const tipBefore = versionedStorage.finalizedTip();

        // Malformed nonnumeric target reverse row -> RollbackRefused, nothing changed.
        task::syncWait(writeReverse(chain.hashes[1], "not-a-number"));
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);

        // Restore target row, then malformed out-of-range cleanup row -> also RollbackRefused.
        task::syncWait(writeReverse(chain.hashes[1], "1"));
        task::syncWait(writeReverse(chain.hashes[2], "999999999999999999999999999999"));
        BOOST_CHECK_THROW(co_await verifier.rollbackChain(versionedStorage, 1), RollbackRefused);

        BOOST_CHECK_EQUAL(versionedStorage.generation(), genBefore);
        BOOST_CHECK_EQUAL(versionedStorage.finalizedTip(), tipBefore);
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "1"));
        BOOST_CHECK(rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, "2"));
        BOOST_CHECK_EQUAL(co_await RBReadBalance(backendStorage, chain.recipient), u256(200));
        BOOST_CHECK(task::syncWait(storage2::existsOne(
            backendStorage, StateKey{ledger::SYS_HASH_2_NUMBER,
                                bcos::concepts::bytebuffer::toView(chain.hashes[2])})));
    }());
}

BOOST_FIXTURE_TEST_CASE(versionedRollbackMaxHeightRefusesMissingJournal, RBVersionedFixture)
{
    task::syncWait([&, this]() -> task::Task<void> {
        auto ioServicePool = std::make_shared<bcos::IOServicePool>(1, "testRBMaxHeight");
        SchedulerSerialImpl scheduler(ioServicePool);
        EthereumBlockVerifier<SchedulerSerialImpl, EthereumExecutor> verifier(
            scheduler, *executor, *blockFactory, nullptr, 1);
        constexpr auto kMax = std::numeric_limits<protocol::BlockNumber>::max();

        auto parent = RBBaseHeader(kMax - 1, 1600000000, bcos::h256(1), kGasLimit, RBBaseFee);
        auto const parentHash = bcos::protocol::ethHeaderHash(parent);
        auto head = RBBaseHeader(kMax, 1600000001, parentHash, kGasLimit, RBBaseFee);
        auto const headHash = bcos::protocol::ethHeaderHash(head);
        co_await RBWriteBlockHash(backendStorage, kMax - 1, parentHash);
        co_await RBWriteBlockHash(backendStorage, kMax, headHash);
        co_await RBWriteCurrentNumber(backendStorage, kMax);
        co_await RBWriteHeaderRow(backendStorage, *blockFactory, parent);
        co_await RBWriteHeaderRow(backendStorage, *blockFactory, head);

        RBVersionedMultiLayerStorage freshTree{checkpointBackend};
        auto preSnap = freshTree.finalizedViewSnapshot();
        BOOST_REQUIRE(preSnap.has_value());
        try
        {
            co_await verifier.rollbackChain(freshTree, kMax - 1);
            BOOST_FAIL("maximum-height rollback unexpectedly succeeded");
        }
        catch (RollbackRefused const& e)
        {
            std::string const message = e.what();
            BOOST_CHECK(message.find("rollback journal missing for block " +
                                     std::to_string(kMax)) != std::string::npos);
        }
        auto postSnap = freshTree.finalizedViewSnapshot();
        BOOST_REQUIRE(postSnap.has_value());
        BOOST_CHECK(!postSnap->rootInitialized);
        BOOST_CHECK_EQUAL(postSnap->generation, preSnap->generation);
        auto view = freshTree.finalizedView();
        BOOST_CHECK_EQUAL(co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage), kMax);
        BOOST_CHECK(task::syncWait(storage2::existsOne(
            backendStorage, StateKey{ledger::SYS_NUMBER_2_HASH, std::to_string(kMax)})));
        BOOST_CHECK(
            !rowInBackend(backendStorage, ledger::SYS_ROLLBACK_JOURNAL, std::to_string(kMax)));
    }());
}

BOOST_AUTO_TEST_SUITE_END()
