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
 * @file TestMPTSchedulerWiring.cpp
 * @brief End-to-end wiring tests for the execute-time MPT build in BaselineScheduler with
 *        trie nodes as ordinary "/mpt/" state rows on the execute view: scenario-A activation
 *        transition, pipeline node visibility through the view's immutable layer chain (with
 *        a negative control), commit atomicity, CommitObserver timing, parent-root resolution
 *        via the parent block's header (finishExecute publishes every non-genesis MPT block's
 *        executed header into its layer, so pipeline and restart share one getBlockData arm;
 *        with a fail-loud missing-header negative and the XOR-block / genesis exclusions),
 *        the stray-"/mpt/"-row guard, and the no-XOR-fallback policy.
 */

#include "SharedBaselineSchedulerMock.h"
#include "TrivialCheckpointStorage.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/storage/Entry.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/txpool/TxPoolInterface.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-ledger/mpt/CommitObserver.h"
#include "bcos-ledger/mpt/Errors.h"
#include "bcos-ledger/mpt/MPTBuilder.h"
#include "bcos-ledger/mpt/NodeStorageCodec.h"
#include "bcos-ledger/mpt/StorageValueCodec.h"
#include "bcos-storage/KeyPrefixes.h"
#include "bcos-tars-protocol/protocol/BlockFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockHeaderFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockImpl.h"
#include "bcos-tars-protocol/protocol/TransactionFactoryImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptFactoryImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptImpl.h"
#include "bcos-task/Immediate.h"
#include "bcos-transaction-scheduler/BaselineSchedulerMPTHelpers.h"
#include "bcos-transaction-scheduler/MPTNodeStorage.h"
#include <boost/test/unit_test.hpp>
#include <fakeit.hpp>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "bcos-protocol/TransactionSubmitResultFactoryImpl.h"

// Everything in an anonymous namespace (unity-build friendly). The storage stack and the
// mock executor / scheduler / getLedgerConfig stub are the SHARED test mocks
// (SharedBaselineSchedulerMock.h): one BaselineScheduler specialization serves all the
// scheduler tests, so the whole-suite instantiation happens once in
// SharedBaselineSchedulerInst.cpp instead of once per TU. The MW aliases below just keep
// this file's existing names pointing at the shared types.
namespace
{
using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace bcos::scheduler_v1;

using MWMutableStorage = bcos::test::sharedmock::SharedMutableStorage;
// The backend is behaviourally a stock flat MemoryStorage: with trie nodes as ordinary
// "/mpt/" StateKey rows there is nothing MPT-specific left for a backend to implement.
using MWBackendStorage = bcos::test::sharedmock::SharedBackendStorage;
using MWCheckpointBackend = bcos::test::sharedmock::SharedCheckpointBackend;
using MWMultiLayerStorage = bcos::test::sharedmock::SharedMultiLayerStorage;

/// Read one trie-node row from the backend under its ordinary StateKey.
std::optional<bcos::bytes> backendNode(MWBackendStorage& backend, h256 const& hash)
{
    auto entry = task::syncWait(storage2::readOne(backend, storage2::mptNodeStateKey(hash)));
    if (!entry)
    {
        return std::nullopt;
    }
    auto raw = entry->get();
    return ledger::mpt::decodeStoredNode(raw).rlp;
}

/// Count the backend rows living in the "/mpt/" table (committed trie nodes).
size_t backendNodeCount(MWBackendStorage& backend)
{
    return task::syncWait([&]() -> task::Task<size_t> {
        size_t count = 0;
        auto iterator = co_await storage2::range(backend);
        while (auto keyValue = co_await iterator.next())
        {
            auto&& [key, value] = *keyValue;
            if (StateKeyView{key}.m_table == storage2::kMPTTable)
            {
                ++count;
            }
        }
        co_return count;
    }());
}

/// One flat-state row operation the mock scheduler performs for a block.
/// value == nullopt means storage-level logical deletion (the removeSome path).
using MWRowOp = bcos::test::sharedmock::SharedMockScheduler::RowOp;

/// Scheduler impl that replays a per-block write plan through the storage argument
/// BaselineScheduler hands it — the production write path (view mutable layer).
/// The Features / executor_version the shared getLedgerConfig stub hands to every execute —
/// set per test.
auto& g_mwFeatures = bcos::test::sharedmock::g_stubFeatures;
auto& g_mwExecutorVersion = bcos::test::sharedmock::g_stubExecutorVersion;

task::Task<std::vector<protocol::Transaction::ConstPtr>> emptyTxsTaskMW()
{
    co_return std::vector<protocol::Transaction::ConstPtr>{};
}
task::Task<ledger::SystemConfigs> emptySystemConfigsTaskMW()
{
    co_return ledger::SystemConfigs{};
}
task::Task<ledger::Features> emptyFeaturesTaskMW()
{
    co_return ledger::Features{};
}

/// Probe observer: records the callback's view of the world at onCommit time, including
/// whether every delta node was already readable from the backend under its ordinary
/// "/mpt/" StateKey (the timing contract).
struct MWProbeObserver : public bcos::ledger::mpt::CommitObserver
{
    struct Record
    {
        protocol::BlockNumber blockNumber{};
        h256 stateRoot;
        size_t newNodeCount{};
        bool allNodesInBackendAtCallback{};
        bcos::ledger::mpt::MPTDeltaLayer delta;  // copy for post-hoc assertions
    };
    MWBackendStorage* m_backend{};
    std::vector<Record> m_records;

    void onCommit(
        protocol::BlockNumber blockNumber, bcos::ledger::mpt::MPTDeltaLayer const& delta) override
    {
        bool allVisible = true;
        for (auto const& [hash, rlp] : delta.newNodes)
        {
            auto stored = backendNode(*m_backend, hash);
            if (!stored || *stored != rlp)
            {
                allVisible = false;
                break;
            }
        }
        m_records.push_back({.blockNumber = blockNumber,
            .stateRoot = delta.stateRoot,
            .newNodeCount = delta.newNodes.size(),
            .allNodesInBackendAtCallback = allVisible,
            .delta = delta});
    }
};

class MPTWiringFixture
{
public:
    MPTWiringFixture()
      : checkpointBackend(backendStorage),
        cryptoSuite(std::make_shared<crypto::CryptoSuite>(
            std::make_shared<crypto::Keccak256>(), nullptr, nullptr)),
        blockHeaderFactory(
            std::make_shared<bcostars::protocol::BlockHeaderFactoryImpl>(cryptoSuite)),
        transactionFactory(
            std::make_shared<bcostars::protocol::TransactionFactoryImpl>(cryptoSuite)),
        receiptFactory(
            std::make_shared<bcostars::protocol::TransactionReceiptFactoryImpl>(cryptoSuite)),
        blockFactory(std::make_shared<bcostars::protocol::BlockFactoryImpl>(
            cryptoSuite, blockHeaderFactory, transactionFactory, receiptFactory)),
        transactionSubmitResultFactory(
            std::make_shared<protocol::TransactionSubmitResultFactoryImpl>()),
        multiLayerStorage(checkpointBackend),
        baselineScheduler(multiLayerStorage, mockScheduler, mockExecutor, *blockFactory,
            mockLedger.get(), mockTxPool.get(), *transactionSubmitResultFactory, *hashImpl)
    {
        g_mwFeatures = ledger::Features{};
        g_mwExecutorVersion = 0;
        mockScheduler.m_plan = &plan;

        observer = std::make_shared<MWProbeObserver>();
        observer->m_backend = &backendStorage;
        baselineScheduler.setMPTCommitObserver(observer);

        fakeit::When(Method(mockLedger, prewriteBlock))
            .AlwaysDo([](storage::StorageInterface::Ptr, protocol::ConstTransactionsPtr,
                          protocol::Block::ConstPtr, bool, std::optional<bcos::crypto::HashType>,
                          bool) -> task::Task<std::string> { co_return std::string{}; });
        using HashView =
            ::ranges::any_view<h256, ::ranges::category::mask | ::ranges::category::sized>;
        fakeit::When(Method(mockTxPool, getTransactions)).AlwaysDo([](HashView) {
            return emptyTxsTaskMW();
        });
        fakeit::When(Method(mockLedger, getBlockNumber))
            .AlwaysDo([]() -> task::Task<protocol::BlockNumber> { co_return -1; });
        fakeit::When(Method(mockLedger, getNodeListByType))
            .AlwaysDo([](std::string_view) -> task::Task<consensus::ConsensusNodeList> {
                co_return consensus::ConsensusNodeList{};
            });
        fakeit::When(Method(mockLedger, getBlockDataByNumber))
            .AlwaysDo([](protocol::BlockNumber, int32_t) -> task::Task<protocol::Block::Ptr> {
                co_return nullptr;
            });
        fakeit::When(Method(mockLedger, getBlockHashByNumber))
            .AlwaysDo([](protocol::BlockNumber) -> task::Task<crypto::HashType> {
                co_return crypto::HashType{};
            });
        fakeit::When(Method(mockLedger, fetchAllSystemConfigs)).AlwaysDo([](protocol::BlockNumber) {
            return emptySystemConfigsTaskMW();
        });
        fakeit::When(Method(mockLedger, fetchAllFeatures)).AlwaysDo([](protocol::BlockNumber) {
            return emptyFeaturesTaskMW();
        });

        baselineScheduler.registerBlockNumberNotifier([](protocol::BlockNumber) {});
        baselineScheduler.registerTransactionNotifier(
            [](protocol::BlockNumber, protocol::TransactionSubmitResultsPtr,
                std::function<void(Error::Ptr)> callback) { callback(nullptr); });
    }

    static void useScenarioA(protocol::BlockNumber activationBlock)
    {
        ledger::Features features;
        features.set(ledger::Features::Flag::feature_mpt_state_root);
        features.setActivationBlock(
            ledger::Features::Flag::feature_mpt_state_root, activationBlock);
        g_mwFeatures = features;
        g_mwExecutorVersion = 0;  // scenario A lives on the legacy lane
    }
    static void useScenarioB()
    {
        // Scenario B is the Ethereum lane (executor_version >= 2): MPT from genesis on,
        // no feature flag involved.
        g_mwFeatures = ledger::Features{};
        g_mwExecutorVersion = bcos::ledger::ETHEREUM_EXECUTOR_VERSION;
    }

    std::tuple<Error::Ptr, protocol::BlockHeader::Ptr> executeBlockRaw(protocol::BlockNumber number)
    {
        auto block = std::make_shared<bcostars::protocol::BlockImpl>();
        auto blockHeader = block->blockHeader();
        blockHeader->setNumber(number);
        blockHeader->setVersion(blockVersion);
        blockHeader->calculateHash(*hashImpl);
        // Ethereum-lane blocks must carry an EIP-2718 transaction: finishExecute commits the
        // txsRoot over the wire bytes (calculateEthereumTransactionRoot), which throws on a
        // FISCO-shaped payload. The legacy lane keeps the plain filler transaction.
        if (g_mwExecutorVersion >= bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
        {
            block->appendTransaction(
                bcos::test::sharedmock::makeWeb3FillerTx(static_cast<uint64_t>(number), *hashImpl));
        }
        else
        {
            bcos::bytes input;
            block->appendTransaction(transactionFactory->createTransaction(
                0, "to", input, std::to_string(number), 100, "chain", "group", 0));
        }

        Error::Ptr execError;
        protocol::BlockHeader::Ptr executedHeader;
        baselineScheduler.executeBlock(
            block, false, [&](Error::Ptr error, protocol::BlockHeader::Ptr header, bool) {
                execError = std::move(error);
                executedHeader = std::move(header);
            });
        return {std::move(execError), std::move(executedHeader)};
    }

    protocol::BlockHeader::Ptr executeOneBlock(protocol::BlockNumber number)
    {
        auto [error, header] = executeBlockRaw(number);
        BOOST_REQUIRE_MESSAGE(
            !error, "executeBlock failed: " + (error ? error->errorMessage() : ""));
        BOOST_REQUIRE(header);
        return header;
    }

    void commitOneBlock(protocol::BlockHeader::Ptr const& header)
    {
        Error::Ptr commitError;
        baselineScheduler.commitBlock(header,
            [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { commitError = std::move(error); });
        BOOST_REQUIRE_MESSAGE(!commitError,
            "commitBlock failed: " + (commitError ? commitError->errorMessage() : ""));
        // Production persists the consensus-SIGNED header via prewriteBlockToBuffer,
        // overwriting the execute-time header row the block's layer already merged; the
        // ledger mock here only invokes the callback, so mirror that overwrite.
        writeHeaderToBackend(header);
    }

    /// The SYS_NUMBER_2_BLOCK_HEADER row for @p number as seen through a view forked NOW —
    /// i.e. including the pending (executed, not yet committed) layers.
    std::optional<storage::Entry> headerRowInView(protocol::BlockNumber number)
    {
        auto view = multiLayerStorage.fork();
        view.newMutable();
        return task::syncWait(storage2::readOne(
            view, StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(number)}));
    }

    void writeHeaderToBackend(protocol::BlockHeader::Ptr const& header)
    {
        bcos::bytes headerBuffer;
        header->encode(headerBuffer);
        storage::Entry entry;
        entry.set(std::move(headerBuffer));
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(header->number())},
            std::move(entry)));
    }


    protocol::BlockHeader::Ptr makeExecutedShapeHeader(protocol::BlockNumber number, h256 stateRoot)
    {
        auto header = blockHeaderFactory->createBlockHeader();
        header->setNumber(number);
        header->setVersion(blockVersion);
        header->setStateRoot(stateRoot);
        header->calculateHash(*hashImpl);
        return header;
    }

    // --- oracles -----------------------------------------------------------

    /// Legacy XOR oracle over a block's row plan (same per-entry hash call shape as
    /// calculateStateRoot).
    h256 xorOracle(std::vector<MWRowOp> const& rows) const
    {
        const std::optional<ledger::Features> features{g_mwFeatures};
        h256 expected;
        for (auto const& row : rows)
        {
            BOOST_REQUIRE(row.value);
            storage::Entry entry;
            entry.set(*row.value);
            expected ^= entry.hash(row.table, row.key, *hashImpl, blockVersion, features);
        }
        return expected;
    }

    /// Independent MPT oracle: commitTrie (bcos-ledger's stateless trie build) over explicitly
    /// constructed account leaves, from the empty root. Tries are history-independent, so the
    /// expected root of any block equals one from-scratch build over the expected FINAL state
    /// of every account the MPT has absorbed so far.
    static h256 mptOracle(std::map<Address, bcos::ledger::mpt::Account> const& accounts)
    {
        namespace mpt = bcos::ledger::mpt;
        std::map<h256, std::optional<bcos::bytes>> accountChanges;
        for (auto const& [address, account] : accounts)
        {
            accountChanges[mpt::accountKeyHash(address)] = account.encode();
        }
        memory_storage::MemoryStorage<h256, bcos::bytes, memory_storage::ORDERED> scratch;
        auto merged =
            task::syncWait(mpt::commitTrie(scratch, mpt::emptyRootHash(), accountChanges));
        return merged.root;
    }

    static h256 storageTrieOracle(std::map<h256, bcos::bytes> const& slots)  // slot -> 32-byte raw
                                                                             // value
    {
        namespace mpt = bcos::ledger::mpt;
        std::map<h256, std::optional<bcos::bytes>> changes;
        for (auto const& [slot, rawValue] : slots)
        {
            changes[mpt::slotKeyHash(slot)] =
                mpt::encodeStorageValue(bytesConstRef(rawValue.data(), rawValue.size()));
        }
        memory_storage::MemoryStorage<h256, bcos::bytes, memory_storage::ORDERED> scratch;
        auto merged = task::syncWait(mpt::commitTrie(scratch, mpt::emptyRootHash(), changes));
        return merged.root;
    }

    static Address makeAddress(uint8_t firstByte)
    {
        Address address{};
        address.data()[0] = firstByte;
        return address;
    }

    static constexpr uint32_t blockVersion = 200;

    MWBackendStorage backendStorage;
    MWCheckpointBackend checkpointBackend;
    crypto::CryptoSuite::Ptr cryptoSuite;
    std::shared_ptr<bcostars::protocol::BlockHeaderFactoryImpl> blockHeaderFactory;
    std::shared_ptr<bcostars::protocol::TransactionFactoryImpl> transactionFactory;
    std::shared_ptr<bcostars::protocol::TransactionReceiptFactoryImpl> receiptFactory;
    std::shared_ptr<bcostars::protocol::BlockFactoryImpl> blockFactory;
    std::shared_ptr<protocol::TransactionSubmitResultFactoryImpl> transactionSubmitResultFactory;

    crypto::Hash::Ptr hashImpl = std::make_shared<crypto::Keccak256>();

    std::map<protocol::BlockNumber, std::vector<MWRowOp>> plan;
    bcos::test::sharedmock::SharedMockScheduler mockScheduler;
    fakeit::Mock<ledger::LedgerInterface> mockLedger;
    fakeit::Mock<txpool::TxPoolInterface> mockTxPool;
    MWMultiLayerStorage multiLayerStorage;
    bcos::test::sharedmock::SharedMockExecutor mockExecutor;
    std::shared_ptr<MWProbeObserver> observer;
    // Resets the shared g_stubFeatures / g_stubExecutorVersion at fixture teardown
    // (SharedBaselineSchedulerMock.h).
    bcos::test::sharedmock::ScopedStubFeatures m_featuresGuard;
    bcos::test::sharedmock::SharedBaselineScheduler baselineScheduler;
};

BOOST_FIXTURE_TEST_SUITE(TestMPTSchedulerWiring, MPTWiringFixture)

// (a) Scenario-A transition: with feature_mpt_state_root activated at block 500, block 500
// itself still commits the legacy XOR root (strictly-greater boundary), block 501 commits an
// MPT root pinned against the commitTrie oracle, and block 502 — whose parent root resolves
// via block 501's committed header in the backend (the restart path) — extends the trie
// incrementally, including a storage-slot write that exercises the two-level trie build.
BOOST_AUTO_TEST_CASE(scenarioATransition)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioA(500);

    auto const addressA = makeAddress(0xAA);
    auto const addressB = makeAddress(0xBB);
    auto const tableA = bcos::ledger::account::hexAccountTableName(addressA);
    auto const tableB = bcos::ledger::account::hexAccountTableName(addressB);

    // Block 500 (activation block, XOR): A gets balance + nonce.
    plan[500] = {{tableA, "balance", "1000000"}, {tableA, "nonce", "1"}};
    // Block 501 (first MPT block): B first-touch, balance + nonce.
    plan[501] = {{tableB, "balance", "7"}, {tableB, "nonce", "3"}};
    // Block 502: A first-touch in the MPT — balance overwritten, nonce inherited from the
    // FLAT state (written back in the XOR era), plus one storage slot.
    h256 slot{};
    slot.data()[31] = 0x01;
    std::string slotValueRaw(32, '\0');
    slotValueRaw[31] = 0x2A;
    plan[502] = {{tableA, "balance", "42"},
        {tableA, std::string(reinterpret_cast<char const*>(slot.data()), h256::SIZE),
            slotValueRaw}};

    // --- block 500: XOR root, no MPT delta, observer silent.
    auto header500 = executeOneBlock(500);
    BOOST_CHECK_NE(header500->stateRoot(), h256{});
    BOOST_CHECK_EQUAL(header500->stateRoot(), xorOracle(plan[500]));
    commitOneBlock(header500);
    BOOST_CHECK_EQUAL(backendNodeCount(backendStorage), 0);
    BOOST_CHECK(observer->m_records.empty());

    // --- block 501: MPT root over {B}.
    auto header501 = executeOneBlock(501);
    mpt::Account accountB;
    accountB.balance = 7;
    accountB.nonce = 3;
    BOOST_CHECK_EQUAL(header501->stateRoot(), mptOracle({{addressB, accountB}}));
    commitOneBlock(header501);
    BOOST_CHECK_GT(backendNodeCount(backendStorage), 0);

    // --- block 502: parent root read from block 501's committed header in the backend
    // (no pending layer can serve it after the commit), trie extended to {A, B}.
    auto header502 = executeOneBlock(502);
    mpt::Account accountA;
    accountA.balance = 42;
    accountA.nonce = 1;  // from the flat rows block 500 wrote — first-touch metadata read
    accountA.storageRoot =
        storageTrieOracle({{slot, bcos::bytes(slotValueRaw.begin(), slotValueRaw.end())}});
    BOOST_CHECK_EQUAL(
        header502->stateRoot(), mptOracle({{addressA, accountA}, {addressB, accountB}}));
    commitOneBlock(header502);
}

// (c) Pipeline visibility: two MPT blocks execute back-to-back with NO commit in between.
// Block 502's incremental rebuild must resolve block 501's not-yet-committed trie nodes AND
// its parent root (501's executed header, written by finishExecute) through its forked
// view's immutable layer chain (fork() carries 501's mutable layer, node and header rows
// included) — the backend holds zero node rows throughout.
BOOST_AUTO_TEST_CASE(pipelineVisibility)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioA(500);

    auto const addressA = makeAddress(0xA1);
    auto const addressB = makeAddress(0xB2);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "5"}};
    plan[501] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "11"}};
    plan[502] = {{bcos::ledger::account::hexAccountTableName(addressB), "balance", "13"}};

    auto header500 = executeOneBlock(500);  // XOR
    commitOneBlock(header500);

    auto header501 = executeOneBlock(501);  // MPT, stays pending
    auto header502 = executeOneBlock(502);  // MPT, must read 501's pending nodes

    // Nothing committed: 502's reads came from 501's layer in the view chain.
    BOOST_CHECK_EQUAL(backendNodeCount(backendStorage), 0);

    mpt::Account accountA;
    accountA.balance = 11;
    mpt::Account accountB;
    accountB.balance = 13;
    BOOST_CHECK_EQUAL(header501->stateRoot(), mptOracle({{addressA, accountA}}));
    BOOST_CHECK_EQUAL(
        header502->stateRoot(), mptOracle({{addressA, accountA}, {addressB, accountB}}));

    // Both commit cleanly afterwards.
    commitOneBlock(header501);
    commitOneBlock(header502);
    BOOST_CHECK_GT(backendNodeCount(backendStorage), 0);
}

// (c) negative control: the SAME build succeeds through a view forked AFTER block 501's
// pushView (its immutable chain carries 501's node rows) and fails loudly with the
// missing-node invariant through a view forked BEFORE it (no immutable chain to resolve the
// parent trie from) — proving the pipeline visibility above really comes from the view's
// layer chain, not from some other channel.
BOOST_AUTO_TEST_CASE(pipelineVisibilityNegativeControl)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioA(500);

    auto const addressA = makeAddress(0xA7);
    auto const addressB = makeAddress(0xB8);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "5"}};
    plan[501] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "11"}};

    auto header500 = executeOneBlock(500);  // XOR
    commitOneBlock(header500);

    // Forked BEFORE block 501 executes: fork() snapshots the layer list at call time, so
    // this view will never see 501's mutable layer.
    auto staleView = multiLayerStorage.fork();
    staleView.newMutable();

    auto header501 = executeOneBlock(501);  // MPT, stays pending — nodes only in its layer
    BOOST_CHECK_EQUAL(backendNodeCount(backendStorage), 0);

    // Forked AFTER pushView: carries 501's layer.
    auto freshView = multiLayerStorage.fork();
    freshView.newMutable();

    // The candidate next-block delta, written identically into both views' mutable layers.
    auto writeDelta = [&](auto& view) {
        storage::Entry entry;
        entry.set("13");
        task::syncWait(storage2::writeOne(mutableStorage(view),
            StateKey{bcos::ledger::account::hexAccountTableName(addressB), "balance"},
            std::move(entry)));
    };
    writeDelta(freshView);
    writeDelta(staleView);

    auto const parentRoot = header501->stateRoot();

    // GREEN: the view whose immutable chain carries 501's node rows resolves the parent trie.
    {
        ViewNodeStorage<MWMultiLayerStorage::ViewType> nodeStorage(freshView);
        auto delta = task::syncWait(mpt::buildAndCollect(
            nodeStorage, parentRoot, freshView, false, ledger::account::AddressTableMode::Hex));
        mpt::Account accountA;
        accountA.balance = 11;
        mpt::Account accountB;
        accountB.balance = 13;
        BOOST_CHECK_EQUAL(delta.stateRoot, mptOracle({{addressA, accountA}, {addressB, accountB}}));
    }

    // RED: the same build over the stale view — 501's nodes are unreachable, so the trie
    // walk must fail with the missing-node invariant, never silently rebuild from empty.
    {
        ViewNodeStorage<MWMultiLayerStorage::ViewType> nodeStorage(staleView);
        BOOST_CHECK_THROW(task::syncWait(mpt::buildAndCollect(nodeStorage, parentRoot, staleView,
                              false, ledger::account::AddressTableMode::Hex)),
            mpt::MPTInvariantViolation);
    }
}

// (b) + (e) Commit atomicity and observer timing: after commit, every delta node is readable
// from the backend under its ordinary "/mpt/" StateKey byte-for-byte (asserted twice: inside
// the observer AT callback time — the timing contract — and post-hoc); before commit, nothing
// reaches the backend. XOR blocks never fire the observer.
BOOST_AUTO_TEST_CASE(commitAtomicityAndObserverTiming)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioA(500);

    auto const addressA = makeAddress(0xC3);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "9"}};
    plan[501] = {{bcos::ledger::account::hexAccountTableName(addressA), "nonce", "2"}};

    auto header500 = executeOneBlock(500);  // XOR
    commitOneBlock(header500);
    BOOST_CHECK(observer->m_records.empty());  // XOR block: observer NOT fired

    auto header501 = executeOneBlock(501);  // MPT
    // (amended d) Executed but uncommitted: the node rows live only in the block's pending
    // mutable layer; zero "/mpt/" rows have reached the backend. NOTE: BaselineScheduler
    // exposes no proposal-drop / view-change clearing of m_results today (reset() is a no-op,
    // m_results only shrinks via commit-side pop_back), so "rollback" coverage here is
    // exactly this: nothing reaches disk before commit.
    BOOST_CHECK_EQUAL(backendNodeCount(backendStorage), 0);
    BOOST_CHECK(observer->m_records.empty());

    commitOneBlock(header501);

    BOOST_REQUIRE_EQUAL(observer->m_records.size(), 1);
    auto const& record = observer->m_records.front();
    BOOST_CHECK_EQUAL(record.blockNumber, 501);
    BOOST_CHECK_EQUAL(record.stateRoot, header501->stateRoot());
    BOOST_CHECK_GT(record.newNodeCount, 0);
    BOOST_CHECK(record.allNodesInBackendAtCallback);  // fired AFTER the nodes landed

    // Post-hoc: every delta node readable from the backend under its digest, bytes equal.
    for (auto const& [hash, rlp] : record.delta.newNodes)
    {
        auto stored = backendNode(backendStorage, hash);
        BOOST_REQUIRE_MESSAGE(stored.has_value(), "node missing from backend: " + hash.hex());
        BOOST_CHECK(*stored == rlp);
    }
}

// Scenario B (Ethereum lane, restart case): every block is MPT-rooted; the first executed
// block after a restart resolves its parent root from the parent's SIGNED HEADER in the
// backend — what commit left behind. Part 1: a parent header carrying emptyRootHash() chains
// cleanly. Part 2 (separate case below): a parent header carrying a root whose nodes do not
// exist must fail the execute loudly — proving the header value is actually consumed, not
// silently defaulted.
BOOST_AUTO_TEST_CASE(scenarioBParentFromLedgerHeader)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioB();

    writeHeaderToBackend(makeExecutedShapeHeader(499, mpt::emptyRootHash()));

    auto const addressA = makeAddress(0xD4);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "21"}};

    auto header500 = executeOneBlock(500);
    mpt::Account accountA;
    accountA.balance = 21;
    BOOST_CHECK_EQUAL(header500->stateRoot(), mptOracle({{addressA, accountA}}));
}

BOOST_AUTO_TEST_CASE(scenarioBBogusParentRootFailsLoud)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioB();

    h256 bogusRoot;
    bogusRoot.data()[0] = 0xDE;
    bogusRoot.data()[1] = 0xAD;
    writeHeaderToBackend(makeExecutedShapeHeader(499, bogusRoot));

    auto const addressA = makeAddress(0xE5);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "1"}};

    auto [error, header] = executeBlockRaw(500);
    BOOST_REQUIRE(error);
    BOOST_CHECK(!header);
}

// Fail-loud negative: an MPT parent whose header is nowhere (no pending layer, no backend
// row) must surface getBlockData's NotFoundBlockHeader as an execute error — never a silent
// rebuild from the empty trie.
BOOST_AUTO_TEST_CASE(mptParentHeaderMissingFailsLoud)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioB();

    auto const addressA = makeAddress(0xE8);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "2"}};

    auto [error, header] = executeBlockRaw(500);
    BOOST_REQUIRE(error);
    BOOST_CHECK(!header);
    BOOST_CHECK(error->errorMessage().find("NotFoundBlockHeader") != std::string::npos);
}

// The execute-time header row (unsigned encoding, written by finishExecute into the block's
// layer) and commit's prewrite row (signed encoding) share the same key. The backend must end
// with the prewrite version: mergeBackStorage merges the block's layer BEFORE the extra
// storages, so within the one WriteBatch the prewrite write wins. This ordering is what lets
// finishExecute publish headers early without ever leaking an unsigned header to disk.
BOOST_AUTO_TEST_CASE(commitPrewriteOverwritesExecuteTimeHeaderRow)
{
    auto view = multiLayerStorage.fork();
    view.newMutable();
    StateKey const key{ledger::SYS_NUMBER_2_BLOCK_HEADER, "7"};
    storage::Entry executedVersion;
    executedVersion.set("executed-unsigned");
    task::syncWait(storage2::writeOne(mutableStorage(view), key, std::move(executedVersion)));
    multiLayerStorage.pushView(std::move(view));

    MWMutableStorage prewrite;
    storage::Entry signedVersion;
    signedVersion.set("committed-signed");
    task::syncWait(storage2::writeOne(prewrite, key, std::move(signedVersion)));

    task::syncWait(multiLayerStorage.mergeBackStorage(prewrite));

    auto entry = task::syncWait(storage2::readOne(backendStorage, key));
    BOOST_REQUIRE(entry);
    BOOST_CHECK_EQUAL(std::string(entry->get()), "committed-signed");
}

// ViewNodeStorage's batch paths: writeSome lands every node in the top mutable layer and
// readSome answers in key order with nullopt for absent nodes. flushTrieNodes is the only
// production caller of writeSome and nothing calls readSome yet (the trie walk resolves nodes
// one at a time), so pin both here rather than let the batch read ship unexercised.
BOOST_AUTO_TEST_CASE(viewNodeStorageBatchReadWrite)
{
    auto view = multiLayerStorage.fork();
    view.newMutable();
    ViewNodeStorage<MWMultiLayerStorage::ViewType> nodeStorage(view);

    h256 hashA;
    hashA[0] = 0xA1;
    h256 hashB;
    hashB[0] = 0xB2;
    h256 absent;
    absent[0] = 0xC3;

    std::vector<std::pair<h256, bcos::bytes>> nodes{
        {hashA, bcos::bytes{0x01, 0x02}}, {hashB, bcos::bytes{0x03, 0x04, 0x05}}};
    task::syncWait(nodeStorage.writeSome(nodes));

    // Written through the batch path, readable as ordinary "/mpt/" rows of the mutable layer.
    auto storedA = task::syncWait(storage2::readOne(view, storage2::mptNodeStateKey(hashA)));
    BOOST_REQUIRE(storedA);
    auto const storedRlp = ledger::mpt::decodeStoredNode(storedA->get()).rlp;
    BOOST_CHECK_EQUAL(std::string(storedRlp.begin(), storedRlp.end()), std::string("\x01\x02", 2));

    // The source map is untouched — the flush copies, so the delta stays whole for the
    // CommitObserver.
    BOOST_CHECK_EQUAL(nodes[0].second.size(), 2U);
    BOOST_CHECK_EQUAL(nodes[1].second.size(), 3U);

    auto values = task::syncWait(nodeStorage.readSome(std::vector<h256>{hashB, absent, hashA}));
    BOOST_REQUIRE_EQUAL(values.size(), 3U);
    BOOST_REQUIRE(values[0]);
    BOOST_CHECK_EQUAL_COLLECTIONS(
        values[0]->begin(), values[0]->end(), nodes[1].second.begin(), nodes[1].second.end());
    BOOST_CHECK(!values[1]);
    BOOST_REQUIRE(values[2]);
    BOOST_CHECK_EQUAL_COLLECTIONS(
        values[2]->begin(), values[2]->end(), nodes[0].second.begin(), nodes[0].second.end());
}

// The execute-time header row exists for ONE reason — letting the next MPT block resolve its
// parent's stateRoot through the view — so finishExecute publishes it for MPT blocks only. An
// XOR block's header is never read that way (buildMPTStateRoot takes the empty-trie arm when
// the parent did not build an MPT), and publishing it would put an extra row in every legacy
// chain's execute path.
BOOST_AUTO_TEST_CASE(executeTimeHeaderRowOnlyForMPTBlocks)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioA(500);

    auto const address = makeAddress(0xD4);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(address), "balance", "3"}};
    plan[501] = {{bcos::ledger::account::hexAccountTableName(address), "balance", "4"}};

    // Block 500 is the activation block itself: XOR root, so no header row.
    auto header500 = executeOneBlock(500);
    BOOST_CHECK(!headerRowInView(500));
    commitOneBlock(header500);

    // Block 501 builds an MPT: its header must be readable from the pending layer, and it must
    // be the EXECUTED header (the stateRoot block 502's build will start from).
    auto header501 = executeOneBlock(501);
    auto row = headerRowInView(501);
    BOOST_REQUIRE(row);
    auto field = row->get();
    auto decoded = blockHeaderFactory->createBlockHeader(
        bcos::bytesConstRef(reinterpret_cast<bcos::byte const*>(field.data()), field.size()));
    BOOST_CHECK_EQUAL(decoded->number(), 501);
    BOOST_CHECK_EQUAL(decoded->stateRoot(), header501->stateRoot());
}

// Genesis is the one block whose header row already has an owner: Ledger::buildGenesisBlock
// writes it at chain init, and coCommitBlock skips prewriteBlockToBuffer for block 0
// (isSysContractDeploy), so nothing would overwrite an execute-time row — the sys-contract
// deploy header (its own gasUsed, hash, empty sealer/parentInfo) would REPLACE the chain's
// genesis header on disk. Scenario B is the case that matters: block 0 does take the MPT arm
// there, so only the explicit number()!=0 guard keeps the row out.
BOOST_AUTO_TEST_CASE(genesisBlockPublishesNoExecuteTimeHeader)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioB();

    auto const address = makeAddress(0xE2);
    plan[0] = {{bcos::ledger::account::hexAccountTableName(address), "balance", "1"}};

    auto header0 = executeOneBlock(0);
    // The block really went down the MPT arm (an XOR root here would make the test vacuous).
    BOOST_CHECK_EQUAL(header0->stateRoot(), mptOracle({{address, [] {
                                                            mpt::Account account;
                                                            account.balance = 1;
                                                            return account;
                                                        }()}}));
    BOOST_CHECK(!headerRowInView(0));
}

// Guard: a stray row under the reserved "/mpt/" table in the block's TOP delta layer must be
// skipped by the build's account scan — parseAccountTable only accepts the account-table
// shapes ("/apps/<40-hex>", "/s/<20 raw bytes>") — never classified as an account, and must
// not perturb the state root.
BOOST_AUTO_TEST_CASE(strayMptRowIsNotAnAccount)
{
    namespace mpt = bcos::ledger::mpt;
    BOOST_CHECK(!mpt::parseAccountTable(storage2::kMPTTable).has_value());

    useScenarioA(500);
    auto const addressA = makeAddress(0xC9);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "9"}};

    h256 strayHash;
    strayHash.data()[0] = 0x5A;
    std::string const strayKey(reinterpret_cast<char const*>(strayHash.data()), h256::SIZE);
    plan[501] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "10"},
        {std::string(storage2::kMPTTable), strayKey, "not-a-real-node"}};

    auto header500 = executeOneBlock(500);  // XOR
    commitOneBlock(header500);

    // Must not throw UnknownAccountRowField, and the root reflects ONLY the account row.
    auto header501 = executeOneBlock(501);
    mpt::Account accountA;
    accountA.balance = 10;
    BOOST_CHECK_EQUAL(header501->stateRoot(), mptOracle({{addressA, accountA}}));
    commitOneBlock(header501);
}

// (f) No-fallback policy: a delta shape buildAndCollect rejects (a core-field row logically
// deleted outside a tombstone) surfaces as an execute ERROR — never as a block that silently
// fell back to the XOR root.
BOOST_AUTO_TEST_CASE(buildFailureNoXorFallback)
{
    namespace mpt = bcos::ledger::mpt;
    useScenarioA(500);

    auto const addressA = makeAddress(0xF6);
    plan[500] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", "8"}};
    // Lone deletion of a core-field row: not a tombstone (nonce/codeHash not deleted).
    plan[501] = {{bcos::ledger::account::hexAccountTableName(addressA), "balance", std::nullopt}};

    auto header500 = executeOneBlock(500);  // XOR
    commitOneBlock(header500);

    auto [error, header] = executeBlockRaw(501);
    BOOST_REQUIRE(error);
    BOOST_CHECK(!header);  // no header => no XOR-rooted block escaped
    BOOST_CHECK(error->errorMessage().find("tombstone") != std::string::npos);
    BOOST_CHECK_EQUAL(backendNodeCount(backendStorage), 0);
}

struct MWFailingBackendStorage : MWBackendStorage
{
    int failMerges = 0;

    template <class... FromStorages>
    task::Immediate<void> merge(FromStorages&... fromStorages)
    {
        if (failMerges > 0)
        {
            --failMerges;
            throw std::runtime_error("injected merge failure");
        }
        return MWBackendStorage::merge(fromStorages...);
    }
};
using MWFailingCheckpointBackend =
    storage2::TrivialCheckpointStorage<StateKey, StateValue, MWFailingBackendStorage>;
using MWFailingMultiLayerStorage =
    storage2::MultiLayerStorage<MWMutableStorage, void, MWFailingCheckpointBackend>;

struct MWFinalNodeObserver final : ledger::mpt::CommitObserver
{
    bool coverAll = true;
    void onCommit(protocol::BlockNumber, ledger::mpt::MPTDeltaLayer const&) override {}
    bool needsRefCountDeltas() const noexcept override { return true; }
    task::Task<ledger::mpt::PruneRowBatch> coPreparePruneRows(ledger::mpt::PruneStateView&,
        protocol::BlockNumber, ledger::mpt::MPTDeltaLayer const& delta) override
    {
        ledger::mpt::PruneRowBatch out;
        if (!coverAll)
        {
            co_return out;
        }
        for (auto const& [hash, raw] : delta.newNodes)
        {
            storage::Entry entry;
            entry.set(ledger::mpt::encodeStoredNode(bcos::ref(raw), 2));
            out.upserts.emplace_back(storage2::mptNodeStateKey(hash), std::move(entry));
        }
        co_return out;
    }
};

BOOST_AUTO_TEST_CASE(queuedLayerDrainCannotRestoreProvisionalNodeCounts)
{
    MWBackendStorage backend;
    MWCheckpointBackend checkpointBackend{backend};
    MWMultiLayerStorage storage{checkpointBackend};
    MWFinalNodeObserver observer;
    h256 const hash{0x5AU};
    bcos::bytes const raw{0xC0};
    struct Pending
    {
        std::shared_ptr<MWMutableStorage> layer;
        MWMutableStorage prewrite;
    };
    auto prepare = [&](protocol::BlockNumber blockNumber) {
        auto view = storage.fork();
        view.newMutable();
        storage::Entry provisional;
        provisional.set(ledger::mpt::encodeStoredNode(bcos::ref(raw), 1));
        task::syncWait(storage2::writeOne(view, storage2::mptNodeStateKey(hash), provisional));
        ledger::mpt::MPTDeltaLayer delta;
        delta.newNodes.emplace(hash, raw);
        task::syncWait(
            scheduler_v1::prepareMPTPruneRowsForExecution(observer, blockNumber, delta, view));

        Pending pending{view.m_mutableStorage, {}};
        storage.pushView(std::move(view));
        auto published = storage.fork();
        auto visible =
            task::syncWait(storage2::readOne(published, storage2::mptNodeStateKey(hash)));
        BOOST_REQUIRE(visible.has_value());
        auto const stored = ledger::mpt::decodeStoredNode(visible->get());
        BOOST_CHECK_EQUAL(stored.refCount, 2U);
        BOOST_CHECK(stored.rlp == raw);
        return pending;
    };

    auto abandoned = prepare(1);
    auto current = prepare(2);
    std::weak_ptr<MWMutableStorage> currentLifetime = current.layer;
    task::syncWait(storage.mergeBackStorage(current.prewrite));
    task::syncWait(storage.mergeBackStorage());

    auto committed =
        task::syncWait(storage2::readOne(storage.latestBackend(), storage2::mptNodeStateKey(hash)));
    BOOST_REQUIRE(committed.has_value());
    auto const stored = ledger::mpt::decodeStoredNode(committed->get());
    BOOST_CHECK_EQUAL(stored.refCount, 2U);
    BOOST_CHECK(stored.rlp == raw);
    BOOST_CHECK(!currentLifetime.expired());
    current.layer.reset();
    abandoned.layer.reset();
    BOOST_CHECK(currentLifetime.expired());

    observer.coverAll = false;
    MWBackendStorage probeBackend;
    MWCheckpointBackend probeCheckpoint{probeBackend};
    MWMultiLayerStorage probeStorage{probeCheckpoint};
    auto probe = probeStorage.fork();
    probe.newMutable();
    storage::Entry probeProvisional;
    probeProvisional.set(ledger::mpt::encodeStoredNode(bcos::ref(raw), 1));
    task::syncWait(storage2::writeOne(probe, storage2::mptNodeStateKey(hash), probeProvisional));
    ledger::mpt::MPTDeltaLayer probeDelta;
    probeDelta.newNodes.emplace(hash, raw);
    task::syncWait(scheduler_v1::prepareMPTPruneRowsForExecution(observer, 3, probeDelta, probe));
    auto provisional =
        task::syncWait(storage2::readOne(mutableStorage(probe), storage2::mptNodeStateKey(hash)));
    BOOST_REQUIRE(provisional.has_value());
    BOOST_CHECK_EQUAL(ledger::mpt::decodeStoredNode(provisional->get()).refCount, 1U);
}

BOOST_AUTO_TEST_CASE(mergeFailureKeepsPublishedNodesReadableAndLayerIdempotent)
{
    MWFailingBackendStorage backend;
    MWFailingCheckpointBackend checkpointBackend{backend};
    MWFailingMultiLayerStorage storage{checkpointBackend};
    MWFinalNodeObserver observer;
    h256 const hash{0x6BU};
    bcos::bytes const raw{0xC0};

    auto view = storage.fork();
    view.newMutable();
    storage::Entry provisional;
    provisional.set(ledger::mpt::encodeStoredNode(bcos::ref(raw), 1));
    task::syncWait(storage2::writeOne(view, storage2::mptNodeStateKey(hash), provisional));
    ledger::mpt::MPTDeltaLayer delta;
    delta.newNodes.emplace(hash, raw);
    task::syncWait(scheduler_v1::prepareMPTPruneRowsForExecution(observer, 1, delta, view));
    storage.pushView(std::move(view));

    MWMutableStorage prewrite;
    backend.failMerges = 1;
    BOOST_CHECK_THROW(task::syncWait(storage.mergeBackStorage(prewrite)), std::runtime_error);

    auto published = storage.fork();
    auto visible = task::syncWait(storage2::readOne(published, storage2::mptNodeStateKey(hash)));
    BOOST_REQUIRE(visible.has_value());
    BOOST_CHECK_EQUAL(ledger::mpt::decodeStoredNode(visible->get()).refCount, 2U);

    task::syncWait(storage.mergeBackStorage());
    auto committed =
        task::syncWait(storage2::readOne(storage.latestBackend(), storage2::mptNodeStateKey(hash)));
    BOOST_REQUIRE(committed.has_value());
    auto const stored = ledger::mpt::decodeStoredNode(committed->get());
    BOOST_CHECK_EQUAL(stored.refCount, 2U);
    BOOST_CHECK(stored.rlp == raw);
}

BOOST_AUTO_TEST_CASE(pruningParentBypassesSharedCache)
{
    using CacheStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::CONCURRENT | memory_storage::LRU)>;
    using CachedStorage =
        storage2::MultiLayerStorage<MWMutableStorage, CacheStorage, MWCheckpointBackend>;
    struct Observer final : ledger::mpt::CommitObserver
    {
        StateKey key;
        uint64_t observed = 0;

        void onCommit(protocol::BlockNumber, ledger::mpt::MPTDeltaLayer const&) override {}
        bool needsRefCountDeltas() const noexcept override { return true; }
        task::Task<ledger::mpt::PruneRowBatch> coPreparePruneRows(
            ledger::mpt::PruneStateView& parent, protocol::BlockNumber,
            ledger::mpt::MPTDeltaLayer const&) override
        {
            auto entry = co_await storage2::readOne(parent, key);
            BOOST_REQUIRE(entry.has_value());
            observed = ledger::mpt::decodeStoredNode(entry->get()).refCount;
            co_return ledger::mpt::PruneRowBatch{};
        }
    };

    MWBackendStorage backend;
    MWCheckpointBackend checkpointBackend{backend};
    CacheStorage cache;
    CachedStorage storage{checkpointBackend, cache};
    h256 const hash{0x7CU};
    bcos::bytes const raw{0xC0};
    auto const key = storage2::mptNodeStateKey(hash);
    storage::Entry committed;
    committed.set(ledger::mpt::encodeStoredNode(bcos::ref(raw), 2));
    task::syncWait(storage2::writeOne(storage.latestBackend(), key, committed));
    storage::Entry stale;
    stale.set(ledger::mpt::encodeStoredNode(bcos::ref(raw), 1));
    task::syncWait(storage2::writeOne(cache, key, stale));

    Observer observer;
    observer.key = key;
    auto view = storage.fork();
    view.newMutable();
    ledger::mpt::MPTDeltaLayer delta;
    task::syncWait(scheduler_v1::prepareMPTPruneRowsForExecution(observer, 1, delta, view));
    BOOST_CHECK_EQUAL(observer.observed, 2U);
}

BOOST_AUTO_TEST_CASE(mergeFailureClearsSharedCache)
{
    using CacheStorage = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::CONCURRENT | memory_storage::LRU)>;
    struct CountingCacheStorage : CacheStorage
    {
        using Base = CacheStorage;
        using Base::Base;

        unsigned completedMerges = 0;

        task::Immediate<void> merge(MWMutableStorage& first, MWMutableStorage& second)
        {
            auto result = Base::merge(first, second);
            ++completedMerges;
            return result;
        }
    };
    using CachedStorage = storage2::MultiLayerStorage<MWMutableStorage, CountingCacheStorage,
        MWFailingCheckpointBackend>;

    MWFailingBackendStorage backend;
    MWFailingCheckpointBackend checkpointBackend{backend};
    CountingCacheStorage cache;
    CachedStorage storage{checkpointBackend, cache};
    StateKey const key{"state", "account"};
    auto view = storage.fork();
    view.newMutable();
    task::syncWait(storage2::writeOne(view, key, storage::Entry{"uncommitted"}));
    storage.pushView(std::move(view));

    backend.failMerges = 1;
    MWMutableStorage prewrite;
    BOOST_CHECK_THROW(task::syncWait(storage.mergeBackStorage(prewrite)), std::runtime_error);
    BOOST_CHECK_EQUAL(cache.completedMerges, 1U);
    BOOST_CHECK(!task::syncWait(storage.readCacheLayer(key)).has_value());
    auto committed = storage.fork(false, false);
    BOOST_CHECK(!task::syncWait(storage2::readOne(committed, key)).has_value());

    task::syncWait(storage.mergeBackStorage(prewrite));
    auto landed = storage.fork(false, false);
    auto entry = task::syncWait(storage2::readOne(landed, key));
    BOOST_REQUIRE(entry.has_value());
    BOOST_CHECK_EQUAL(entry->get(), "uncommitted");
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace
