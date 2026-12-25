#pragma once

// Implementation of BaselineScheduler.h — the member definitions and the heavy
// include set they need. Include this header ONLY where a BaselineScheduler
// specialization is actually instantiated (the explicit-instantiation TU in
// libinitializer, and unit tests that define their own mock template arguments).
// Everything else should include BaselineScheduler.h alone.
//
// Two notes on the out-of-line design:
//  - A TU that includes this header AND references a specialization that has an
//    extern template declaration (the production ones in BaselineSchedulerInitializer.h,
//    the test ones in SharedBaselineSchedulerMock.h / FullChainFixture.h) must make sure
//    the corresponding extern template declaration is visible, or it will instantiate
//    its own copy — wasteful but harmless; the reverse (extern template declared,
//    explicit instantiation TU missing from the binary) is a link error.
//  - Inlining: all 21 members are out-of-line now, but the production entry points
//    (executeBlock/commitBlock/call/callAtBlock) are SchedulerInterface virtuals whose
//    call sites already dispatch through the vtable, and the coroutine bodies
//    (coExecuteBlock/coCommitBlock) share the instantiation TU with their wrappers and
//    remain TU-inlineable — so this split costs no devirtualization/inlining in
//    practice. Revisit only if a direct (non-virtual) hot call site appears.

#include "BaselineScheduler.h"

#include "BaselineSchedulerMPTHelpers.h"
#include "EthereumBlockVerifier.h"
#include "HistoricalCallStorage.h"
#include "StorageChainViews.h"
#include "bcos-crypto/interfaces/crypto/Hash.h"
#include "bcos-crypto/merkle/Merkle.h"
#include "bcos-executor/src/Common.h"
#include "bcos-framework/dispatcher/SchedulerTypeDef.h"
#include "bcos-framework/executor/PrecompiledTypeDef.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/protocol/Block.h"
#include "bcos-framework/protocol/BlockFactory.h"
#include "bcos-framework/protocol/BlockHeader.h"
#include "bcos-framework/protocol/Protocol.h"
#include "bcos-framework/protocol/TransactionReceiptNormalize.h"
#include "bcos-framework/protocol/TransactionSubmitResultFactory.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-framework/txpool/TxPoolInterface.h"
#include "bcos-ledger/mpt/Errors.h"
#include "bcos-ledger/mpt/EthereumBlockRoots.h"
#include "bcos-ledger/mpt/MPTBuilder.h"
#include "bcos-ledger/mpt/StateRoots.h"
#include "bcos-ledger/mpt/ViewNodeStorage.h"
#include "bcos-task/TBBWait.h"
#include "bcos-task/Wait.h"
#include "bcos-utilities/Bloom.h"
#include "bcos-utilities/ITTAPI.h"
#include <bcos-framework/storage2/StorageTreeErrors.h>
#include <fmt/format.h>
#include <oneapi/tbb/blocked_range.h>
#include <oneapi/tbb/parallel_invoke.h>
#include <oneapi/tbb/parallel_pipeline.h>
#include <oneapi/tbb/task_arena.h>
#include <boost/atomic.hpp>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/throw_exception.hpp>
#include <algorithm>
#include <evmone/vm.hpp>
#include <iterator>
#include <range/v3/view/enumerate.hpp>
#include <range/v3/view/indirect.hpp>
#include <ranges>

namespace bcos::scheduler_v1
{

h256 calculateReceiptRoot(
    std::ranges::range auto const& receipts, protocol::Block& block, crypto::Hash const& hashImpl)
{
    h256 receiptRoot;

    bcos::crypto::merkle::Merkle merkle(hashImpl.hasher());
    auto hashesRange = receipts | std::ranges::views::transform(
                                      [](const auto& receipt) { return receipt->hash(); });

    if (!std::ranges::empty(hashesRange))
    {
        std::vector<bcos::h256> merkleTrie;
        merkle.generateMerkle(hashesRange, merkleTrie);
        receiptRoot = *std::ranges::rbegin(merkleTrie);
    }

    return receiptRoot;
}

/// The Ethereum receipts trie root (receiptsRoot) for executor_version >= 2 chains is
/// ledger::mpt::calculateEthereumReceiptsRoot (bcos-ledger/mpt/EthereumBlockRoots.h), shared
/// with EthereumBlockVerifier and EngineServiceImpl::buildPayload. It must be computed AFTER
/// finishExecute's receipt-processing phase (it reads cumulativeGasUsed + logsBloom, which
/// that phase fills). Empty -> emptyRootHash().

/**
 * @brief Finishes the execution of a transaction and updates the block header and block.
 *
 * @param storage The storage object used to store the transaction receipts.
 * @param receipts The range of transaction receipts to be stored.
 * @param blockHeader The original block header.
 * @param newBlockHeader The updated block header.
 * @param newBlock The updated block.
 * @param hashImpl The hash implementation used to calculate the block hash.
 * @param executorVersion The chain's executor version: >= ETHEREUM_EXECUTOR_VERSION selects the
 *        Ethereum-compatible roots (txsRoot/receiptsRoot trie roots, emptyRootHash() for empty
 *        blocks); lower versions keep the legacy Merkle roots byte-identical (no behaviour
 *        change on legacy chains).
 */
task::Task<void> finishExecute(auto& storage, std::ranges::range auto receipts,
    protocol::BlockHeader& newBlockHeader, protocol::Block& block,
    std::ranges::input_range auto transactions, bool& sysBlock, crypto::Hash const& hashImpl,
    ledger::Features const& features, int executorVersion, std::optional<h256> mptStateRoot = {})
{
    ittapi::Report finishReport(ittapi::ITT_DOMAINS::instance().BASELINE_SCHEDULER,
        ittapi::ITT_DOMAINS::instance().FINISH_EXECUTE);
    u256 totalGasUsed;
    h256 transactionRoot;
    h256 stateRoot;
    h256 receiptRoot;

    // Ethereum-compatible roots for the pure-Ethereum executor (v2): the tx trie is committed
    // over each transaction's EIP-2718 wire bytes and the receipt trie over EthReceipt RLP
    // (empty blocks get emptyRootHash()). Legacy executors keep the Merkle roots unchanged.
    // ETHEREUM_EXECUTOR_VERSION is a PRE-RELEASE gate — see its doc comment in
    // bcos-framework/ledger/LedgerConfig.h (must be feature-flagged before release).
    const bool ethereumRoots = executorVersion >= ledger::ETHEREUM_EXECUTOR_VERSION;

    tbb::parallel_invoke(
        [&]() {
            transactionRoot = ethereumRoots ? calculateEthereumTransactionRoot(block) :
                                              calculateTransactionRoot(block, hashImpl);
        },
        [&]() {
            // When the block was built with an Ethereum MPT root (shouldBuildMPT), the header
            // commits to it verbatim and the legacy XOR fold is skipped; with no MPT root the
            // XOR arm below is byte-identical to the pre-MPT behavior.
            if (mptStateRoot)
            {
                stateRoot = *mptStateRoot;
                return;
            }
            stateRoot = task::tbb::syncWait(
                calculateStateRoot(storage, block.blockHeader()->version(), hashImpl, features));
        },
        [&]() {
            block.clearReceipts();
            totalGasUsed = protocol::normalizeReceipts(receipts);
            auto transactionIt = std::ranges::begin(transactions);
            auto const transactionEnd = std::ranges::end(transactions);
            for (auto const& receipt : receipts)
            {
                // one DEBUG line per tx (the handbook's TxExecuted stage, baseline lane)
                if (transactionIt != transactionEnd)
                {
                    BASELINE_SCHEDULER_LOG(DEBUG)
                        << LOG_DESC("TxExecuted")
                        << LOG_KV("tx", (*transactionIt)->hash().abridged())
                        << LOG_KV("number", block.blockHeader()->number())
                        << LOG_KV("status", receipt->status())
                        << LOG_KV("gasUsed", receipt->gasUsed());
                    ++transactionIt;
                }
                block.appendReceipt(receipt);
            }
        },
        [&]() {
            sysBlock = std::ranges::any_of(transactions, [](auto const& transaction) {
                return precompiled::contains(
                    bcos::precompiled::c_systemTxsAddress, transaction->to());
            });
        });

    // The Ethereum receipts trie root reads cumulativeGasUsed + logsBloom, which the receipt
    // processing branch above fills — so it is computed strictly AFTER that branch. The legacy
    // Merkle arm is unaffected by the move (receipt->hash() is cached by the executor and the
    // finishExecute mutations never clear dataHash), keeping legacy output identical.
    receiptRoot = ethereumRoots ?
                      ledger::mpt::calculateEthereumReceiptsRoot(receipts, transactions) :
                      calculateReceiptRoot(receipts, block, hashImpl);

    newBlockHeader.setGasUsed(totalGasUsed);
    newBlockHeader.setTxsRoot(transactionRoot);
    newBlockHeader.setStateRoot(stateRoot);
    newBlockHeader.setReceiptsRoot(receiptRoot);
    newBlockHeader.calculateHash(hashImpl);

    // 写入blocknumber和blockhash供getBlockHash()使用
    // Write the blocknumber and blockhash for getBlockHash() to use
    auto blockNumberStr = boost::lexical_cast<std::string>(newBlockHeader.number());
    auto blockHash = newBlockHeader.hash();

    storage::Entry hashEntry;
    hashEntry.set(blockHash.asBytes());
    co_await storage2::writeOne(storage,
        executor_v1::StateKey{ledger::SYS_NUMBER_2_HASH, blockNumberStr}, std::move(hashEntry));

    storage::Entry hash2NumberEntry;
    hash2NumberEntry.set(blockNumberStr);
    co_await storage2::writeOne(storage,
        executor_v1::StateKey{
            ledger::SYS_HASH_2_NUMBER, bcos::concepts::bytebuffer::toView(blockHash)},
        hash2NumberEntry);

    // The executed header itself, under the same key commit's prewrite uses — written at
    // execute time for the same reason as the two hash mappings above: the NEXT block's
    // execution reads its parent's header (stateRoot for the MPT parent root) through the
    // view while the parent is still pending. Commit overwrites this row with the
    // consensus-SIGNED encoding in the same WriteBatch — the commit merge lands the
    // block's layer before prewriteStorage, so the signed version wins in the backend.
    //
    // Both conditions are load-bearing:
    //  - MPT blocks only. buildMPTStateRoot reads a parent header exactly when the parent
    //    itself built an MPT root, so publishing headers for XOR blocks would buy nothing
    //    and leave every legacy chain's execute path carrying an extra row;
    //  - never block 0. Unlike the two hash mappings above, the genesis header row has an
    //    owner: Ledger::buildGenesisBlock writes it at chain init, and coCommitBlock skips
    //    prewriteBlockToBuffer for block 0 (isSysContractDeploy), so nothing would overwrite
    //    an execute-time row — the sys-contract-deploy header (its own gasUsed, hash, empty
    //    sealer/parentInfo) would replace the chain's genesis header on disk.
    if (mptStateRoot)
    {
        // Shared with the engine service (BaselineSchedulerMPTHelpers.h); it no-ops at
        // block 0, which the comment above explains is load-bearing for genesis.
        co_await scheduler_v1::publishPendingBlockHeaderForMPT(storage, newBlockHeader);
    }
}

template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
task::Task<ledger::mpt::MPTDeltaLayer>
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::buildMPTStateRoot(
    typename MultiLayerStorage::ViewType& view, protocol::BlockHeader const& blockHeader,
    ledger::LedgerConfig const& ledgerConfig)
{
    // Single source (BaselineSchedulerMPTHelpers.h): the parent-root rule, the ViewNodeStorage
    // wiring and the l2Mode derivation are shared with the engine service.
    // trackRefCounts: skip the per-hash refCountDeltas tally when the commit observer does not
    // count references (NoopCommitObserver — pruning not configured): the delta's consumers then
    // never read the map, and the execute path pays nothing for it. The execute path reads the
    // cached m_trackRefCounts flag rather than the observer pointer, so it needs no
    // synchronization against resetMPTCommitObserver's stop()-time write beyond the atomic flag
    // itself.
    co_return co_await scheduler_v1::buildMPTStateRootForView(view, blockHeader, ledgerConfig,
        m_blockFactory.get(), m_trackRefCounts.load(std::memory_order_relaxed));
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
typename MultiLayerStorage::ViewType
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::pendingView(bool makeMutable)
{
    return pendingViewWithParent(makeMutable).view;
}

template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
typename BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::PendingExecutionView
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::pendingViewWithParent(
    bool makeMutable)
{
    if constexpr (VersionedStorage<MultiLayerStorage>)
    {
        std::unique_lock resultsLock(m_resultsMutex);
        if (!m_results.empty())
        {
            if (makeMutable)
            {
                auto parent = m_results.front()->m_executedBlockHeader->hash();
                auto snapshot = m_multiLayerStorage.get().activeViewSnapshot(parent);
                if (!snapshot)
                {
                    BOOST_THROW_EXCEPTION(storage2::UnknownStorageNodeError{});
                }
                snapshot->view.newMutable();
                return PendingExecutionView{parent, std::move(snapshot->view), snapshot->generation,
                    snapshot->root, snapshot->rootInitialized};
            }

            // Read-only lookups are availability-sensitive and cannot repair the queue.
            // Choose the newest pending result that is still active, or fall back to the
            // finalized snapshot when the whole pending suffix has retired.
            for (auto const& result : m_results)
            {
                auto const parent = result->m_executedBlockHeader->hash();
                auto snapshot = m_multiLayerStorage.get().activeViewSnapshot(parent);
                if (!snapshot)
                {
                    continue;
                }
                return PendingExecutionView{parent, std::move(snapshot->view), snapshot->generation,
                    snapshot->root, snapshot->rootInitialized};
            }
        }
        resultsLock.unlock();

        auto snapshot = m_multiLayerStorage.get().finalizedViewSnapshot();
        if (!snapshot)
        {
            BOOST_THROW_EXCEPTION(storage2::UnknownStorageNodeError{});
        }
        if (makeMutable)
        {
            snapshot->view.newMutable();
        }
        return PendingExecutionView{std::nullopt, std::move(snapshot->view), snapshot->generation,
            snapshot->root, snapshot->rootInitialized};
    }
    else
    {
        auto view = m_multiLayerStorage.get().fork();
        if (makeMutable)
        {
            view.newMutable();
        }
        return PendingExecutionView{
            std::nullopt, std::move(view), std::nullopt, std::nullopt, false};
    }
}

template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
task::Task<std::tuple<bcos::Error::Ptr, bcos::protocol::BlockHeader::Ptr, bool>>
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::coExecuteBlock(
    bcos::protocol::Block::Ptr block, bool verify)
{
    ittapi::Report report(ittapi::ITT_DOMAINS::instance().BASELINE_SCHEDULER,
        ittapi::ITT_DOMAINS::instance().EXECUTE_BLOCK);
    try
    {
        auto blockHeader = block->blockHeader();
        BASELINE_SCHEDULER_LOG(INFO)
            << "Execute block: " << blockHeader->number() << " | " << verify << " | "
            << block->transactionsMetaDataSize() << " | " << block->transactionsSize();

        // Fast path: if the block has already been executed (consensus and sync
        // may both drive the same height), serve the cached result without
        // taking m_executeMutex. m_results is owned by m_resultsMutex.
        {
            std::unique_lock resultsLock(m_resultsMutex);
            if (!m_results.empty())
            {
                auto number = blockHeader->number();
                auto frontNumber = m_results.front()->m_executedBlockHeader->number();
                auto backNumber = m_results.back()->m_executedBlockHeader->number();
                if (number <= frontNumber && number >= backNumber)
                {
                    BASELINE_SCHEDULER_LOG(INFO)
                        << "Block has been executed, return result directly";
                    auto& result = m_results.at(frontNumber - number);
                    co_return {nullptr, result->m_executedBlockHeader, result->m_sysBlock};
                }
            }
        }

        // FIB-102: m_lastExecutedBlockNumber is owned by m_executeMutex; the
        // continuity check below must run while this lock is held to avoid
        // the write-here / read-elsewhere race that the original code had.
        auto executeLock = m_executeMutex.tryLock();
        if (!executeLock.owns_lock())
        {
            auto message = std::string{"Another block is executing!"};
            BASELINE_SCHEDULER_LOG(INFO) << message;
            co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidStatus, message),
                nullptr, false};
        }

        // FIB-102: TOCTOU re-check of the discontinuity condition under
        // m_executeMutex. Reads of m_lastExecutedBlockNumber happen here only.
        // Cache hits are already handled by the no-lock fast path above; this
        // branch only logs the cache window for diagnostics before returning
        // the discontinuity error.
        if (m_lastExecutedBlockNumber != -1 &&
            blockHeader->number() - m_lastExecutedBlockNumber != 1)
        {
            auto message = fmt::format("Discontinuous execute block number! expect: {} input: {}",
                m_lastExecutedBlockNumber + 1, blockHeader->number());
            BASELINE_SCHEDULER_LOG(INFO) << message;
            co_return {
                BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlockNumber, message),
                nullptr, false};
        }

        // FIB-103: Backpressure — refuse new executions when the pending-result
        // queue is at capacity, preventing unbounded growth of m_results /
        // view stack when commits stall or never arrive.
        static constexpr size_t MAX_PENDING_RESULTS = 16;
        {
            std::unique_lock resultsLock(m_resultsMutex);
            if (m_results.size() >= MAX_PENDING_RESULTS)
            {
                auto message =
                    fmt::format("Too many pending execution results: {}", m_results.size());
                BASELINE_SCHEDULER_LOG(WARNING) << message;
                co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidStatus, message),
                    nullptr, false};
            }
        }

        auto now = current();
        auto pending = pendingViewWithParent(true);
        auto view = std::move(pending.view);
        std::optional<bcos::h256> resolvedParentHash;
        if constexpr (VersionedStorage<MultiLayerStorage>)
        {
            auto const declaredParent = blockHeader->parentInfo().blockHash;
            if (pending.parent)
            {
                if (declaredParent != *pending.parent)
                {
                    BOOST_THROW_EXCEPTION(std::runtime_error{fmt::format(
                        "Block {} declares parent {} but the pending execution parent is {}",
                        blockHeader->number(), declaredParent.hex(), pending.parent->hex())});
                }
                resolvedParentHash = *pending.parent;
            }
            else
            {
                // No pending block: the first execution after startup/commit must extend
                // the backend's canonical head. When the backend has no head yet (fresh
                // chain/test storage), fall back to the declared parent as before. The
                // system-contract deploy block 0 is the bootstrap exception: it has no
                // parent and intentionally reuses the initial ledger height.
                if (!isSysContractDeploy(blockHeader->number()))
                {
                    auto const currentNumber =
                        co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
                    if (currentNumber >= 0)
                    {
                        if (blockHeader->number() != currentNumber + 1)
                        {
                            BOOST_THROW_EXCEPTION(std::runtime_error{
                                fmt::format("Block {} is not the canonical head {} + 1",
                                    blockHeader->number(), currentNumber)});
                        }
                        auto const canonicalHash =
                            co_await ledger::getBlockHash(view, currentNumber, ledger::fromStorage);
                        if (!canonicalHash || *canonicalHash != declaredParent)
                        {
                            BOOST_THROW_EXCEPTION(std::runtime_error{fmt::format(
                                "Block {} declares parent {} but the canonical head at {} is {}",
                                blockHeader->number(), declaredParent.hex(), currentNumber,
                                canonicalHash ? canonicalHash->hex() : std::string{"<missing>"})});
                        }
                    }
                }
                resolvedParentHash = declaredParent;
            }
        }
        auto transactions = co_await getTransactions(m_txpool.get(), *block);
        if (std::ranges::any_of(transactions, [](auto const& tx) { return tx == nullptr; }))
        {
            auto message = fmt::format(
                "Not found transactions in txpool for block: {}", blockHeader->number());
            BASELINE_SCHEDULER_LOG(ERROR) << message;
            co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlocks, message),
                nullptr, false};
        }
        auto ledgerConfig =
            co_await ledger::getLedgerConfig(view, blockHeader->number(), m_blockFactory.get());
        // Execute writes must land in the view's mutable layer: finishExecute
        // computes the state root from it and commit merges it into the backend.
        auto receipts = co_await m_schedulerImpl.get().executeBlock(view, m_executor.get(),
            *blockHeader, ::ranges::views::indirect(transactions), *ledgerConfig);

        // MPT state root (spec §5.6): built at EXECUTE time, not commit time — the block
        // header's stateRoot is set and hashed in finishExecute below and that hash is what
        // PBFT signs, so a commit-time build could never reach the header. The trie-node
        // rows land in this view's mutable layer (persisted by commit's merge
        // like any state row); the delta rides in ExecuteResult for the CommitObserver and
        // the next block's parent root.
        std::optional<ledger::mpt::MPTDeltaLayer> mptDelta;
        std::optional<h256> mptStateRoot;
        if (shouldBuildMPT(
                ledgerConfig->executorVersion(), ledgerConfig->features(), blockHeader->number()))
        {
            try
            {
                mptDelta.emplace(co_await buildMPTStateRoot(view, *blockHeader, *ledgerConfig));
                mptStateRoot = mptDelta->stateRoot;
            }
            catch (std::exception& e)
            {
                // No fallback to the XOR root: a silent state-root scheme switch is a
                // fork — a halted chain is diagnosable, a forked one is not. The
                // rethrow surfaces through coExecuteBlock's catch as an execute error.
                BASELINE_SCHEDULER_LOG(ERROR)
                    << "MPT state root build failed, refusing XOR fallback, block="
                    << blockHeader->number() << " | " << boost::diagnostic_information(e);
                if (blockHeader->number() == 1)
                {
                    // Block 1 is where a missing parent trie first bites on an Ethereum-lane
                    // chain: the genesis trie nodes ARE persisted with the genesis state
                    // (Ledger.cpp's ethLane prewrite, #5374), so a failure here means that
                    // prewrite
                    // did not run (e.g. a genesis written by a binary predating #5374). Name
                    // it instead of leaving operators to guess at a bare missing-node error
                    // from the trie core.
                    BASELINE_SCHEDULER_LOG(ERROR)
                        << "Block 1 build failure on an L2 chain: the genesis trie nodes are "
                           "missing from \"/mpt/\" storage — the genesis was likely written by "
                           "a binary that predates genesis node persistence (#5374)";
                }
                throw;
            }
        }

        auto executedBlockHeader =
            m_blockFactory.get().blockHeaderFactory()->populateBlockHeader(blockHeader);
        bool sysBlock = false;
        co_await finishExecute(mutableStorage(view), std::ranges::views::all(receipts),
            *executedBlockHeader, *block, std::ranges::views::all(transactions), sysBlock,
            m_hashImpl.get(), ledgerConfig->features(), ledgerConfig->executorVersion(),
            mptStateRoot);

        if (verify && (executedBlockHeader->hash() != blockHeader->hash()))
        {
            auto message = fmt::format("Sync block error, mismatch block hash: {} | {}",
                executedBlockHeader->hash().hex(), blockHeader->hash().hex());
            if (executedBlockHeader->stateRoot() != blockHeader->stateRoot())
            {
                message.append(fmt::format(", state root: {} | {}",
                    executedBlockHeader->stateRoot().hex(), blockHeader->stateRoot().hex()));
            }
            if (executedBlockHeader->txsRoot() != blockHeader->txsRoot())
            {
                message.append(fmt::format(", tx root: {} | {}",
                    executedBlockHeader->txsRoot().hex(), blockHeader->txsRoot().hex()));
            }
            if (executedBlockHeader->receiptsRoot() != blockHeader->receiptsRoot())
            {
                message.append(fmt::format(", receipt root: {} | {}",
                    executedBlockHeader->receiptsRoot().hex(), blockHeader->receiptsRoot().hex()));
            }
            BASELINE_SCHEDULER_LOG(ERROR) << message;

            co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlocks, message),
                nullptr, false};
        }

        auto executeResult = std::make_shared<ExecuteResult>(
            ExecuteResult{.m_transactions = std::make_shared<protocol::ConstTransactions>(
                              std::move(transactions)),
                .m_receipts = std::move(receipts),
                .m_executedBlockHeader = executedBlockHeader,
                .m_blockHash = executedBlockHeader->hash(),
                .m_parentHash = executedBlockHeader->parentInfo().blockHash,
                .m_block = std::move(block),
                .m_sysBlock = sysBlock,
                .m_mptDelta = std::move(mptDelta),
                .m_state = view.m_mutableStorage,
                .m_executeMs = static_cast<int64_t>(current() - now)});

        if constexpr (VersionedStorage<MultiLayerStorage>)
        {
            assert(resolvedParentHash.has_value());
            if (m_testBeforeRootInitializeHook)
            {
                m_testBeforeRootInitializeHook();
            }

            std::optional<uint64_t> expectedParentGeneration = pending.generation;
            if (!pending.parent)
            {
                if (pending.rootInitialized)
                {
                    // The root selected with the execution view must still be the canonical
                    // parent. If another writer published a different root, reject the stale
                    // result instead of resurrecting the old tree.
                    if (!pending.root.has_value() || *pending.root != *resolvedParentHash)
                    {
                        BOOST_THROW_EXCEPTION(storage2::StaleStorageParentError{});
                    }
                }
                else
                {
                    auto const initialized =
                        m_multiLayerStorage.get().tryInitializeFinalized(*resolvedParentHash);
                    if (!initialized)
                    {
                        BOOST_THROW_EXCEPTION(storage2::StaleStorageParentError{});
                    }
                    expectedParentGeneration = initialized;
                }
            }

            std::unique_lock resultsLock(m_resultsMutex);
            assert(m_results.size() < MAX_PENDING_RESULTS);
            // Enqueue first, then attach while holding m_resultsMutex so no reader observes
            // an attached-but-unqueued node. If the attach throws, undo only the queue
            // insertion; attach itself is strong.
            if (m_testBeforeResultEnqueueHook)
            {
                m_testBeforeResultEnqueueHook();
            }
            m_results.push_front(executeResult);
            try
            {
                m_multiLayerStorage.get().attach(executeResult->m_executedBlockHeader->hash(),
                    *resolvedParentHash, {executeResult->m_state}, expectedParentGeneration);
            }
            catch (...)
            {
                m_results.pop_front();
                throw;
            }
        }
        else
        {
            std::unique_lock resultsLock(m_resultsMutex);
            assert(m_results.size() < MAX_PENDING_RESULTS);
            m_multiLayerStorage.get().pushView(std::move(view));
            try
            {
                if (m_testBeforeResultEnqueueHook)
                {
                    m_testBeforeResultEnqueueHook();
                }
                m_results.push_front(std::move(executeResult));
            }
            catch (...)
            {
                m_multiLayerStorage.get().popFrontStorage();
                throw;
            }
        }
        // FIB-102: Update m_lastExecutedBlockNumber only after the queue write
        // succeeds. Owned by m_executeMutex (still held via executeLock).
        m_lastExecutedBlockNumber = blockHeader->number();

        BASELINE_SCHEDULER_LOG(INFO)
            << "Execute block finished: " << executedBlockHeader->number() << " | "
            << static_cast<protocol::BlockVersion>(executedBlockHeader->version())
            << " | blockHash: " << executedBlockHeader->hash()
            << " | stateRoot: " << executedBlockHeader->stateRoot()
            << " | txRoot: " << executedBlockHeader->txsRoot()
            << " | receiptRoot: " << executedBlockHeader->receiptsRoot()
            << " | gasUsed: " << executedBlockHeader->gasUsed() << " | sysBlock: " << sysBlock
            << " | elapsed: " << (current() - now) << "ms";

        co_return {nullptr, std::move(executedBlockHeader), sysBlock};
    }
    catch (std::exception& e)
    {
        auto message = fmt::format("Execute block failed! {}", boost::diagnostic_information(e));
        BASELINE_SCHEDULER_LOG(ERROR) << message;

        co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::UnknownError, message), nullptr,
            false};
    }
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
task::Task<std::tuple<Error::Ptr, ledger::LedgerConfig::Ptr>>
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::coCommitBlock(
    protocol::BlockHeader::Ptr header)
{
    ittapi::Report report(ittapi::ITT_DOMAINS::instance().BASELINE_SCHEDULER,
        ittapi::ITT_DOMAINS::instance().COMMIT_BLOCK);
    try
    {
        BASELINE_SCHEDULER_LOG(INFO) << "Commit block: " << header->number();

        // FIB-101: m_lastCommittedBlockNumber is owned by m_commitMutex; all
        // reads and writes happen below while we hold this lock.
        std::unique_lock commitLock(m_commitMutex, std::try_to_lock);
        if (!commitLock.owns_lock())
        {
            auto message = std::string{"Another block is committing!"};
            BASELINE_SCHEDULER_LOG(INFO) << message;

            co_return {
                BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidStatus, message), nullptr};
        }

        // FIB-101: The genesis system-contract deploy block (number 0) is
        // committed exactly once, during initSysContract() at node startup.
        // buildGenesisBlock() has already written current-number=0, so the
        // ledger bootstrap below reads 0 and the already-committed / continuity
        // checks would wrongly reject this legitimate genesis commit (0 <= 0,
        // and 0 - 0 != 1). Block 0 only ever reaches here at init, so skip the
        // bootstrap-anchored validation for it; m_lastCommittedBlockNumber is
        // still advanced to 0 after the merge succeeds below.
        if (!isSysContractDeploy(header->number()))
        {
            // FIB-101: Bootstrap from the ledger on the very first commit so
            // that continuity / already-committed checks are anchored correctly.
            if (m_lastCommittedBlockNumber == -1)
            {
                m_lastCommittedBlockNumber = co_await ledger::getCurrentBlockNumber(m_ledger.get());
            }

            // FIB-101: Reject blocks that have already been committed (out-of-order
            // or duplicate commits from concurrent consensus / sync paths).
            if (m_lastCommittedBlockNumber != -1 && header->number() <= m_lastCommittedBlockNumber)
            {
                auto message = fmt::format("Block already committed: {}! latest: {}",
                    header->number(), m_lastCommittedBlockNumber);

                BASELINE_SCHEDULER_LOG(INFO) << message;
                co_return {
                    BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlockNumber, message),
                    nullptr};
            }
            if (m_lastCommittedBlockNumber != -1 &&
                header->number() - m_lastCommittedBlockNumber != 1)
            {
                auto message = fmt::format("Discontinuous commit block number: {}! expect: {}",
                    header->number(), m_lastCommittedBlockNumber + 1);

                BASELINE_SCHEDULER_LOG(INFO) << message;
                co_return {
                    BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlockNumber, message),
                    nullptr};
            }
        }

        {
            std::unique_lock resultsLock(m_resultsMutex);
            if (m_results.empty())
            {
                auto message = std::string{"Unexpected empty results!"};
                BASELINE_SCHEDULER_LOG(INFO) << message;
                co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::UnknownError, message),
                    nullptr};
            }

            auto const& pending = *m_results.back();
            auto resultBlockNumber = pending.m_executedBlockHeader->number();
            if (resultBlockNumber != header->number())
            {
                auto message = fmt::format(
                    "Commit block does not match pending execution result: input: {} pending: "
                    "{}",
                    header->number(), resultBlockNumber);
                BASELINE_SCHEDULER_LOG(INFO) << message;
                co_return {
                    BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlockNumber, message),
                    nullptr};
            }
            if (pending.m_blockHash != header->hash() ||
                pending.m_parentHash != header->parentInfo().blockHash)
            {
                auto message = fmt::format(
                    "Commit block identity does not match pending execution result: input: {}/{} "
                    "pending: {}/{}",
                    header->number(), header->hash().hex(), pending.m_executedBlockHeader->number(),
                    pending.m_blockHash.hex());
                BASELINE_SCHEDULER_LOG(INFO) << message;
                co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlocks, message),
                    nullptr};
            }
        }

        auto now = current();
        std::shared_ptr<ExecuteResult> result;
        {
            std::unique_lock resultsLock(m_resultsMutex);
            result = m_results.back();
        }
        if constexpr (VersionedStorage<MultiLayerStorage>)
        {
            if (!isSysContractDeploy(header->number()) &&
                (!m_multiLayerStorage.get().contains(result->m_parentHash) ||
                    !m_multiLayerStorage.get().contains(result->m_blockHash)))
            {
                auto message = std::string{
                    "Pending execution result is no longer attached to the active storage tree"};
                BASELINE_SCHEDULER_LOG(INFO) << message;
                co_return {BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidStatus, message),
                    nullptr};
            }
        }

        Bloom logsBloom;
        for (auto& receipt : result->m_receipts)
        {
            orBloom(logsBloom, receipt->logsBloom());
        }
        result->m_block->setBlockHeader(header);
        result->m_block->setLogsBloom({logsBloom.data(), logsBloom.size()});

        // FIB-104: Single unified prewrite — header, hash mappings, nonces,
        // current block number, tx metadata, transactions, and receipts all
        // flow into prewriteStorage. The subsequent finalizeUpTo commit is
        // therefore atomic at the storage layer: either every piece of data
        // is visible after the merge, or none is. Replaces the previous
        // prewriteBlock + storeTransactionsAndReceipts pair (FIB-104.1).
        auto prewriteStorage = std::make_shared<typename MultiLayerStorage::MutableStorage>();
        auto const parentHash = result->m_parentHash;
        if (result->m_block->blockHeader()->number() != 0)
        {
            ittapi::Report report(ittapi::ITT_DOMAINS::instance().BASE_SCHEDULER,
                ittapi::ITT_DOMAINS::instance().SET_BLOCK);
            if constexpr (VersionedStorage<MultiLayerStorage>)
            {
                auto parentView = m_multiLayerStorage.get().viewAt(parentHash);
                if (!parentView)
                {
                    BOOST_THROW_EXCEPTION(storage2::UnknownStorageNodeError{});
                }
                auto const parentTotals =
                    co_await ledger::getTransactionCount(*parentView, ledger::fromStorage);
                co_await ledger::prewriteBlockToBuffer(m_ledger.get(), result->m_transactions,
                    result->m_block, *prewriteStorage, std::nullopt, true,
                    std::pair{parentTotals.total, parentTotals.failed},
                    /*writeAllTransactions=*/true);
            }
            else
            {
                co_await ledger::prewriteBlockToBuffer(
                    m_ledger.get(), result->m_transactions, result->m_block, *prewriteStorage);
            }
        }

        // The result remains available if finalization fails. m_resultsMutex is not held
        // across backend I/O; the successful result is removed only after its node lands.
        // MPT node persistence needs no code here: the block's trie-node rows were written
        // into its mutable layer at execute time as ordinary "/mpt/" state rows
        // (MPTNodeStorage.h), so the single backend commit below lands flat state and
        // trie nodes in one backend merge — one WriteBatch, one Write
        // (RocksDBStorage2::merge).
        //
        // MPT pruning (CommitObserver::coPreparePruneRows): the observer turns the block's
        // delta into the deletion keys of expired node rows (pruning keeps no metadata on
        // disk — its counts and queue are in memory — so the batch carries deletions only),
        // applied to prewriteStorage so they land in the SAME WriteBatch as the block data —
        // data and deletions can never diverge across a crash, and the deletion decision runs
        // here, under m_commitMutex, so it can
        // never race a concurrent commit reviving the node (F2 review fix: an earlier revision
        // deleted from the observer's private worker thread, which could remove a node a
        // concurrent block had just revived). The NoopCommitObserver default returns an empty
        // batch, so a node without pruning configured pays nothing here — and pays nothing on the
        // execute path either: buildMPTStateRoot skips the refCountDeltas tally unless the
        // observer's needsRefCountDeltas() says it counts references.
        // The observer is read ONCE per commit so coPreparePruneRows and onCommit below see
        // the same observer even if stop()'s reset lands mid-commit (impossible today — the
        // reset holds m_commitMutex, which this coroutine holds — but cheap insurance).
        auto const commitObserver = m_mptCommitObserver;
        if (result->m_mptDelta)
        {
            // The shared pre-commit hook (BaselineSchedulerMPTHelpers.h), also fired by the
            // engine services' commit paths: deletion keys of expired node rows land in
            // prewriteStorage, i.e. in the SAME WriteBatch as the block data.
            co_await prepareMPTPruneRows(
                *commitObserver, header->number(), *result->m_mptDelta, *prewriteStorage);
        }
        {
            ittapi::Report mergeReport(ittapi::ITT_DOMAINS::instance().BASE_SCHEDULER,
                ittapi::ITT_DOMAINS::instance().MERGE_STATE);
            if constexpr (VersionedStorage<MultiLayerStorage>)
            {
                // The prewrite (and the prune deletions it carries) stays out of the tree and
                // is merged only by this call. A failed finalization therefore leaves no
                // attached prewrite/prune layer that a retry would have to mutate or dedup.
                std::vector<typename MultiLayerStorage::LayerPtr> extraLayers{prewriteStorage};
                co_await m_multiLayerStorage.get().finalizeUpToWithExtraLayers(
                    result->m_blockHash, std::move(extraLayers));
            }
            else
            {
                co_await m_multiLayerStorage.get().mergeBackStorage(*prewriteStorage);
            }
        }

        // CommitObserver timing contract (CommitObserver.h): AFTER the block's WriteBatch
        // has landed and BEFORE m_lastCommittedBlockNumber advances, so the delta the
        // observer sees is exactly the persisted state. Only MPT blocks fire it. The
        // contract requires implementations not to throw and not to block; deliberately
        // no try/catch here — swallowing an observer bug would hide it forever.
        if (result->m_mptDelta)
        {
            commitObserver->onCommit(header->number(), *result->m_mptDelta);
        }

        {
            std::unique_lock resultsLock(m_resultsMutex);
            if (m_results.empty() || m_results.back()->m_blockHash != header->hash())
            {
                BOOST_THROW_EXCEPTION(
                    std::runtime_error("Pending execution result changed during commit!"));
            }
            m_results.pop_back();
        }
        result->m_state.reset();

        auto ledgerConfig = co_await ledger::getLedgerConfig(m_ledger.get());
        ledgerConfig->setHash(header->hash());

        // FIB-101: Advance the committed counter only after the merge succeeds.
        m_lastCommittedBlockNumber = header->number();

        BASELINE_SCHEDULER_LOG(INFO) << "Commit block finished: " << header->number()
                                     << " | elapsed: " << (current() - now) << "ms";
        if (bcos::BlockStat::enabled())
        {
            BASELINE_SCHEDULER_LOG(INFO)
                << METRIC << LOG_DESC("BlockStat") << LOG_KV("number", header->number())
                << LOG_KV("txs", result->m_receipts.size()) << LOG_KV("execMs", result->m_executeMs)
                << LOG_KV("commitMs", current() - now);
        }
        commitLock.unlock();

        m_asyncGroup.run([&, result = std::move(result), blockHash = ledgerConfig->hash(),
                             blockNumber = ledgerConfig->blockNumber()]() {
            ittapi::Report report(ittapi::ITT_DOMAINS::instance().BASELINE_SCHEDULER,
                ittapi::ITT_DOMAINS::instance().NOTIFY_RESULTS);

            auto submitResults =
                std::ranges::views::zip(
                    std::ranges::views::iota(0), *result->m_transactions, result->m_receipts) |
                std::ranges::views::transform(
                    [&](auto input) -> protocol::TransactionSubmitResult::Ptr {
                        auto&& [index, transaction, receipt] = input;

                        auto submitResult =
                            m_transactionSubmitResultFactory.get().createTxSubmitResult();
                        submitResult->setStatus(receipt->status());
                        submitResult->setTxHash(transaction->hash());
                        submitResult->setBlockHash(blockHash);
                        submitResult->setTransactionIndex(static_cast<int64_t>(index));
                        submitResult->setNonce(std::string(transaction->nonce()));
                        submitResult->setTransactionReceipt(receipt);
                        submitResult->setSender(std::string(transaction->sender()));
                        submitResult->setTo(std::string(transaction->to()));
                        submitResult->setType(transaction->type());

                        return submitResult;
                    }) |
                std::ranges::to<std::vector>();

            auto submitResultsPtr = std::make_shared<bcos::protocol::TransactionSubmitResults>(
                std::move(submitResults));
            m_blockNumberNotifier(blockNumber);
            m_transactionNotifier(
                blockNumber, std::move(submitResultsPtr), [](const Error::Ptr& error) {
                    if (error)
                    {
                        BASELINE_SCHEDULER_LOG(WARNING)
                            << "Push block notify error!" << boost::diagnostic_information(*error);
                    }
                });
        });

        co_return {Error::Ptr{}, std::move(ledgerConfig)};
    }
    catch (std::exception& e)
    {
        auto message = fmt::format("Commit block failed! {}", boost::diagnostic_information(e));
        BASELINE_SCHEDULER_LOG(ERROR) << message;

        co_return {
            BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::UnknownError, message), nullptr};
    }
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::BaselineScheduler(
    MultiLayerStorage& multiLayerStorage, SchedulerImpl& schedulerImpl, Executor& executor,
    protocol::BlockFactory& blockFactory, Ledger& ledger, txpool::TxPoolInterface& txPool,
    protocol::TransactionSubmitResultFactory& transactionSubmitResultFactory,
    crypto::Hash const& hashImpl)
  : m_multiLayerStorage(multiLayerStorage),
    m_schedulerImpl(schedulerImpl),
    m_executor(executor),
    m_blockFactory(blockFactory),
    m_ledger(ledger),
    m_txpool(txPool),
    m_transactionSubmitResultFactory(transactionSubmitResultFactory),
    m_hashImpl(hashImpl)
{}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::~BaselineScheduler() noexcept
{
    {
        std::unique_lock lock(m_traceMutex);
        m_traceStopping = true;
        m_traceDrained.wait(lock, [&] { return m_activeTraceCount == 0; });
    }
    m_asyncGroup.wait();
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::executeBlock(
    bcos::protocol::Block::Ptr block, bool verify,
    std::function<void(bcos::Error::Ptr, bcos::protocol::BlockHeader::Ptr, bool sysBlock)> callback)
{
    task::wait([](decltype(this) self, bcos::protocol::Block::Ptr block, bool verify,
                   decltype(callback) callback) -> task::Task<void> {
        std::apply(callback, co_await self->coExecuteBlock(std::move(block), verify));
    }(this, std::move(block), verify, std::move(callback)));
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::commitBlock(
    protocol::BlockHeader::Ptr header,
    std::function<void(Error::Ptr, ledger::LedgerConfig::Ptr)> callback)
{
    task::wait([](decltype(this) self, protocol::BlockHeader::Ptr blockHeader,
                   decltype(callback) callback) -> task::Task<void> {
        std::apply(callback, co_await self->coCommitBlock(std::move(blockHeader)));
    }(this, std::move(header), std::move(callback)));
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::status(
    [[maybe_unused]] std::function<void(Error::Ptr, bcos::protocol::Session::ConstPtr)> callback)
{
    callback({}, {});
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::call(
    protocol::Transaction::Ptr transaction,
    std::function<void(Error::Ptr, protocol::TransactionReceipt::Ptr)> callback)
{
    task::wait([](decltype(this) self, protocol::Transaction::Ptr transaction,
                   decltype(callback) callback) -> task::Task<void> {
        callback(nullptr, co_await self->coCallLatest(std::move(transaction)));
    }(this, std::move(transaction), std::move(callback)));
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
task::Task<protocol::TransactionReceipt::Ptr>
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::coCallLatest(
    protocol::Transaction::Ptr transaction)
{
    auto view = pendingView();
    view.newMutable();
    auto blockNumber = co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
    auto ledgerConfig = co_await ledger::getLedgerConfig(view, blockNumber, m_blockFactory.get());
    auto block =
        co_await ledger::getBlockData(view, blockNumber, ledger::HEADER, m_blockFactory.get());
    stampCallRevision(*ledgerConfig, *block->blockHeader());
    co_return co_await m_executor.get().executeTransaction(
        view, *block->blockHeader(), *transaction, 0, *ledgerConfig, true);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::callAtBlock(
    protocol::Transaction::Ptr transaction, protocol::BlockNumber blockNumber,
    std::function<void(Error::Ptr, protocol::TransactionReceipt::Ptr)> callback)
{
    task::wait([](decltype(this) self, protocol::Transaction::Ptr transaction,
                   protocol::BlockNumber blockNumber,
                   decltype(callback) callback) -> task::Task<void> {
        try
        {
            auto latestView = self->pendingView();
            auto latestNumber =
                co_await ledger::getCurrentBlockNumber(latestView, ledger::fromStorage);
            if (blockNumber > latestNumber)
            {
                callback(BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidBlockNumber,
                             fmt::format("eth_call: block {} does not exist (latest: {})",
                                 blockNumber, latestNumber)),
                    nullptr);
                co_return;
            }
            if (blockNumber == latestNumber)
            {
                callback(nullptr, co_await self->coCallLatest(std::move(transaction)));
                co_return;
            }
            auto ledgerConfig = co_await ledger::getLedgerConfig(
                latestView, blockNumber, self->m_blockFactory.get());
            if (ledgerConfig->executorVersion() < ledger::ETHEREUM_EXECUTOR_VERSION)
            {
                callback(BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidStatus,
                             fmt::format("eth_call: historical call at block {} requires the "
                                         "full-fidelity MPT of an Ethereum-lane chain "
                                         "(executor_version >= 2, scenario B); this chain's state "
                                         "at that block is not completely committed to an MPT",
                                 blockNumber)),
                    nullptr);
                co_return;
            }
            auto block = co_await ledger::getBlockData(
                latestView, blockNumber, ledger::HEADER, self->m_blockFactory.get());
            auto stateRoot = block->blockHeader()->stateRoot();
            if (stateRoot == crypto::HashType{})
            {
                callback(BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::InvalidStatus,
                             fmt::format("eth_call: no MPT state root recorded in block {}'s "
                                         "header",
                                 blockNumber)),
                    nullptr);
                co_return;
            }

            self->stampCallRevision(*ledgerConfig, *block->blockHeader());
            HistoricalStateBackend<typename MultiLayerStorage::ViewType> historicalBackend(
                latestView, stateRoot, ledger::account::nodeAddressTableMode());
            storage2::View<typename MultiLayerStorage::MutableStorage, void,
                HistoricalStateBackend<typename MultiLayerStorage::ViewType>>
                historicalView(std::addressof(historicalBackend));
            historicalView.newMutable();
            auto receipt = co_await self->m_executor.get().executeTransaction(
                historicalView, *block->blockHeader(), *transaction, 0, *ledgerConfig, true);
            callback(nullptr, std::move(receipt));
        }
        catch (bcos::ledger::mpt::MPTInvariantViolation const& e)
        {
            // The historical walk lost its state-trie root (or an internal node): with
            // pruning enabled that is the retention window, not corruption — and the
            // window-boundary race (root resolves at request time, a concurrent commit
            // deletes the rows before the walk) makes it reachable on a healthy node.
            // Distinct error code so the RPC layer answers -32004, the same shape the five
            // direct historical endpoints use, instead of a generic internal error leaking
            // diagnostic_information to an unauthenticated caller.
            callback(BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::MPTStateUnavailable,
                         fmt::format("eth_call at block {} failed: state trie node unavailable "
                                     "(beyond the pruning retention window or missing): {}",
                             blockNumber, boost::diagnostic_information(e))),
                nullptr);
        }
        catch (std::exception const& e)
        {
            callback(BCOS_ERROR_UNIQUE_PTR(scheduler::SchedulerError::UnknownError,
                         fmt::format("eth_call at block {} failed: {}", blockNumber,
                             boost::diagnostic_information(e))),
                nullptr);
        }
    }(this, std::move(transaction), blockNumber, std::move(callback)));
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::setTraceForkSchedule(
    EvmcForkTimestamps const& schedule)
{
    m_traceForks = std::make_unique<EvmcForkTimestamps const>(schedule);
}

template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::traceTransaction(
    crypto::HashType const& hash, scheduler::TraceOptions options,
    std::function<void(Error::Ptr, std::shared_ptr<scheduler::CallTrace>)> callback)
{
    if constexpr (!std::same_as<Executor, executor_v1::eth::EthereumExecutor>)
    {
        callback(BCOS_ERROR_PTR(scheduler::SchedulerError::InvalidStatus,
                     "callTracer requires the L1 Ethereum executor"),
            nullptr);
    }
    else
    {
        if (!m_traceForks)
        {
            callback(BCOS_ERROR_PTR(scheduler::SchedulerError::InvalidStatus,
                         "callTracer fork schedule is unavailable"),
                nullptr);
            return;
        }
        using Self = decltype(this);
        struct Admission
        {
            Self self;
            explicit Admission(Self owner) : self(owner) {}
            Admission(Admission&& other) noexcept : self(std::exchange(other.self, nullptr)) {}
            Admission(Admission const&) = delete;
            ~Admission()
            {
                if (!self)
                    return;
                std::lock_guard lock(self->m_traceMutex);
                --self->m_activeTraceCount;
                s_activeTraces.fetch_sub(1);
                self->m_traceDrained.notify_all();
            }
        };
        std::unique_lock traceLock(m_traceMutex);
        auto prior = s_activeTraces.fetch_add(1);
        if (m_traceStopping || prior >= 2)
        {
            s_activeTraces.fetch_sub(1);
            traceLock.unlock();
            callback(
                BCOS_ERROR_PTR(scheduler::SchedulerError::UnknownError,
                    "transaction tracing unavailable: concurrency limit (2) or scheduler stopping"),
                nullptr);
            return;
        }
        ++m_activeTraceCount;
        Admission admitted(this);
        traceLock.unlock();
        task::wait([](decltype(this) self, crypto::HashType hash, scheduler::TraceOptions options,
                       decltype(callback) callback, Admission admission) -> task::Task<void> {
            (void)admission;
            try
            {
                if (options.timeout <= std::chrono::milliseconds::zero() ||
                    options.timeout > std::chrono::seconds(30))
                    throw std::invalid_argument("trace timeout must be between 1ms and 30s");
                evmc::VM vm{evmc_create_evmone()};
                auto collector = std::make_unique<executor_v1::eth::EthereumCallTracer>(options);
                auto* tracer = collector.get();
                // A fresh evmc_create_evmone VM starts in baseline mode. Its
                // traced dispatch performs cancellation before every opcode.
                static_cast<evmone::VM*>(vm.get_raw_pointer())->add_tracer(std::move(collector));

                auto view = committedView(self->m_multiLayerStorage.get());
                auto receipt = co_await ledger::getReceipt(view, hash, self->m_blockFactory.get());
                if (!receipt)
                {
                    callback(BCOS_ERROR_PTR(scheduler::SchedulerError::InvalidBlockNumber,
                                 "transaction not found"),
                        nullptr);
                    co_return;
                }
                tracer->check();
                const auto number = receipt->blockNumber();
                if (number <= 0)
                    throw std::runtime_error("transaction has no replayable parent block");
                auto block = co_await ledger::getBlockData(view, number,
                    ledger::HEADER | ledger::TRANSACTIONS, self->m_blockFactory.get());
                auto parent = co_await ledger::getBlockData(
                    view, number - 1, ledger::HEADER, self->m_blockFactory.get());
                auto const root = parent->blockHeader()->stateRoot();
                if (root == crypto::HashType{})
                    BOOST_THROW_EXCEPTION(ledger::mpt::MPTInvariantViolation()
                                          << errinfo_comment("parent MPT state root unavailable"));
                auto config =
                    co_await ledger::getLedgerConfig(view, number - 1, self->m_blockFactory.get());
                if (config->executorVersion() != ledger::ETHEREUM_EXECUTOR_VERSION)
                    throw std::runtime_error("callTracer requires an L1 Ethereum block");
                auto ethHeader = protocol::EthBlockHeader(*block->blockHeader()).data();
                auto const targetBlockHash = protocol::ethHeaderHash(ethHeader);
                if (calculateEthereumTransactionRoot(*block) != ethHeader.txsRoot)
                    throw std::runtime_error(
                        "transaction body does not match target block commitment; retry");
                auto canonical = co_await ledger::getBlockHash(
                    self->m_multiLayerStorage.get().latestBackend(), number, ledger::fromStorage);
                if (!canonical || *canonical != targetBlockHash)
                    throw std::runtime_error(
                        "canonical chain changed during transaction tracing; retry");
                // Pin the complete BLOCKHASH window to the target block's ancestry.
                // The global executor provider consults current canonical rows and cannot
                // be used by a historical replay concurrent with chain selection.
                std::map<int64_t, evmc::bytes32> ancestorHashes;
                auto expectedParent = ethHeader.parentInfo.blockHash;
                for (auto n = number - 1; n >= 0 && number - n <= 256; --n)
                {
                    tracer->check();
                    auto ancestor = n == number - 1 ?
                                        parent :
                                        co_await ledger::getBlockData(
                                            view, n, ledger::HEADER, self->m_blockFactory.get());
                    auto data = protocol::EthBlockHeader(*ancestor->blockHeader()).data();
                    auto actual = protocol::ethHeaderHash(data);
                    if (actual != expectedParent)
                        throw std::runtime_error(
                            "canonical ancestry changed during transaction tracing; retry");
                    evmc::bytes32 hashBytes{};
                    std::copy_n(actual.data(), 32, hashBytes.bytes);
                    ancestorHashes.emplace(n, hashBytes);
                    if (n > 0)
                        expectedParent = data.parentInfo.blockHash;
                }
                fillExecutionLedgerConfig(ethHeader, *config, *self->m_traceForks);
                auto header = makeExecutionBlockHeader(ethHeader, self->m_blockFactory.get(),
                    config->compatibilityVersion(), *self->m_traceForks);
                auto rev = *config->evmcRevisionForBlock(number);
                HistoricalStateBackend<typename MultiLayerStorage::ViewType> backend(
                    view, root, ledger::account::nodeAddressTableMode(), true);
                storage2::View<typename MultiLayerStorage::MutableStorage, void, decltype(backend)>
                    replay(std::addressof(backend));
                replay.newMutable();
                executor_v1::eth::EthereumExecutor::BlockContext context;
                context.storageErrorSlot =
                    std::make_shared<executor_v1::eth::EthStorageErrorSlot>();
                context.traceVM = &vm;
                context.tracer = tracer;
                context.traceBlockHashLookup = [hashes = std::move(ancestorHashes)](
                                                   int64_t n, int64_t) {
                    auto it = hashes.find(n);
                    return it == hashes.end() ? evmc::bytes32{} : it->second;
                };
                if (rev >= EVMC_CANCUN)
                {
                    auto error = co_await applyBlockStartSystemCalls(
                        replay, vm, ethHeader, rev, context.storageErrorSlot);
                    tracer->check();
                    if (error)
                        throw std::runtime_error(*error);
                }
                bool found = false;
                for (size_t i = 0; i < block->transactionsSize(); ++i)
                {
                    tracer->check();
                    auto tx = block->transactions()[i];
                    const bool target = tx->hash() == hash;
                    tracer->setRecording(target);
                    auto execution = co_await self->m_executor.get().createExecuteContext(
                        replay, *header, *tx, static_cast<int>(i), *config, false, context);
                    co_await execution.prepare();
                    co_await execution.execute();
                    auto replayReceipt = co_await execution.finish();
                    tracer->check();
                    executor_v1::eth::throwEthStorageErrorIfPoisoned(
                        *context.storageErrorSlot, "trace replay: ");
                    if (execution.m_validationError)
                        throw std::runtime_error("historical transaction replay validation failed");
                    if (target)
                    {
                        if (!replayReceipt || replayReceipt->gasUsed() != receipt->gasUsed() ||
                            replayReceipt->status() != receipt->status())
                            throw std::runtime_error(
                                "historical replay differs from committed transaction receipt");
                        found = true;
                        break;
                    }
                }
                if (!found || !tracer->result())
                    throw std::runtime_error("transaction body unavailable in canonical block");
                auto finalCanonical = co_await ledger::getBlockHash(
                    self->m_multiLayerStorage.get().latestBackend(), number, ledger::fromStorage);
                if (!finalCanonical || *finalCanonical != targetBlockHash)
                    throw std::runtime_error(
                        "canonical chain changed during transaction tracing; retry");
                callback(nullptr, tracer->result());
            }
            catch (ledger::mpt::MPTInvariantViolation const&)
            {
                callback(BCOS_ERROR_PTR(scheduler::SchedulerError::MPTStateUnavailable,
                             "transaction replay state unavailable (outside retention window or "
                             "missing)"),
                    nullptr);
            }
            catch (ledger::NotFoundBlockHeader const&)
            {
                callback(BCOS_ERROR_PTR(scheduler::SchedulerError::MPTStateUnavailable,
                             "transaction replay block header unavailable"),
                    nullptr);
            }
            catch (executor_v1::eth::EthStorageError const&)
            {
                callback(BCOS_ERROR_PTR(scheduler::SchedulerError::MPTStateUnavailable,
                             "transaction replay state unavailable (outside retention window or "
                             "missing)"),
                    nullptr);
            }
            catch (bcos::Error const& e)
            {
                callback(BCOS_ERROR_PTR(scheduler::SchedulerError::UnknownError, e.errorMessage()),
                    nullptr);
            }
            catch (std::exception const& e)
            {
                callback(
                    BCOS_ERROR_PTR(scheduler::SchedulerError::UnknownError, e.what()), nullptr);
            }
        }(this, hash, options, std::move(callback), std::move(admitted)));
    }
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::reset(
    [[maybe_unused]] std::function<void(Error::Ptr)> callback)
{
    callback(nullptr);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::getCode(
    std::string_view contract, std::function<void(Error::Ptr, bcos::bytes)> callback)
{
    task::wait([](decltype(this) self, std::string_view contract,
                   decltype(callback) callback) -> task::Task<void> {
        auto view = self->pendingView();
        auto contractAddress = unhexAddress(contract);

        ledger::account::EVMAccount account(
            view, contractAddress, ledger::account::nodeAddressTableMode());
        auto code = co_await account.code();

        if (!code)
        {
            callback(nullptr, {});
            co_return;
        }
        auto bytesView = code->get();
        callback(nullptr, bcos::bytes(bytesView.begin(), bytesView.end()));
    }(this, contract, std::move(callback)));
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::getABI(
    std::string_view contract, std::function<void(Error::Ptr, std::string)> callback)
{
    task::wait([](decltype(this) self, std::string_view contract,
                   decltype(callback) callback) -> task::Task<void> {
        auto view = self->pendingView();
        auto contractAddress = unhexAddress(contract);

        ledger::account::EVMAccount account(
            view, contractAddress, ledger::account::nodeAddressTableMode());
        auto abi = co_await account.abi();

        if (!abi)
        {
            callback(nullptr, {});
            co_return;
        }
        callback(nullptr, std::string(abi->get()));
    }(this, contract, std::move(callback)));
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
task::Task<std::optional<bcos::storage::Entry>>
BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::getPendingStorageAt(
    // `number` is unused: the account-table mode is node-local (nodeAddressTableMode()), not a
    // property of the queried block's feature set.
    std::string_view address, std::string_view key,
    [[maybe_unused]] bcos::protocol::BlockNumber number)
{
    auto view = pendingView();

    ledger::account::EVMAccount account(view, address, ledger::account::nodeAddressTableMode());
    co_return co_await account.storageEntry(key);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::preExecuteBlock(
    [[maybe_unused]] bcos::protocol::Block::Ptr block, [[maybe_unused]] bool verify,
    [[maybe_unused]] std::function<void(Error::Ptr)> callback)
{
    callback(nullptr);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::stop()
{
    {
        std::unique_lock lock(m_traceMutex);
        m_traceStopping = true;
        m_traceDrained.wait(lock, [&] { return m_activeTraceCount == 0; });
    }
    resetMPTCommitObserver();
};
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::resetMPTCommitObserver()
{
    // Blocking lock, unlike coCommitBlock's try_to_lock: wait out any in-flight commit so
    // that once this returns, no thread will ever dereference the previous observer from the
    // commit path again (the commit path reads m_mptCommitObserver only while holding
    // m_commitMutex). The execute path never dereferences the pointer — it reads the atomic
    // m_trackRefCounts flag, whose stale value is harmless either way.
    std::unique_lock commitLock(m_commitMutex);
    m_mptCommitObserver = std::make_shared<ledger::mpt::NoopCommitObserver>();
    m_trackRefCounts.store(false, std::memory_order_relaxed);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl,
    Ledger>::registerTransactionNotifier(std::function<void(bcos::protocol::BlockNumber,
        bcos::protocol::TransactionSubmitResultsPtr, std::function<void(Error::Ptr)>)>
        txNotifier)
{
    m_transactionNotifier = std::move(txNotifier);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl,
    Ledger>::registerBlockNumberNotifier(std::function<void(bcos::protocol::BlockNumber)>
        blockNumberNotifier)
{
    m_blockNumberNotifier = std::move(blockNumberNotifier);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::setMPTCommitObserver(
    std::shared_ptr<ledger::mpt::CommitObserver> observer)
{
    if (observer)
    {
        // Wiring-time only, before block flow starts — no mutex needed here.
        m_trackRefCounts.store(observer->needsRefCountDeltas(), std::memory_order_relaxed);
        m_mptCommitObserver = std::move(observer);
    }
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::setEvmcRevisionSchedule(
    ledger::EvmcRevisionSchedule schedule)
{
    m_evmcRevisionSchedule = std::move(schedule);
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::stampCallRevision(
    ledger::LedgerConfig& ledgerConfig, protocol::BlockHeader const& blockHeader) const
{
    if (m_evmcRevisionSchedule)
    {
        ledgerConfig.setEVMCRevision(
            m_evmcRevisionSchedule(blockHeader.timestamp() / 1000, blockHeader.difficulty()));
    }
}
template <class MultiLayerStorage, class Executor, class SchedulerImpl, class Ledger>
    requires BaselineSchedulerParams<MultiLayerStorage, Executor, SchedulerImpl, Ledger>
void BaselineScheduler<MultiLayerStorage, Executor, SchedulerImpl, Ledger>::setVersion(
    int version, ledger::LedgerConfig::Ptr ledgerConfig)
{}

}  // namespace bcos::scheduler_v1
