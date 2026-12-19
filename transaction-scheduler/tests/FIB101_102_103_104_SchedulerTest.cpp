/**
 *  Copyright (C) 2024 FISCO BCOS.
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
 * @file FIB101_102_103_104_SchedulerTest.cpp
 * @author: kyonGuo
 * @date 2026/4/7
 */

#include "SharedBaselineSchedulerMock.h"
#include "TrivialCheckpointStorage.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/protocol/Transaction.h"
#include "bcos-framework/storage/Entry.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/testutils/LogCapture.h"
#include "bcos-framework/txpool/TxPoolInterface.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-tars-protocol/protocol/BlockFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockHeaderFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockImpl.h"
#include "bcos-tars-protocol/protocol/TransactionFactoryImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptFactoryImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptImpl.h"
#include "bcos-task/Immediate.h"
#include "bcos-utilities/BlockStat.h"
#include <boost/test/unit_test.hpp>
#include <fakeit.hpp>
#include <future>
#include <regex>
#include <stdexcept>

#include "bcos-protocol/TransactionSubmitResultFactoryImpl.h"

// Wrap the entire fixture / mock surface in an anonymous namespace so the
// `using namespace bcos::*` directives below do not leak into other unity-build
// translation units. This keeps the file unity-build-friendly and lets the
// tests live alongside testBaselineScheduler.cpp without symbol conflicts.
namespace
{
using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace bcos::scheduler_v1;

using bcos::test::sharedmock::SharedBackendStorage;
using bcos::test::sharedmock::SharedCheckpointBackend;
using bcos::test::sharedmock::SharedVersionedMultiLayerStorage;

bcos::task::Task<std::vector<bcos::protocol::Transaction::ConstPtr>> emptyTxsTaskFIB()
{
    co_return std::vector<bcos::protocol::Transaction::ConstPtr>{};
}

class FIBSchedulerFixture
{
public:
    FIBSchedulerFixture()
      : checkpointBackend(backendStorage),
        cryptoSuite(std::make_shared<bcos::crypto::CryptoSuite>(
            std::make_shared<bcos::crypto::Keccak256>(), nullptr, nullptr)),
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
        // Shared mock configuration (SharedBaselineSchedulerMock.h): log-carrying
        // receipts; trivial getLedgerConfig stub behaviour (default Features).
        mockScheduler.m_receiptsWithLogs = true;
        bcos::test::sharedmock::g_stubFeatures = ledger::Features{};
        // Guard against a future edit silently weakening the receipt shape this
        // file's mocks historically produced.
        BOOST_REQUIRE(mockScheduler.m_receiptsWithLogs);

        // Ledger: prewriteBlock => successful coroutine, or the configured exception
        fakeit::When(Method(mockLedger, prewriteBlock))
            .AlwaysDo([this](storage::StorageInterface::Ptr, protocol::ConstTransactionsPtr,
                          protocol::Block::ConstPtr, bool, std::optional<bcos::crypto::HashType>,
                          bool) -> task::Task<std::string> {
                if (prewriteBlockFails)
                {
                    BOOST_THROW_EXCEPTION(
                        BCOS_ERROR(scheduler::SchedulerError::UnknownError, prewriteFailure));
                }
                co_return std::string{};
            });
        // FIB-104: storeTransactionsAndReceipts is no longer called by coCommitBlock
        // (the unified prewriteBlockToBuffer path writes txs/receipts directly into
        // the prewrite buffer). The mock is intentionally not registered.

        // TxPool: getTransactions => empty list
        using HashView =
            ::ranges::any_view<h256, ::ranges::category::mask | ::ranges::category::sized>;
        fakeit::When(Method(mockTxPool, getTransactions)).AlwaysDo([](HashView) {
            return emptyTxsTaskFIB();
        });

        fakeit::When(Method(mockLedger, getBlockNumber))
            .AlwaysDo(
                [this]() -> task::Task<protocol::BlockNumber> { co_return ledgerBlockNumber; });
    }

    void writeBlock(std::shared_ptr<bcostars::protocol::BlockImpl> block)
    {
        auto bh = block->blockHeader();
        task::syncWait(ledger::prewriteBlockRows(mockLedger.get(),
            std::make_shared<protocol::ConstTransactions>(), block, false, backendStorage));
        bytes headerBuffer;
        bh->encode(headerBuffer);

        storage::Entry number2HeaderEntry;
        number2HeaderEntry.set(std::move(headerBuffer));
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(bh->number())},
            std::move(number2HeaderEntry)));
    }

    /**
     * Helper: execute a block and return the executed header.
     */
    protocol::BlockHeader::Ptr executeOneBlock(protocol::BlockNumber number)
    {
        auto block = std::make_shared<bcostars::protocol::BlockImpl>();
        auto bh = block->blockHeader();
        bh->setNumber(number);
        bh->setVersion(200);
        if (lastExecutedHeader)
        {
            bh->setParentInfo({lastExecutedHeader->number(), lastExecutedHeader->hash()});
        }
        bh->calculateHash(*hashImpl);
        bytes input;
        block->appendTransaction(transactionFactory->createTransaction(
            0, "to", input, std::to_string(number), 100, "chain", "group", 0));
        writeBlock(block);

        protocol::BlockHeader::Ptr executedHeader;
        Error::Ptr execError;
        baselineScheduler.executeBlock(
            block, false, [&](Error::Ptr error, protocol::BlockHeader::Ptr hdr, bool) {
                execError = std::move(error);
                executedHeader = std::move(hdr);
            });
        BOOST_REQUIRE_MESSAGE(
            !execError, "executeBlock failed: " + (execError ? execError->errorMessage() : ""));
        BOOST_REQUIRE(executedHeader);
        lastExecutedHeader = executedHeader;
        return executedHeader;
    }

    void setupCommitMocks()
    {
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
        fakeit::When(Method(mockLedger, fetchAllSystemConfigs))
            .AlwaysDo([](protocol::BlockNumber) -> task::Task<ledger::SystemConfigs> {
                co_return ledger::SystemConfigs{};
            });
        fakeit::When(Method(mockLedger, fetchAllFeatures))
            .AlwaysDo([](protocol::BlockNumber) -> task::Task<ledger::Features> {
                co_return ledger::Features{};
            });
        baselineScheduler.registerBlockNumberNotifier([](protocol::BlockNumber) {});
        baselineScheduler.registerTransactionNotifier(
            [](protocol::BlockNumber, protocol::TransactionSubmitResultsPtr,
                std::function<void(Error::Ptr)> callback) { callback(nullptr); });
    }

    SharedBackendStorage backendStorage;
    SharedCheckpointBackend checkpointBackend;
    crypto::CryptoSuite::Ptr cryptoSuite;
    std::shared_ptr<bcostars::protocol::BlockHeaderFactoryImpl> blockHeaderFactory;
    std::shared_ptr<bcostars::protocol::TransactionFactoryImpl> transactionFactory;
    std::shared_ptr<bcostars::protocol::TransactionReceiptFactoryImpl> receiptFactory;
    std::shared_ptr<bcostars::protocol::BlockFactoryImpl> blockFactory;
    std::shared_ptr<protocol::TransactionSubmitResultFactoryImpl> transactionSubmitResultFactory;

    crypto::Hash::Ptr hashImpl = std::make_shared<bcos::crypto::Keccak256>();
    protocol::BlockNumber ledgerBlockNumber = -1;
    protocol::BlockHeader::Ptr lastExecutedHeader;
    bool prewriteBlockFails = false;
    std::string prewriteFailure = "injected prewrite failure";

    bcos::test::sharedmock::SharedMockScheduler mockScheduler;
    fakeit::Mock<ledger::LedgerInterface> mockLedger;
    fakeit::Mock<txpool::TxPoolInterface> mockTxPool;
    SharedVersionedMultiLayerStorage multiLayerStorage;
    bcos::test::sharedmock::SharedMockExecutor mockExecutor;
    // Resets the shared g_stubFeatures at fixture teardown (SharedBaselineSchedulerMock.h).
    bcos::test::sharedmock::ScopedStubFeatures m_featuresGuard;
    bcos::test::sharedmock::SharedBaselineScheduler baselineScheduler;
};

BOOST_FIXTURE_TEST_SUITE(FIB101_102_103_104_SchedulerTest, FIBSchedulerFixture)

// FIB-102: Two consecutive executes succeed under the mutex-owned counter
// regime — exercises the m_executeMutex-protected read/write of
// m_lastExecutedBlockNumber on the discontinuity-check fast path.
BOOST_AUTO_TEST_CASE(consecutiveExecutesAdvanceCounter)
{
    auto executedHeader = executeOneBlock(200);
    BOOST_CHECK(executedHeader);
    BOOST_CHECK_EQUAL(executedHeader->number(), 200);

    auto executedHeader2 = executeOneBlock(201);
    BOOST_CHECK(executedHeader2);
    BOOST_CHECK_EQUAL(executedHeader2->number(), 201);
}

// F5: two parent-linked executions can commit in order, with the child remaining a
// descendant of the first pending block until its own commit.
BOOST_AUTO_TEST_CASE(consecutiveParentLinkedExecutesCommitInOrder)
{
    auto header1 = executeOneBlock(200);
    auto header2 = executeOneBlock(201);
    BOOST_REQUIRE(header1);
    BOOST_REQUIRE(header2);
    BOOST_CHECK_EQUAL(header2->parentInfo().blockHash, header1->hash());

    setupCommitMocks();
    auto commitHeader = [&](protocol::BlockHeader::Ptr const& header) {
        std::promise<Error::Ptr> committed;
        baselineScheduler.commitBlock(header, [&](Error::Ptr error, ledger::LedgerConfig::Ptr) {
            committed.set_value(std::move(error));
        });
        auto error = committed.get_future().get();
        BOOST_REQUIRE_MESSAGE(
            !error, "commit failed: " << (error ? error->errorMessage() : std::string{}));
    };
    commitHeader(header1);
    commitHeader(header2);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 0U);
}

// F8: an enqueue failure after execution must not leave a candidate node attached.
BOOST_AUTO_TEST_CASE(resultEnqueueFailureDoesNotAttachCandidate)
{
    auto makeBlock = [&] {
        auto block = std::make_shared<bcostars::protocol::BlockImpl>();
        auto header = block->blockHeader();
        header->setNumber(300);
        header->setVersion(200);
        header->calculateHash(*hashImpl);
        bytes input;
        block->appendTransaction(
            transactionFactory->createTransaction(0, "to", input, "300", 100, "chain", "group", 0));
        writeBlock(block);
        return block;
    };

    baselineScheduler.setTestBeforeResultEnqueueHook(
        [] { BOOST_THROW_EXCEPTION(std::runtime_error{"injected enqueue failure"}); });
    auto failedBlock = makeBlock();
    Error::Ptr error;
    baselineScheduler.executeBlock(failedBlock, false,
        [&](Error::Ptr err, protocol::BlockHeader::Ptr, bool) { error = std::move(err); });
    BOOST_REQUIRE(error);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 0U);

    baselineScheduler.setTestBeforeResultEnqueueHook({});
    Error::Ptr retryError;
    protocol::BlockHeader::Ptr executedHeader;
    baselineScheduler.executeBlock(
        makeBlock(), false, [&](Error::Ptr err, protocol::BlockHeader::Ptr header, bool) {
            retryError = std::move(err);
            executedHeader = std::move(header);
        });
    BOOST_REQUIRE(!retryError);
    BOOST_REQUIRE(executedHeader);
    BOOST_CHECK_EQUAL(executedHeader->number(), 300);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 1U);
}

// F5: an execution whose declared parent differs from the pending execution parent is
// rejected before it mutates the candidate tree/result queue.
BOOST_AUTO_TEST_CASE(wrongParentRejectedWithoutChangingPendingTree)
{
    auto header200 = executeOneBlock(200);
    BOOST_REQUIRE(header200);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 1U);

    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto header = block->blockHeader();
    header->setNumber(201);
    header->setVersion(200);
    header->setParentInfo({200, bcos::h256(123456)});
    header->calculateHash(*hashImpl);
    bytes input;
    block->appendTransaction(
        transactionFactory->createTransaction(0, "to", input, "201", 100, "chain", "group", 0));
    writeBlock(block);

    Error::Ptr error;
    baselineScheduler.executeBlock(block, false,
        [&](Error::Ptr err, protocol::BlockHeader::Ptr, bool) { error = std::move(err); });
    BOOST_REQUIRE(error);
    BOOST_CHECK(error->errorMessage().find("declares parent") != std::string::npos);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 1U);

    // The queue and last-executed pointer are untouched: the correctly-linked next block
    // executes and attaches as the child of block 200.
    auto header201 = executeOneBlock(201);
    BOOST_REQUIRE(header201);
    BOOST_CHECK_EQUAL(header201->parentInfo().blockHash, header200->hash());
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 2U);
}

// F5: the first versioned execution must extend the backend's canonical head.
BOOST_AUTO_TEST_CASE(firstExecutionRejectsNonCanonicalParent)
{
    auto const canonicalHead = bcos::h256(0x77);
    storage::Entry numberEntry;
    numberEntry.set(std::string("7"));
    task::syncWait(storage2::writeOne(backendStorage,
        StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER},
        std::move(numberEntry)));
    storage::Entry hashEntry;
    hashEntry.set(canonicalHead.asBytes());
    task::syncWait(storage2::writeOne(backendStorage,
        StateKey{ledger::SYS_NUMBER_2_HASH, std::string("7")}, std::move(hashEntry)));

    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto header = block->blockHeader();
    header->setNumber(8);
    header->setVersion(200);
    header->setParentInfo({7, bcos::h256(0x88)});
    header->calculateHash(*hashImpl);
    bytes input;
    block->appendTransaction(
        transactionFactory->createTransaction(0, "to", input, "8", 100, "chain", "group", 0));
    writeBlock(block);

    Error::Ptr error;
    baselineScheduler.executeBlock(block, false,
        [&](Error::Ptr err, protocol::BlockHeader::Ptr, bool) { error = std::move(err); });
    BOOST_REQUIRE(error);
    BOOST_CHECK(error->errorMessage().find("canonical head") != std::string::npos);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 0U);
}

BOOST_AUTO_TEST_CASE(firstExecutionAcceptsCanonicalParent)
{
    auto canonicalHeader = blockHeaderFactory->createBlockHeader();
    canonicalHeader->setNumber(7);
    canonicalHeader->setVersion(200);
    canonicalHeader->calculateHash(*hashImpl);

    storage::Entry numberEntry;
    numberEntry.set(std::string("7"));
    task::syncWait(storage2::writeOne(backendStorage,
        StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER},
        std::move(numberEntry)));
    storage::Entry hashEntry;
    hashEntry.set(canonicalHeader->hash().asBytes());
    task::syncWait(storage2::writeOne(backendStorage,
        StateKey{ledger::SYS_NUMBER_2_HASH, std::string("7")}, std::move(hashEntry)));

    lastExecutedHeader = canonicalHeader;
    auto header8 = executeOneBlock(8);
    BOOST_REQUIRE(header8);
    BOOST_CHECK_EQUAL(header8->parentInfo().blockHash, canonicalHeader->hash());
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 1U);
}

// F5: the v1 bootstrap system-contract deploy block 0 is executed after buildGenesisBlock
// has already written current-number=0; it has no parent and must not be rejected by the
// canonical head+1 guard.
BOOST_AUTO_TEST_CASE(genesisExecutionAcceptedWithCurrentNumberZero)
{
    storage::Entry numberEntry;
    numberEntry.set(std::string("0"));
    task::syncWait(storage2::writeOne(backendStorage,
        StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER},
        std::move(numberEntry)));

    auto header0 = executeOneBlock(0);
    BOOST_REQUIRE(header0);
    BOOST_CHECK_EQUAL(header0->number(), 0);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 1U);
}

// FIB-102: Verify the discontinuity check fires when the input skips a number.
BOOST_AUTO_TEST_CASE(discontinuousBlockNumberRejected)
{
    auto executedHeader = executeOneBlock(100);
    BOOST_CHECK(executedHeader);

    // Skip block 101, try to execute 102 -- should fail
    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto bh = block->blockHeader();
    bh->setNumber(102);
    bh->setVersion(200);
    bh->calculateHash(*hashImpl);
    bytes input;
    block->appendTransaction(
        transactionFactory->createTransaction(0, "to", input, "102", 100, "chain", "group", 0));
    writeBlock(block);

    Error::Ptr execError;
    baselineScheduler.executeBlock(block, false,
        [&](Error::Ptr error, protocol::BlockHeader::Ptr, bool) { execError = std::move(error); });
    BOOST_CHECK(execError);
    BOOST_CHECK_EQUAL(execError->errorCode(), scheduler::SchedulerError::InvalidBlockNumber);
}

// FIB-103: Verify that MAX_PENDING_RESULTS (=16) prevents unbounded memory growth.
// Execute many blocks without committing to trigger the bound.
BOOST_AUTO_TEST_CASE(maxPendingResultsBound)
{
    // Execute 16 blocks without committing (MAX_PENDING_RESULTS = 16)
    for (int i = 0; i < 16; ++i)
    {
        auto header = executeOneBlock(300 + i);
        BOOST_CHECK(header);
    }

    // The 17th execution should fail with InvalidStatus due to the bound
    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto blockHeader = block->blockHeader();
    blockHeader->setNumber(316);
    blockHeader->setVersion(200);
    blockHeader->calculateHash(*hashImpl);
    bytes input;
    block->appendTransaction(
        transactionFactory->createTransaction(0, "to", input, "316", 100, "chain", "group", 0));
    writeBlock(block);

    Error::Ptr execError;
    baselineScheduler.executeBlock(
        block, false, [&](Error::Ptr error, protocol::BlockHeader::Ptr hdr, bool) {
            execError = std::move(error);
        });
    BOOST_CHECK(execError);
    BOOST_CHECK_EQUAL(execError->errorCode(), scheduler::SchedulerError::InvalidStatus);
}

BOOST_AUTO_TEST_CASE(maxPendingRejectionDoesNotAdvanceExecutionState)
{
    for (int i = 0; i < 16; ++i)
    {
        auto header = executeOneBlock(600 + i);
        BOOST_CHECK(header);
    }

    auto rejectedBlock = std::make_shared<bcostars::protocol::BlockImpl>();
    auto rejectedHeader = rejectedBlock->blockHeader();
    rejectedHeader->setNumber(616);
    rejectedHeader->setVersion(200);
    rejectedHeader->calculateHash(*hashImpl);
    bytes input;
    rejectedBlock->appendTransaction(
        transactionFactory->createTransaction(0, "to", input, "616", 100, "chain", "group", 0));
    writeBlock(rejectedBlock);

    Error::Ptr rejectedError;
    baselineScheduler.executeBlock(
        rejectedBlock, false, [&](Error::Ptr error, protocol::BlockHeader::Ptr, bool) {
            rejectedError = std::move(error);
        });
    BOOST_REQUIRE(rejectedError);
    BOOST_CHECK_EQUAL(rejectedError->errorCode(), scheduler::SchedulerError::InvalidStatus);

    auto skippedBlock = std::make_shared<bcostars::protocol::BlockImpl>();
    auto skippedHeader = skippedBlock->blockHeader();
    skippedHeader->setNumber(617);
    skippedHeader->setVersion(200);
    skippedHeader->calculateHash(*hashImpl);
    skippedBlock->appendTransaction(
        transactionFactory->createTransaction(0, "to", input, "617", 100, "chain", "group", 0));
    writeBlock(skippedBlock);

    Error::Ptr skippedError;
    baselineScheduler.executeBlock(
        skippedBlock, false, [&](Error::Ptr error, protocol::BlockHeader::Ptr, bool) {
            skippedError = std::move(error);
        });
    BOOST_REQUIRE(skippedError);
    BOOST_CHECK_EQUAL(skippedError->errorCode(), scheduler::SchedulerError::InvalidBlockNumber);
}

// FIB-103: Verify that results within the bound succeed
BOOST_AUTO_TEST_CASE(withinPendingResultsBound)
{
    // Execute 15 blocks without committing (within MAX_PENDING_RESULTS = 16)
    for (int i = 0; i < 15; ++i)
    {
        auto header = executeOneBlock(400 + i);
        BOOST_CHECK(header);
    }

    // The 16th should still succeed (at the limit)
    auto header16 = executeOneBlock(415);
    BOOST_CHECK(header16);
}

BOOST_AUTO_TEST_CASE(failedCommitRetainsExecutionResultForRetry)
{
    auto executedHeader = executeOneBlock(700);
    BOOST_REQUIRE(executedHeader);

    prewriteBlockFails = true;

    Error::Ptr firstError;
    baselineScheduler.commitBlock(executedHeader,
        [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { firstError = std::move(error); });
    BOOST_REQUIRE(firstError);
    BOOST_CHECK(firstError->errorMessage().find(prewriteFailure) != std::string::npos);

    Error::Ptr retryError;
    baselineScheduler.commitBlock(executedHeader,
        [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { retryError = std::move(error); });
    BOOST_REQUIRE(retryError);
    BOOST_CHECK(retryError->errorMessage().find(prewriteFailure) != std::string::npos);
}

BOOST_AUTO_TEST_CASE(commitHeaderMustMatchOldestExecutionResult)
{
    auto executedHeader = executeOneBlock(720);
    BOOST_REQUIRE(executedHeader);

    auto wrongHeader = blockHeaderFactory->createBlockHeader();
    wrongHeader->setNumber(719);
    wrongHeader->setVersion(200);
    wrongHeader->calculateHash(*hashImpl);

    Error::Ptr commitError;
    baselineScheduler.commitBlock(wrongHeader,
        [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { commitError = std::move(error); });
    BOOST_REQUIRE(commitError);
    BOOST_CHECK_EQUAL(commitError->errorCode(), scheduler::SchedulerError::InvalidBlockNumber);

    prewriteBlockFails = true;
    Error::Ptr retryError;
    baselineScheduler.commitBlock(executedHeader,
        [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { retryError = std::move(error); });
    BOOST_REQUIRE(retryError);
    BOOST_CHECK(retryError->errorMessage().find(prewriteFailure) != std::string::npos);
}

BOOST_AUTO_TEST_CASE(commitRejectsSameHeightDifferentHashWithoutMutatingPendingResults)
{
    auto headerA = executeOneBlock(720);
    auto headerA2 = executeOneBlock(721);
    BOOST_REQUIRE(headerA);
    BOOST_REQUIRE(headerA2);
    BOOST_REQUIRE_EQUAL(multiLayerStorage.size(), 2U);
    setupCommitMocks();

    auto wrongHeader = blockHeaderFactory->createBlockHeader();
    wrongHeader->setNumber(headerA->number());
    wrongHeader->setVersion(headerA->version() + 1);
    wrongHeader->setParentInfo(headerA->parentInfo());
    wrongHeader->calculateHash(*hashImpl);
    BOOST_REQUIRE(wrongHeader->hash() != headerA->hash());

    Error::Ptr commitError;
    baselineScheduler.commitBlock(wrongHeader,
        [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { commitError = std::move(error); });
    BOOST_REQUIRE(commitError);
    BOOST_CHECK_EQUAL(commitError->errorCode(), scheduler::SchedulerError::InvalidBlocks);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 2U);
    BOOST_CHECK(multiLayerStorage.contains(headerA->hash()));
    BOOST_CHECK(multiLayerStorage.contains(headerA2->hash()));
    BOOST_CHECK(!multiLayerStorage.contains(wrongHeader->hash()));

    auto commit = [&](protocol::BlockHeader::Ptr const& header) {
        std::promise<Error::Ptr> committed;
        baselineScheduler.commitBlock(header, [&](Error::Ptr error, ledger::LedgerConfig::Ptr) {
            committed.set_value(std::move(error));
        });
        auto error = committed.get_future().get();
        BOOST_REQUIRE_MESSAGE(
            !error, "commit failed: " << (error ? error->errorMessage() : std::string{}));
    };
    commit(headerA);
    commit(headerA2);
    BOOST_CHECK_EQUAL(multiLayerStorage.size(), 0U);
}

// BlockStat at commit prints the committed block's own execution time. Two blocks execute before
// the first commits; a scheduler-wide "last execute" value would report block 801's duration
// (a few ms) for block 800 (at least 150 ms).
BOOST_AUTO_TEST_CASE(blockStatExecMsBelongsToTheCommittedBlock)
{
    mockScheduler.m_slowBlock = 800;
    mockScheduler.m_slowBlockMs = 150;
    auto slowHeader = executeOneBlock(800);
    BOOST_REQUIRE(slowHeader);
    BOOST_REQUIRE(executeOneBlock(801));

    // what a successful commit reads after the merge (ledger::getLedgerConfig) and notifies
    fakeit::When(Method(mockLedger, getBlockNumber))
        .AlwaysDo([]() -> task::Task<protocol::BlockNumber> { co_return 799; });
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
    fakeit::When(Method(mockLedger, fetchAllSystemConfigs))
        .AlwaysDo([](protocol::BlockNumber) -> task::Task<ledger::SystemConfigs> {
            co_return ledger::SystemConfigs{};
        });
    fakeit::When(Method(mockLedger, fetchAllFeatures))
        .AlwaysDo([](protocol::BlockNumber) -> task::Task<ledger::Features> {
            co_return ledger::Features{};
        });
    baselineScheduler.registerBlockNumberNotifier([](protocol::BlockNumber) {});
    baselineScheduler.registerTransactionNotifier(
        [](protocol::BlockNumber, protocol::TransactionSubmitResultsPtr,
            std::function<void(Error::Ptr)> callback) { callback(nullptr); });

    BlockStat::enable();
    bcos::test::LogCapture capture;
    std::promise<Error::Ptr> committed;
    baselineScheduler.commitBlock(slowHeader, [&](Error::Ptr error, ledger::LedgerConfig::Ptr) {
        committed.set_value(std::move(error));
    });
    auto commitError = committed.get_future().get();
    auto text = capture.text();
    BlockStat::disable();
    BOOST_REQUIRE(!commitError);

    std::smatch match;
    BOOST_REQUIRE_MESSAGE(
        std::regex_search(text, match, std::regex("BlockStat,number=800,txs=1,execMs=(-?[0-9]+)")),
        text);
    BOOST_CHECK_GE(std::stoll(match[1].str()), 150);
}

// FIB-101 / FIB-104: Sequential execution and cached-duplicate execution still
// work after tightening the block-number counters (now mutex-owned) and the
// pending-result bookkeeping.
BOOST_AUTO_TEST_CASE(sequentialExecutionAndDuplicateCacheLookup)
{
    for (int i = 0; i < 10; ++i)
    {
        auto header = executeOneBlock(500 + i);
        BOOST_CHECK(header);
        BOOST_CHECK_EQUAL(header->number(), 500 + i);
    }

    // Verify we can still get cached results for already-executed blocks
    for (int blockNum = 500; blockNum < 510; ++blockNum)
    {
        auto block = std::make_shared<bcostars::protocol::BlockImpl>();
        auto bh = block->blockHeader();
        bh->setNumber(blockNum);
        bh->setVersion(200);
        bh->calculateHash(*hashImpl);
        bytes input;
        block->appendTransaction(transactionFactory->createTransaction(
            0, "to", input, std::to_string(blockNum), 100, "chain", "group", 0));

        Error::Ptr error;
        protocol::BlockHeader::Ptr cached;
        baselineScheduler.executeBlock(
            block, false, [&](Error::Ptr err, protocol::BlockHeader::Ptr hdr, bool) {
                error = std::move(err);
                cached = std::move(hdr);
            });
        BOOST_CHECK(!error);
        BOOST_CHECK(cached);
        BOOST_CHECK_EQUAL(cached->number(), blockNum);
    }
}

// FIB-101 regression: the genesis system-contract deploy block (number 0) is
// committed through the scheduler during initSysContract() at node startup.
// buildGenesisBlock() has already written current-number=0, so a freshly
// started node reports ledgerBlockNumber=0 here. The commit-time bootstrap +
// already-committed gate must NOT treat block 0 as "already committed"
// (0 <= 0) or "discontinuous" (0 - 0 != 1), otherwise commitBlock fails and the
// node never starts. With the bug present this returns InvalidBlockNumber; with
// the fix block 0 bypasses the gate and falls through to the empty-results
// guard (UnknownError) instead — either way, NOT InvalidBlockNumber.
BOOST_AUTO_TEST_CASE(genesisBlockCommitBypassesAlreadyCommittedGate)
{
    ledgerBlockNumber = 0;  // buildGenesisBlock wrote SYS_KEY_CURRENT_NUMBER=0

    auto genesisHeader = blockHeaderFactory->createBlockHeader();
    genesisHeader->setNumber(0);
    genesisHeader->setVersion(200);
    genesisHeader->calculateHash(*hashImpl);

    Error::Ptr commitError;
    baselineScheduler.commitBlock(genesisHeader,
        [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { commitError = std::move(error); });

    BOOST_REQUIRE(commitError);  // no execute → fails at the empty-results guard
    BOOST_CHECK_MESSAGE(commitError->errorCode() != scheduler::SchedulerError::InvalidBlockNumber,
        "genesis block 0 must not be rejected by the already-committed / continuity gate");
}

// FIB-101 guard: the fix above is narrow — for a normal block (number > 0) the
// already-committed gate must still reject a height at or below the ledger's
// current number. Here the ledger is at 10 and we try to commit 5.
BOOST_AUTO_TEST_CASE(alreadyCommittedNonGenesisBlockStillRejected)
{
    ledgerBlockNumber = 10;

    auto staleHeader = blockHeaderFactory->createBlockHeader();
    staleHeader->setNumber(5);
    staleHeader->setVersion(200);
    staleHeader->calculateHash(*hashImpl);

    Error::Ptr commitError;
    baselineScheduler.commitBlock(staleHeader,
        [&](Error::Ptr error, ledger::LedgerConfig::Ptr) { commitError = std::move(error); });

    BOOST_REQUIRE(commitError);
    BOOST_CHECK_EQUAL(commitError->errorCode(), scheduler::SchedulerError::InvalidBlockNumber);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace
