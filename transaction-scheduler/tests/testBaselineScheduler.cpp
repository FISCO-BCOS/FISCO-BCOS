#include "SharedBaselineSchedulerMock.h"
#include "TrivialCheckpointStorage.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-crypto/interfaces/crypto/CommonType.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/protocol/Transaction.h"
#include "bcos-framework/storage/Entry.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/VersionedMultiLayerStorage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-framework/txpool/TxPoolInterface.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-tars-protocol/protocol/BlockFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockHeaderFactoryImpl.h"
#include "bcos-tars-protocol/protocol/BlockImpl.h"
#include "bcos-tars-protocol/protocol/TransactionFactoryImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptFactoryImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptImpl.h"
#include "bcos-task/Immediate.h"
#include <boost/test/unit_test.hpp>
#include <fakeit.hpp>
#include <future>

#include "bcos-protocol/TransactionSubmitResultFactoryImpl.h"

using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;
using namespace bcos::scheduler_v1;

using bcos::test::sharedmock::SharedBackendStorage;
using bcos::test::sharedmock::SharedCheckpointBackend;

// Helper: empty task returning no transactions
static bcos::task::Task<std::vector<bcos::protocol::Transaction::ConstPtr>> emptyTxsTask()
{
    co_return std::vector<bcos::protocol::Transaction::ConstPtr>{};
}

template <class Storage>
class TestBaselineSchedulerFixture
{
public:
    TestBaselineSchedulerFixture()
      : cryptoSuite(std::make_shared<bcos::crypto::CryptoSuite>(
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
        checkpointBackend(backendStorage),
        multiLayerStorage(checkpointBackend),
        baselineScheduler(multiLayerStorage, mockScheduler, mockExecutor, *blockFactory,
            mockLedger.get(), mockTxPool.get(), *transactionSubmitResultFactory, *hashImpl)
    {
        // Shared mock configuration (SharedBaselineSchedulerMock.h): the version-99
        // timestamp probe and log-carrying receipts this file's mocks used to provide;
        // the trivial getLedgerConfig stub behaviour (default Features).
        mockExecutor.m_checkTimestamp99 = true;
        mockScheduler.m_receiptsWithLogs = true;
        bcos::test::sharedmock::g_stubFeatures = ledger::Features{};
        // Guard against a future edit silently weakening the switch-gated mock
        // assertions (the timestamp probe only runs with the switches on).
        BOOST_REQUIRE(mockExecutor.m_checkTimestamp99);
        BOOST_REQUIRE(mockScheduler.m_receiptsWithLogs);

        // Ledger: prewriteBlock => successful coroutine
        fakeit::When(Method(mockLedger, prewriteBlock))
            .AlwaysDo(
                [](bcos::storage::StorageInterface::Ptr, bcos::protocol::ConstTransactionsPtr,
                    bcos::protocol::Block::ConstPtr, bool, std::optional<bcos::crypto::HashType>,
                    bool) -> task::Task<std::string> { co_return std::string{}; });
        // Ledger: storeTransactionsAndReceipts => no error
        fakeit::When(Method(mockLedger, storeTransactionsAndReceipts))
            .AlwaysDo([](bcos::protocol::ConstTransactionsPtr,
                          bcos::protocol::Block::ConstPtr) -> bcos::Error::Ptr { return nullptr; });

        // TxPool: getTransactions => empty list
        using HashView =
            ::ranges::any_view<bcos::h256, ::ranges::category::mask | ::ranges::category::sized>;
        fakeit::When(Method(mockTxPool, getTransactions)).AlwaysDo([](HashView) {
            return emptyTxsTask();
        });
    }

    void writeBlock(bcos::protocol::BlockNumber number, int64_t timestamp)
    {
        auto block = std::make_shared<bcostars::protocol::BlockImpl>();
        auto blockHeader = block->blockHeader();
        blockHeader->setNumber(number);
        blockHeader->setVersion(200);
        blockHeader->setTimestamp(timestamp);
        blockHeader->calculateHash(*hashImpl);
        writeBlock(block);
    }

    void writeBlock(std::shared_ptr<bcostars::protocol::BlockImpl> block)
    {
        auto blockHeader = block->blockHeader();
        task::syncWait(ledger::prewriteBlockRows(mockLedger.get(),
            std::make_shared<bcos::protocol::ConstTransactions>(), block, false, backendStorage));
        bytes headerBuffer;
        blockHeader->encode(headerBuffer);

        storage::Entry number2HeaderEntry;
        number2HeaderEntry.set(std::move(headerBuffer));
        task::syncWait(storage2::writeOne(backendStorage,
            StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(blockHeader->number())},
            std::move(number2HeaderEntry)));
    }

    bcos::crypto::CryptoSuite::Ptr cryptoSuite;
    std::shared_ptr<bcostars::protocol::BlockHeaderFactoryImpl> blockHeaderFactory;
    std::shared_ptr<bcostars::protocol::TransactionFactoryImpl> transactionFactory;
    std::shared_ptr<bcostars::protocol::TransactionReceiptFactoryImpl> receiptFactory;
    std::shared_ptr<bcostars::protocol::BlockFactoryImpl> blockFactory;
    std::shared_ptr<protocol::TransactionSubmitResultFactoryImpl> transactionSubmitResultFactory;

    SharedBackendStorage backendStorage;
    SharedCheckpointBackend checkpointBackend;

    crypto::Hash::Ptr hashImpl = std::make_shared<bcos::crypto::Keccak256>();

    bcos::test::sharedmock::SharedMockScheduler mockScheduler;
    // FakeIt mocks for ledger and txpool
    fakeit::Mock<bcos::ledger::LedgerInterface> mockLedger;
    fakeit::Mock<bcos::txpool::TxPoolInterface> mockTxPool;
    Storage multiLayerStorage;
    bcos::test::sharedmock::SharedMockExecutor mockExecutor;
    // Resets the shared g_stubFeatures at fixture teardown (SharedBaselineSchedulerMock.h).
    bcos::test::sharedmock::ScopedStubFeatures m_featuresGuard;
    bcos::test::sharedmock::SharedBaselineSchedulerFor<Storage> baselineScheduler;
};

BOOST_AUTO_TEST_SUITE(TestBaselineScheduler)

BOOST_FIXTURE_TEST_CASE_TEMPLATE(scheduleBlock, Storage, bcos::test::sharedmock::SharedStorageTypes,
    TestBaselineSchedulerFixture<Storage>)
{
    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto blockHeader = block->blockHeader();
    auto blockNumber = 500;
    blockHeader->setNumber(blockNumber);
    blockHeader->setVersion(200);
    blockHeader->calculateHash(*this->hashImpl);
    this->writeBlock(block);

    // Prepare a transaction
    bcos::bytes input;
    block->appendTransaction(this->transactionFactory->createTransaction(
        0, "to", input, "12345", 100, "chain", "group", 0));
    block->appendTransaction(this->transactionFactory->createTransaction(
        0, "to", input, "12346", 100, "chain", "group", 0));

    std::promise<void> end;
    this->baselineScheduler.executeBlock(block, false,
        [&](bcos::Error::Ptr&& error, bcos::protocol::BlockHeader::Ptr&& blockHeader,
            bool sysBlock) {
            BOOST_CHECK(!error);
            BOOST_CHECK(blockHeader);
            BOOST_CHECK(!sysBlock);
            BOOST_TEST(blockHeader->gasUsed() == 200);

            task::syncWait([&]() -> task::Task<void> {
                auto view = this->baselineScheduler.pendingView();

                auto blockHash =
                    co_await ledger::getBlockHash(view, blockHeader->number(), ledger::fromStorage);
                BOOST_CHECK_EQUAL(blockHash.value(), blockHeader->hash());

                auto blockNumber =
                    co_await ledger::getBlockNumber(view, blockHeader->hash(), ledger::fromStorage);
                BOOST_CHECK_EQUAL(blockNumber.value(), blockHeader->number());
            }());

            for (auto receipt : block->receipts())
            {
                auto logsSpan = receipt->logEntries();
                std::vector<bcos::protocol::LogEntry> logs{logsSpan.begin(), logsSpan.end()};
                auto expectedBloom = bcos::getLogsBloom(logs);

                auto actualView = receipt->logsBloom();
                BOOST_CHECK_EQUAL_COLLECTIONS(expectedBloom.begin(), expectedBloom.end(),
                    actualView.begin(), actualView.end());
            }

            end.set_value();
        });

    end.get_future().get();
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE(sameBlock, Storage, bcos::test::sharedmock::SharedStorageTypes,
    TestBaselineSchedulerFixture<Storage>)
{
    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto blockHeader = block->blockHeader();
    auto blockNumber = 500;
    blockHeader->setNumber(blockNumber);
    blockHeader->setVersion(200);
    blockHeader->calculateHash(*this->hashImpl);
    this->writeBlock(block);

    // Prepare a transaction
    bcos::bytes input;
    block->appendTransaction(this->transactionFactory->createTransaction(
        0, "to", input, "12345", 100, "chain", "group", 0));

    std::promise<bcos::Error::Ptr> end;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    this->baselineScheduler.executeBlock(block, false,
        [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr blockHeader, bool sysBlock) {
            BOOST_CHECK(!error);
            BOOST_CHECK(blockHeader);
            BOOST_CHECK(!sysBlock);

            executedHeader = blockHeader;
            end.set_value(error);
        });
    auto error = end.get_future().get();
    BOOST_CHECK(!error);

    std::promise<bcos::Error::Ptr> end2;
    this->baselineScheduler.executeBlock(block, false,
        [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr blockHeader, bool sysBlock) {
            BOOST_CHECK(!error);
            BOOST_CHECK(blockHeader);
            BOOST_CHECK(!sysBlock);

            BOOST_CHECK_EQUAL(blockHeader.get(), executedHeader.get());
            BOOST_CHECK_EQUAL(blockHeader->hash(), executedHeader->hash());
            BOOST_CHECK_EQUAL(blockHeader->number(), executedHeader->number());
            end2.set_value(error);
        });
    auto error2 = end2.get_future().get();
    BOOST_CHECK(!error2);
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE(resultCache, Storage, bcos::test::sharedmock::SharedStorageTypes,
    TestBaselineSchedulerFixture<Storage>)
{
    std::vector<protocol::Block::Ptr> blocks;
    protocol::BlockHeader::Ptr previousHeader;

    for (auto i = 100; i < 110; ++i)
    {
        auto block = blocks.emplace_back(std::make_shared<bcostars::protocol::BlockImpl>());
        auto blockHeader = block->blockHeader();
        blockHeader->setNumber(i);
        blockHeader->setVersion(200);
        if (previousHeader)
        {
            blockHeader->setParentInfo({previousHeader->number(), previousHeader->hash()});
        }
        blockHeader->calculateHash(*this->hashImpl);
        bcos::bytes input;
        block->appendTransaction(this->transactionFactory->createTransaction(
            0, "to", input, "12345", 100, "chain", "group", 0));

        this->writeBlock(std::dynamic_pointer_cast<bcostars::protocol::BlockImpl>(block));

        protocol::BlockHeader::Ptr executedHeader;
        this->baselineScheduler.executeBlock(block, false,
            [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr gotBlockHeader,
                bool sysBlock) {
                BOOST_CHECK(!error);
                BOOST_CHECK(gotBlockHeader);
                BOOST_CHECK(!sysBlock);
                executedHeader = std::move(gotBlockHeader);
            });
        BOOST_REQUIRE(executedHeader);
        previousHeader = std::move(executedHeader);
    }

    // Try get same block
    for (auto& block : blocks)
    {
        this->baselineScheduler.executeBlock(block, false,
            [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr gotBlockHeader,
                bool sysBlock) {
                BOOST_CHECK(!error);
                BOOST_CHECK_EQUAL(gotBlockHeader->number(), block->blockHeader()->number());
            });
    }

    // Try smaller block
    auto smallBlock = std::make_shared<bcostars::protocol::BlockImpl>();
    auto smallBlockHeader = smallBlock->blockHeader();
    smallBlockHeader->setNumber(99);
    smallBlockHeader->setVersion(200);
    smallBlockHeader->calculateHash(*this->hashImpl);
    bcos::bytes input;
    smallBlock->appendTransaction(this->transactionFactory->createTransaction(
        0, "to", input, "12345", 100, "chain", "group", 0));

    this->baselineScheduler.executeBlock(smallBlock, false,
        [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr gotBlockHeader,
            bool sysBlock) {
            BOOST_CHECK(error);
            BOOST_CHECK(error->errorCode() == bcos::scheduler::SchedulerError::InvalidBlockNumber);
        });

    // Try Bigger block
    auto bigBlock = std::make_shared<bcostars::protocol::BlockImpl>();
    auto bigBlockHeader = bigBlock->blockHeader();
    bigBlockHeader->setNumber(111);
    bigBlockHeader->setVersion(200);
    bigBlockHeader->calculateHash(*this->hashImpl);
    bigBlock->appendTransaction(this->transactionFactory->createTransaction(
        0, "to", input, "12345", 100, "chain", "group", 0));

    this->baselineScheduler.executeBlock(bigBlock, false,
        [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr gotBlockHeader,
            bool sysBlock) {
            BOOST_CHECK(error);
            BOOST_CHECK(error->errorCode() == bcos::scheduler::SchedulerError::InvalidBlockNumber);
        });

    // Try expect block
    {
        auto expectBlock = std::make_shared<bcostars::protocol::BlockImpl>();
        auto expectBlockHeader = expectBlock->blockHeader();
        auto blockNumber = 110;
        expectBlockHeader->setNumber(blockNumber);
        expectBlockHeader->setVersion(200);
        BOOST_REQUIRE(previousHeader);
        expectBlockHeader->setParentInfo({previousHeader->number(), previousHeader->hash()});
        expectBlockHeader->calculateHash(*this->hashImpl);
        expectBlock->appendTransaction(this->transactionFactory->createTransaction(
            0, "to", input, "12345", 100, "chain", "group", 0));
        this->writeBlock(expectBlock);

        this->baselineScheduler.executeBlock(expectBlock, false,
            [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr gotBlockHeader,
                bool sysBlock) { BOOST_CHECK(!error); });
    }
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE(emptyBlock, Storage, bcos::test::sharedmock::SharedStorageTypes,
    TestBaselineSchedulerFixture<Storage>)
{
    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto blockHeader = block->blockHeader();
    auto blockNumber = 111;
    blockHeader->setNumber(blockNumber);
    blockHeader->setVersion(200);
    blockHeader->calculateHash(*this->hashImpl);
    this->writeBlock(block);

    this->baselineScheduler.executeBlock(block, false,
        [&](bcos::Error::Ptr error, bcos::protocol::BlockHeader::Ptr gotBlockHeader,
            bool sysBlock) {
            BOOST_CHECK(!error);
            BOOST_CHECK(gotBlockHeader);
            BOOST_CHECK(!sysBlock);

            BOOST_CHECK_EQUAL(blockHeader->txsRoot(), bcos::crypto::HashType{});
            BOOST_CHECK_EQUAL(blockHeader->receiptsRoot(), bcos::crypto::HashType{});
            BOOST_CHECK_EQUAL(blockHeader->stateRoot(), bcos::crypto::HashType{});
        });
}

BOOST_FIXTURE_TEST_CASE_TEMPLATE(call, Storage, bcos::test::sharedmock::SharedStorageTypes,
    TestBaselineSchedulerFixture<Storage>)
{
    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    auto blockHeader = block->blockHeader();
    blockHeader->setNumber(111);
    blockHeader->setVersion(200);
    blockHeader->setTimestamp(10088);
    blockHeader->calculateHash(*this->hashImpl);
    task::syncWait(ledger::prewriteBlockRows(this->mockLedger.get(),
        std::make_shared<bcos::protocol::ConstTransactions>(), block, false, this->backendStorage));
    bytes headerBuffer;
    blockHeader->encode(headerBuffer);

    storage::Entry number2HeaderEntry;
    number2HeaderEntry.set(std::move(headerBuffer));
    task::syncWait(storage2::writeOne(this->backendStorage,
        StateKey{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(blockHeader->number())},
        std::move(number2HeaderEntry)));

    task::syncWait(storage2::writeOne(this->backendStorage,
        StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER},
        storage::Entry{std::to_string(blockHeader->number())}));

    bcos::bytes input;
    auto transaction = this->transactionFactory->createTransaction(
        99, "to", input, "12345", 100, "chain", "group", 0);

    std::promise<void> end;
    this->baselineScheduler.call(
        transaction, [&](Error::Ptr&& error, protocol::TransactionReceipt::Ptr&& receipt) {
            BOOST_CHECK(!error);
            end.set_value();
        });

    end.get_future().get();
}

BOOST_AUTO_TEST_SUITE_END()
