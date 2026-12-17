/**
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/testutils/faker/FakeBlock.h"
#include "bcos-framework/testutils/faker/FakeLedger.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-tars-protocol/protocol/BlockImpl.h"
#include "bcos-tars-protocol/protocol/TransactionImpl.h"
#include "bcos-tars-protocol/protocol/TransactionReceiptImpl.h"
#include <boost/test/unit_test.hpp>

using namespace bcos;
using namespace bcos::storage2;
using namespace bcos::executor_v1;

BOOST_AUTO_TEST_SUITE(LedgerMethodsTest)

BOOST_AUTO_TEST_CASE(sharedPersistedFlagDoesNotDropTransactionBody)
{
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto transaction = blockFactory->transactionFactory()->createTransaction(0,
        "0x1000000000000000000000000000000000000000", bcos::bytes{0x60}, "1", 1000, "chain0",
        "group0", 0);
    transaction->setStoreToBackend(true);
    auto block = std::make_shared<bcostars::protocol::BlockImpl>();
    block->appendTransaction(transaction);
    auto transactions = std::make_shared<protocol::ConstTransactions>();
    transactions->push_back(transaction);

    auto encoded = ledger::encodeBlockTransactionsForPersistence(block, transactions);
    BOOST_REQUIRE_EQUAL(encoded.size(), 1U);
    BOOST_CHECK(!encoded.front().encoded.empty());
    BOOST_CHECK_EQUAL(encoded.front().hash, transaction->hash());
    BOOST_CHECK_EQUAL(encoded.front().tx, transaction.get());
}

BOOST_AUTO_TEST_CASE(prewriteDedupsPersistedTransactionsOnFifoPath)
{
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger =
        std::make_shared<bcos::test::FakeLedger>(blockFactory, 0, 0, 0, std::vector<bcos::bytes>{});
    auto block = blockFactory->createBlock();
    block->blockHeader()->setNumber(1);
    block->blockHeader()->calculateHash(*blockFactory->cryptoSuite()->hashImpl());

    auto persisted = blockFactory->transactionFactory()->createTransaction(0,
        "0x1000000000000000000000000000000000000000", bcos::bytes{0x60}, "1", 1000, "chain0",
        "group0", 0);
    persisted->setStoreToBackend(true);
    auto fresh = blockFactory->transactionFactory()->createTransaction(1,
        "0x1000000000000000000000000000000000000001", bcos::bytes{0x60}, "2", 1000, "chain0",
        "group0", 0);
    block->appendTransaction(persisted);
    block->appendTransaction(fresh);

    auto blockTxs = std::make_shared<protocol::ConstTransactions>();
    blockTxs->push_back(persisted);
    blockTxs->push_back(fresh);

    using Mutable = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    Mutable storage;
    task::syncWait(ledger::prewriteBlockToBuffer(*ledger, blockTxs, block, storage, std::nullopt,
        true, std::nullopt,
        /*writeAllTransactions=*/false));

    auto txKey = [](crypto::HashType const& hash) {
        return std::string(reinterpret_cast<char const*>(hash.data()), hash.size());
    };
    auto persistedRow = task::syncWait(
        storage2::readOne(storage, StateKey{ledger::SYS_HASH_2_TX, txKey(persisted->hash())}));
    auto freshRow = task::syncWait(
        storage2::readOne(storage, StateKey{ledger::SYS_HASH_2_TX, txKey(fresh->hash())}));
    BOOST_CHECK(!persistedRow);
    BOOST_REQUIRE(freshRow);
    BOOST_CHECK(persisted->storeToBackend());
    BOOST_CHECK(fresh->storeToBackend());
}

BOOST_AUTO_TEST_CASE(candidatePrewriteWritesAllTransactionsWithoutMarking)
{
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger =
        std::make_shared<bcos::test::FakeLedger>(blockFactory, 0, 0, 0, std::vector<bcos::bytes>{});
    auto sharedTx = blockFactory->transactionFactory()->createTransaction(0,
        "0x1000000000000000000000000000000000000000", bcos::bytes{0x60}, "1", 1000, "chain0",
        "group0", 0);

    auto txKey = [](crypto::HashType const& hash) {
        return std::string(reinterpret_cast<char const*>(hash.data()), hash.size());
    };
    auto makeBlock = [&](protocol::BlockNumber number) {
        auto block = blockFactory->createBlock();
        block->blockHeader()->setNumber(number);
        block->blockHeader()->calculateHash(*blockFactory->cryptoSuite()->hashImpl());
        block->appendTransaction(sharedTx);
        return block;
    };
    auto blockTxs = std::make_shared<protocol::ConstTransactions>();
    blockTxs->push_back(sharedTx);

    using Mutable = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    auto candidateA = std::make_unique<Mutable>();
    auto candidateB = std::make_unique<Mutable>();
    task::syncWait(ledger::prewriteBlockToBuffer(*ledger, blockTxs, makeBlock(1), *candidateA,
        std::nullopt, true, std::nullopt, /*writeAllTransactions=*/true));
    task::syncWait(ledger::prewriteBlockToBuffer(*ledger, blockTxs, makeBlock(2), *candidateB,
        std::nullopt, true, std::nullopt, /*writeAllTransactions=*/true));

    BOOST_CHECK(task::syncWait(
        storage2::readOne(*candidateA, StateKey{ledger::SYS_HASH_2_TX, txKey(sharedTx->hash())})));
    BOOST_CHECK(task::syncWait(
        storage2::readOne(*candidateB, StateKey{ledger::SYS_HASH_2_TX, txKey(sharedTx->hash())})));
    // Dropping one candidate must neither remove the other branch's body nor leave the
    // shared transaction marked as already persisted in the backend.
    candidateA.reset();
    BOOST_CHECK(task::syncWait(
        storage2::readOne(*candidateB, StateKey{ledger::SYS_HASH_2_TX, txKey(sharedTx->hash())})));
    BOOST_CHECK(!sharedTx->storeToBackend());
}

BOOST_AUTO_TEST_CASE(prewriteUsesParentTotals)
{
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger =
        std::make_shared<bcos::test::FakeLedger>(blockFactory, 0, 0, 0, std::vector<bcos::bytes>{});
    auto block = blockFactory->createBlock();
    block->blockHeader()->setNumber(1);
    block->blockHeader()->calculateHash(*blockFactory->cryptoSuite()->hashImpl());
    block->appendTransaction(blockFactory->transactionFactory()->createTransaction(0,
        "0x1000000000000000000000000000000000000000", bcos::bytes{0x60}, "1", 1000, "chain0",
        "group0", 0));
    auto receipt = std::make_shared<bcostars::protocol::TransactionReceiptImpl>();
    block->appendReceipt(receipt);

    using Mutable = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    Mutable storage;
    task::syncWait(ledger::prewriteBlockToBuffer(
        *ledger, nullptr, block, storage, std::nullopt, true, std::pair{5, 2}));

    auto total = task::syncWait(storage2::readOne(
        storage, StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_TOTAL_TRANSACTION_COUNT}));
    auto failed = task::syncWait(storage2::readOne(
        storage, StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_TOTAL_FAILED_TRANSACTION}));
    BOOST_REQUIRE(total);
    BOOST_REQUIRE(failed);
    BOOST_CHECK_EQUAL(total->get(), "6");
    BOOST_CHECK_EQUAL(failed->get(), "2");
}

BOOST_AUTO_TEST_CASE(prewriteEmptyBlockUsesParentTotals)
{
    auto blockFactory = bcos::test::createBlockFactory(bcos::test::createNormalCryptoSuite());
    auto ledger =
        std::make_shared<bcos::test::FakeLedger>(blockFactory, 0, 0, 0, std::vector<bcos::bytes>{});
    auto block = blockFactory->createBlock();
    block->blockHeader()->setNumber(1);
    block->blockHeader()->calculateHash(*blockFactory->cryptoSuite()->hashImpl());

    using Mutable = memory_storage::MemoryStorage<StateKey, StateValue,
        memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
    Mutable storage;

    // The legacy prewrite has already stamped the finalized counters into this layer.
    // The parent-relative override must replace them even when the block is empty.
    {
        storage::Entry staleTotal;
        staleTotal.set(std::string("1"));
        task::syncWait(storage2::writeOne(storage,
            StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_TOTAL_TRANSACTION_COUNT},
            std::move(staleTotal)));
        storage::Entry staleFailed;
        staleFailed.set(std::string("1"));
        task::syncWait(storage2::writeOne(storage,
            StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_TOTAL_FAILED_TRANSACTION},
            std::move(staleFailed)));
    }

    task::syncWait(ledger::prewriteBlockToBuffer(
        *ledger, nullptr, block, storage, std::nullopt, true, std::pair{5, 2}));

    auto total = task::syncWait(storage2::readOne(
        storage, StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_TOTAL_TRANSACTION_COUNT}));
    auto failed = task::syncWait(storage2::readOne(
        storage, StateKey{ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_TOTAL_FAILED_TRANSACTION}));
    BOOST_REQUIRE(total);
    BOOST_REQUIRE(failed);
    BOOST_CHECK_EQUAL(total->get(), "5");
    BOOST_CHECK_EQUAL(failed->get(), "2");
}

BOOST_AUTO_TEST_SUITE_END()
