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
 * @file LedgerMethods.h
 * @brief Storage-level ledger primitives: table/row access, system-config reads and the
 *        genesis/schedule metadata helpers.
 */

#pragma once

#include "ConsensusNode.h"
#include "Ledger.h"
#include "bcos-concepts/Serialize.h"
#include "bcos-crypto/interfaces/crypto/Hash.h"
#include "bcos-crypto/signature/key/KeyImpl.h"
#include "bcos-executor/src/Common.h"
#include "bcos-framework/consensus/ConsensusNode.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/ledger/FeaturesStorage.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/ledger/LedgerInterface.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/ledger/OpForkScheduleMetadata.h"
#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-framework/storage/StorageInterface.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-rlp-protocol/BlockHeaderHash.h"
#include "bcos-table/src/LegacyStorageWrapper.h"
#include "bcos-tars-protocol/impl/TarsSerializable.h"
#include "bcos-tars-protocol/tars/Transaction.h"
#include "bcos-task/Immediate.h"
#include "bcos-utilities/DataConvertUtility.h"
#include "bcos-utilities/Exceptions.h"
#include "generated/bcos-tars-protocol/tars/LedgerConfig.h"
#include <bcos-utilities/LogStream.h>
#include <boost/lexical_cast.hpp>
#include <boost/throw_exception.hpp>
#include <concepts>
#include <optional>
#include <ranges>
#include <type_traits>

#define LEDGER2_LOG(LEVEL) BCOS_MODULE_LOG(LEDGER, LEVEL) << LOG_BADGE("LEDGER2")
namespace bcos::ledger
{

struct InvalidConsensusType : public bcos::Exception
{
};

inline task::Immediate<bool> tag_invoke(ledger::tag_t<buildGenesisBlock> /*unused*/, auto& ledger,
    GenesisConfig const& genesis, ledger::LedgerConfig const& ledgerConfig)
{
    return {ledger.buildGenesisBlock(genesis, ledgerConfig)};
}

task::Task<void> prewriteBlockToStorage(LedgerInterface& ledger,
    bcos::protocol::ConstTransactionsPtr transactions, bcos::protocol::Block::ConstPtr block,
    bool withTransactionsAndReceipts, storage::StorageInterface::Ptr storage,
    std::optional<bcos::crypto::HashType> blockHashOverride = std::nullopt,
    bool writeNonces = true);

task::Task<void> tag_invoke(ledger::tag_t<prewriteBlockRows> /*unused*/, LedgerInterface& ledger,
    bcos::protocol::ConstTransactionsPtr transactions, bcos::protocol::Block::ConstPtr block,
    bool withTransactionsAndReceipts, auto& storage,
    std::optional<bcos::crypto::HashType> blockHashOverride = std::nullopt, bool writeNonces = true)
{
    static_assert(
        !std::convertible_to<std::remove_const_t<decltype(storage)>, storage::StorageInterface&>,
        "Please use StorageInterface::Ptr");

    storage::StorageInterface::Ptr legacyStorage;
    if constexpr (std::convertible_to<std::decay_t<decltype(storage)>,
                      storage::StorageInterface::Ptr>)
    {
        legacyStorage = storage;
    }
    else
    {
        legacyStorage =
            std::make_shared<storage::LegacyStorageWrapper<std::decay_t<decltype(storage)>>>(
                storage);
    }

    co_await prewriteBlockToStorage(ledger, std::move(transactions), std::move(block),
        withTransactionsAndReceipts, std::move(legacyStorage), blockHashOverride, writeNonces);
}

task::Task<void> tag_invoke(ledger::tag_t<storeTransactionsAndReceipts>, LedgerInterface& ledger,
    bcos::protocol::ConstTransactionsPtr blockTxs, bcos::protocol::Block::ConstPtr block);

/// A transaction pending persistence: its hash and encoded body. When the transaction
/// came from an external @c ConstTransactionsPtr list, @p tx points at it so the caller
/// can mark it persisted via setStoreToBackend() (a const method on a mutable flag)
/// after the write succeeds; it stays null for block-carried (inline) transactions,
/// which are never marked — matching the historical behavior of both write paths.
struct EncodedBlockTransaction
{
    bcos::crypto::HashType hash;
    bcos::bytes encoded;
    bcos::protocol::Transaction const* tx = nullptr;
};

/// Encode the transactions of @p block in block order. With an external @p blockTxs list,
/// the historical FIFO path skips transactions whose storeToBackend() flag is already set
/// (dedup); candidate branches pass @p persistAll and encode every transaction so each
/// branch owns its bodies. With @p blockTxs null the block's inline transactions are used
/// and always emitted. Shared by Ledger::storeTransactionsAndReceipts (Ledger.cpp), the
/// storage2 prewriteBlockToBuffer path below, and the candidate persistence path so the
/// encode/dedup decision lives in exactly one place.
inline std::vector<EncodedBlockTransaction> encodeBlockTransactions(
    bcos::protocol::Block::ConstPtr block, bcos::protocol::ConstTransactionsPtr blockTxs,
    bool persistAll)
{
    // An external tx list is iterated by its own size (the historical needStoreUnsavedTxs
    // semantics): indexing it by the block's tx count would overrun a shorter list and
    // silently drop the tail of a longer one.
    auto const txCount = blockTxs ?
                             blockTxs->size() :
                             std::max(block->transactionsSize(), block->transactionsMetaDataSize());
    auto inlineTxs = block->transactions();
    std::vector<EncodedBlockTransaction> out;
    out.reserve(txCount);
    for (size_t i = 0; i < txCount; ++i)
    {
        bcos::protocol::Transaction const* tx = nullptr;
        std::optional<bcos::protocol::AnyTransaction> anyTx;
        if (blockTxs)
        {
            tx = (*blockTxs)[i].get();
        }
        else
        {
            anyTx = inlineTxs[i];
            tx = anyTx->get();
        }
        if (!persistAll && blockTxs && tx->storeToBackend())
        {
            continue;
        }

        bcos::bytes encoded;
        tx->encode(encoded);
        // Only externally owned transactions may be marked persisted after the write;
        // for inline transactions tx points into the per-iteration anyTx holder and
        // must not escape the loop.
        out.push_back(
            EncodedBlockTransaction{tx->hash(), std::move(encoded), blockTxs ? tx : nullptr});
    }
    return out;
}

/// FIFO / legacy helper: select only the transactions that still need persisting.
inline std::vector<EncodedBlockTransaction> encodeUnsavedBlockTransactions(
    bcos::protocol::Block::ConstPtr block, bcos::protocol::ConstTransactionsPtr blockTxs)
{
    return encodeBlockTransactions(std::move(block), std::move(blockTxs), false);
}

/// Candidate helper: encode every transaction, regardless of storeToBackend().
inline std::vector<EncodedBlockTransaction> encodeBlockTransactionsForPersistence(
    bcos::protocol::Block::ConstPtr block, bcos::protocol::ConstTransactionsPtr blockTxs)
{
    return encodeBlockTransactions(std::move(block), std::move(blockTxs), true);
}

/// The metadata row set of a block prewrite (Ledger::prewriteBlock rows 1-6), in the
/// historical write order: number→hash, hash→number, number→header, (optional) number→
/// nonces, current-number, number→tx-metadata. The SYS_KEY_TOTAL_* counter rows are NOT
/// included — they depend on the totals already stored — and the sys-contract-deploy
/// short-circuit stays in the caller.
struct PrewriteBlockRows
{
    std::vector<std::pair<executor_v1::StateKey, storage::Entry>> rows;
    // The tx-metadata block backing the SYS_NUMBER_2_TXS row, kept for callers that key
    // receipts by transactionHash(i) (Ledger::prewriteBlock's receipt fan-out).
    protocol::Block::Ptr transactionsBlock;
};

/// Data-pure construction of the PrewriteBlockRows for @p block. The legacy method fans
/// the rows out via asyncSetRow; a storage2-native prewrite could writeOne/writeSome the
/// same list. @p blockHash is the mapping key for both hash rows; the header row encodes
/// the header itself, whose hash() differs from @p blockHash when it came from a
/// blockHashOverride (OP path) — OP-aware readers must use the override hash.
PrewriteBlockRows buildPrewriteBlockRows(protocol::Block::ConstPtr block,
    protocol::ConstTransactionsPtr blockTxs, protocol::BlockFactory& blockFactory,
    bcos::crypto::HashType const& blockHash, bool writeNonces);

// FIB-104: Unified prewrite — routes block, transaction, and receipt data into
// the caller-provided storage buffer. Phase 1 reuses the existing prewriteBlock
// path (with txs/receipts disabled) to write metadata; phase 2 writes
// SYS_HASH_2_RECEIPT and SYS_HASH_2_TX rows directly into the same storage,
// bypassing m_blockStorage so the caller can mergeBack everything atomically.
task::Task<void> tag_invoke(ledger::tag_t<prewriteBlockToBuffer> /*unused*/,
    LedgerInterface& ledger, bcos::protocol::ConstTransactionsPtr blockTxs,
    bcos::protocol::Block::ConstPtr block, auto& storage,
    std::optional<bcos::crypto::HashType> blockHashOverride = std::nullopt, bool writeNonces = true,
    std::optional<std::pair<int64_t, int64_t>> parentTotals = std::nullopt,
    bool writeAllTransactions = false)
{
    if (!block)
    {
        BOOST_THROW_EXCEPTION(BCOS_ERROR(LedgerError::ErrorArgument, "empty block"));
    }

    // Phase 1: header / hash mappings / nonce / current-number / tx-meta via the
    // existing prewriteBlockRows path. withTransactionsAndReceipts=false intentionally
    // skips the tx/receipt writes that would otherwise go to m_blockStorage; we
    // route them through the same `storage` below to keep the commit atomic.
    co_await prewriteBlockRows(ledger, blockTxs, block, /*withTransactionsAndReceipts=*/false,
        storage, blockHashOverride, writeNonces);

    auto txSize = std::max(block->transactionsSize(), block->transactionsMetaDataSize());
    auto blockReceipts = block->receipts();

    // Parent-relative counters must be written even for an empty block: the legacy
    // prewrite above already wrote the counters from the finalized backend, so an empty
    // candidate whose parent is still pending would otherwise inherit (and overwrite its
    // parent's state with) the finalized totals.
    if (parentTotals)
    {
        auto const failed = static_cast<int64_t>(std::ranges::count_if(
            blockReceipts, [](auto const& receipt) { return receipt->status() != 0; }));
        co_await storage2::writeOne(storage,
            executor_v1::StateKey{SYS_CURRENT_STATE, SYS_KEY_TOTAL_TRANSACTION_COUNT},
            storage::Entry{boost::lexical_cast<std::string>(
                parentTotals->first + static_cast<int64_t>(block->receiptsSize()))});
        if (parentTotals->second + failed > 0)
        {
            co_await storage2::writeOne(storage,
                executor_v1::StateKey{SYS_CURRENT_STATE, SYS_KEY_TOTAL_FAILED_TRANSACTION},
                storage::Entry{boost::lexical_cast<std::string>(parentTotals->second + failed)});
        }
    }

    if (txSize == 0)
    {
        co_return;
    }

    auto inlineTxs = block->transactions();

    // SYS_HASH_2_RECEIPT — encoded receipts keyed by tx hash.
    for (size_t i = 0; i < block->receiptsSize(); ++i)
    {
        bytes encodedReceipt;
        blockReceipts[i]->encode(encodedReceipt);

        auto txHash = blockTxs ? blockTxs->at(i)->hash() : inlineTxs[i]->hash();

        storage::Entry receiptEntry;
        receiptEntry.set(std::move(encodedReceipt));
        co_await storage2::writeOne(storage,
            executor_v1::StateKey{SYS_HASH_2_RECEIPT, bcos::concepts::bytebuffer::toView(txHash)},
            std::move(receiptEntry));
    }

    // SYS_HASH_2_TX — candidate branches write a full copy of their transactions (each
    // branch must own its bodies, and the layer is still discardable); the FIFO commit
    // path keeps the historical storeToBackend dedup so already-persisted txpool bodies
    // are not re-encoded/re-written on every block.
    auto pendingTransactions = writeAllTransactions ?
                                   encodeBlockTransactionsForPersistence(block, blockTxs) :
                                   encodeUnsavedBlockTransactions(block, blockTxs);
    for (auto& pending : pendingTransactions)
    {
        storage::Entry txEntry;
        txEntry.set(std::move(pending.encoded));
        co_await storage2::writeOne(storage,
            executor_v1::StateKey{SYS_HASH_2_TX, bcos::concepts::bytebuffer::toView(pending.hash)},
            std::move(txEntry));

        // FIFO prewrite marks bodies as before; candidate layers stay unpersisted so a
        // discarded branch never claims its transactions landed in the backend.
        if (!writeAllTransactions && pending.tx)
        {
            pending.tx->setStoreToBackend(true);
        }
    }
}

task::Task<protocol::Block::Ptr> tag_invoke(ledger::tag_t<getBlockData> /*unused*/,
    LedgerInterface& ledger, protocol::BlockNumber blockNumber, int32_t blockFlag);

// Shared SYS_NUMBER_2_TXS read: decode the stored block and return its transaction hash
// list. A missing row throws GetStorageError — the contract getBlockDataFromStorages has
// always exposed; callback-style callers map it back to their error contract.
task::Task<std::vector<bcos::crypto::HashType>> getBlockTransactionHashList(
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& storage,
    protocol::BlockNumber blockNumber, protocol::BlockFactory& blockFactory)
{
    auto blockNumberStr = std::to_string(blockNumber);
    auto txsEntry = co_await storage2::readOne(
        storage, executor_v1::StateKeyView{SYS_NUMBER_2_TXS, blockNumberStr});
    if (!txsEntry)
    {
        BOOST_THROW_EXCEPTION(
            BCOS_ERROR(LedgerError::GetStorageError, "missing SYS_NUMBER_2_TXS row"));
    }
    auto txs = txsEntry->get();
    auto blockWithTxs =
        blockFactory.createBlock(bcos::bytesConstRef((bcos::byte*)txs.data(), txs.size()));
    auto hashes = blockWithTxs->transactionHashes() | std::ranges::to<std::vector>();
    LEDGER_LOG(TRACE) << "Get transactions hash list success, size:" << hashes.size();
    co_return hashes;
}

// Raw-byte-string flavor (NOT hex) of the hash list above; callers feed the strings back as
// SYS_HASH_2_TX / SYS_HASH_2_RECEIPT row keys.
task::Task<std::vector<std::string>> getBlockTransactionHashStrings(
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& storage,
    protocol::BlockNumber blockNumber, protocol::BlockFactory& blockFactory)
{
    auto hashes = co_await getBlockTransactionHashList(storage, blockNumber, blockFactory);
    std::vector<std::string> hashList(hashes.size());
    for (size_t i = 0; i < hashes.size(); ++i)
    {
        hashList[i].assign(hashes[i].begin(), hashes[i].end());
    }
    co_return hashList;
}

// Shared two-storage block assembly. The header / tx-hash list / archived-number rows live
// in the state storage (@p metaStorage), while the SYS_HASH_2_TX / SYS_HASH_2_RECEIPT rows
// live in the block storage (@p dataStorage) — the same object unless the node runs with a
// separate block storage (enableSeparateBlockAndState). Ledger::getBlockDataByNumber
// passes {m_stateStorage, getBlockStorage()}; the single-storage tag_invoke below passes the
// same storage for both so the block assembly stays in exactly one place.
task::Task<protocol::Block::Ptr> getBlockDataFromStorages(
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& metaStorage,
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& dataStorage,
    protocol::BlockNumber _blockNumber, int32_t _blockFlag, protocol::BlockFactory& blockFactory)
{
    LEDGER_LOG(TRACE) << "GetBlockDataByNumber request" << LOG_KV("blockNumber", _blockNumber)
                      << LOG_KV("blockFlag", _blockFlag);
    if (_blockNumber < 0 || _blockFlag < 0)
    {
        LEDGER_LOG(INFO) << "GetBlockDataByNumber, wrong argument";
        BOOST_THROW_EXCEPTION(BCOS_ERROR(LedgerError::ErrorArgument, "Wrong argument"));
    }
    if (((_blockFlag & TRANSACTIONS) != 0) && ((_blockFlag & TRANSACTIONS_HASH) != 0))
    {
        LEDGER_LOG(INFO) << "GetBlockDataByNumber, wrong argument, transaction already has hash";
        BOOST_THROW_EXCEPTION(BCOS_ERROR(LedgerError::ErrorArgument, "Wrong argument"));
    }

    if ((_blockFlag & TRANSACTIONS) != 0 || (_blockFlag & RECEIPTS) != 0)
    {
        if (auto entry = co_await storage2::readOne(
                metaStorage, executor_v1::StateKeyView{SYS_CURRENT_STATE, SYS_KEY_ARCHIVED_NUMBER}))
        {
            auto archivedBlockNumber = boost::lexical_cast<int64_t>(entry->get());
            if (_blockNumber < archivedBlockNumber)
            {
                LEDGER_LOG(INFO)
                    << "GetBlockDataByNumber, block number is larger than archived number";
                BOOST_THROW_EXCEPTION(BCOS_ERROR(LedgerError::ErrorArgument,
                    "Wrong argument, this block's transactions and receipts are archived"));
            }
        }
    }

    auto block = blockFactory.createBlock();
    auto blockNumberStr = std::to_string(_blockNumber);
    if (_blockFlag & HEADER)
    {
        if (auto entry = co_await storage2::readOne(
                metaStorage, executor_v1::StateKeyView{SYS_NUMBER_2_BLOCK_HEADER, blockNumberStr}))
        {
            auto field = entry->get();
            auto headerPtr = blockFactory.blockHeaderFactory()->createBlockHeader(
                bcos::bytesConstRef((bcos::byte*)field.data(), field.size()));
            block->setBlockHeader(std::move(headerPtr));
        }
        else
        {
            BOOST_THROW_EXCEPTION(NotFoundBlockHeader{});
        }
    }
    if (((_blockFlag & TRANSACTIONS) != 0) || ((_blockFlag & RECEIPTS) != 0) ||
        (_blockFlag & TRANSACTIONS_HASH) != 0)
    {
        auto hashes = co_await getBlockTransactionHashList(metaStorage, _blockNumber, blockFactory);

        if ((_blockFlag & TRANSACTIONS) != 0)
        {
            auto transactions = co_await storage2::readSome(
                dataStorage, hashes | std::ranges::views::transform([](auto& hash) {
                    return executor_v1::StateKeyView{
                        SYS_HASH_2_TX, bcos::concepts::bytebuffer::toView(hash)};
                }));
            for (auto& txEntry : transactions)
            {
                if (!txEntry)
                {
                    // Fail closed like the base batchGetTransactions path: a
                    // missing SYS_HASH_2_TX row (lagging or pruned block storage) is a
                    // storage error, not a reason to dereference a disengaged optional.
                    BOOST_THROW_EXCEPTION(
                        BCOS_ERROR(LedgerError::GetStorageError, "missing SYS_HASH_2_TX row"));
                }
                auto field = txEntry->get();
                auto transaction = blockFactory.transactionFactory()->createTransaction(
                    bcos::bytesConstRef((bcos::byte*)field.data(), field.size()), false, false,
                    false);
                block->appendTransaction(std::move(transaction));
            }
        }

        if ((_blockFlag & RECEIPTS) != 0)
        {
            auto receipts = co_await storage2::readSome(
                dataStorage, std::ranges::views::transform(hashes, [](auto& hash) {
                    return executor_v1::StateKeyView{
                        SYS_HASH_2_RECEIPT, bcos::concepts::bytebuffer::toView(hash)};
                }));
            for (auto& receiptEntry : receipts)
            {
                if (!receiptEntry)
                {
                    // Same fail-closed contract as the batchGetReceipts path.
                    BOOST_THROW_EXCEPTION(
                        BCOS_ERROR(LedgerError::GetStorageError, "missing SYS_HASH_2_RECEIPT row"));
                }
                auto field = receiptEntry->get();
                auto receipt = blockFactory.receiptFactory()->createReceipt(
                    bcos::bytesConstRef((bcos::byte*)field.data(), field.size()));
                block->appendReceipt(std::move(receipt));
            }
        }

        if ((_blockFlag & TRANSACTIONS_HASH) != 0)
        {
            for (auto& hash : hashes)
            {
                auto txMeta = blockFactory.createTransactionMetaData();
                txMeta->setHash(hash);
                block->appendTransactionMetaData(std::move(txMeta));
            }
        }
    }
    co_return block;
}

task::Task<protocol::Block::Ptr> tag_invoke(ledger::tag_t<getBlockData> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& storage,
    protocol::BlockNumber _blockNumber, int32_t _blockFlag, protocol::BlockFactory& blockFactory)
{
    // Single-storage flavor (storage2 views hold meta + tx/receipt rows together): both
    // storages are the same object.
    co_return co_await getBlockDataFromStorages(
        storage, storage, _blockNumber, _blockFlag, blockFactory);
}

task::Task<TransactionCount> tag_invoke(
    ledger::tag_t<getTransactionCount> /*unused*/, LedgerInterface& ledger);

// Storage2-native total-count read over SYS_CURRENT_STATE. A missing row means 0 with a
// warning (NOT an error); an unparseable value throws — historically a
// BOOST_THROW_EXCEPTION inside an async callback that nothing caught (a latent crash); in
// coroutine form the throw properly propagates to the caller, preserving that intent.
task::Task<TransactionCount> tag_invoke(ledger::tag_t<getTransactionCount> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& storage, FromStorage /*unused*/)
{
    static std::string_view keys[] = {
        SYS_KEY_TOTAL_TRANSACTION_COUNT, SYS_KEY_TOTAL_FAILED_TRANSACTION, SYS_KEY_CURRENT_NUMBER};

    auto entries = co_await storage2::readSome(
        storage, keys | std::ranges::views::transform([](std::string_view key) {
            return executor_v1::StateKeyView{SYS_CURRENT_STATE, key};
        }));

    TransactionCount count{};
    size_t i = 0;
    for (auto& entry : entries)
    {
        int64_t value = 0;
        if (!entry)
        {
            LEDGER_LOG(WARNING) << "GetTotalTransactionCount failed" << LOG_KV("index", i)
                                << " empty";
        }
        else
        {
            try
            {
                value = boost::lexical_cast<int64_t>(entry->get());
            }
            catch (boost::bad_lexical_cast& e)
            {
                LEDGER_LOG(WARNING)
                    << "Lexical cast transaction count failed, entry value: " << entry->get();
                BOOST_THROW_EXCEPTION(e);
            }
        }
        switch (i++)
        {
        case 0:
            count.total = value;
            break;
        case 1:
            count.failed = value;
            break;
        case 2:
            count.blockNumber = value;
            break;
        }
    }
    co_return count;
}

task::Task<protocol::BlockNumber> tag_invoke(
    ledger::tag_t<getCurrentBlockNumber> /*unused*/, LedgerInterface& ledger);

task::Task<protocol::BlockNumber> tag_invoke(
    ledger::tag_t<getBlockNumber> /*unused*/, LedgerInterface& ledger, crypto::HashType hash);

task::Task<std::optional<SystemConfigEntry>> tag_invoke(
    ledger::tag_t<getSystemConfig> /*unused*/, LedgerInterface& ledger, std::string_view key);

task::Task<consensus::ConsensusNodeList> tag_invoke(
    ledger::tag_t<getNodeList> /*unused*/, LedgerInterface& ledger, std::string_view type);

task::Task<void> tag_invoke(
    ledger::tag_t<getLedgerConfig> /*unused*/, LedgerInterface& ledger, LedgerConfig& ledgerConfig);

/// The executor_version a SYS_CONFIG snapshot records; 0 (the legacy lane) when absent.
/// Both getLedgerConfig overloads key on it to skip the Features read on Ethereum lanes,
/// which fork on the Ethereum / OP schedule only and write no Features rows.
inline int executorVersionOf(ledger::SystemConfigs const& sysConfig)
{
    auto versionConfig = sysConfig.get(ledger::SystemConfig::executor_version);
    return versionConfig ? boost::lexical_cast<int>(versionConfig->first) : 0;
}

/// Shared LedgerConfig assembly used by both getLedgerConfig overloads (the
/// LedgerInterface-based one in LedgerMethods.cpp and the storage2-view one below). The two
/// call sites only differ in how they fetch their inputs (node list, system configs /
/// features at their respective block basis, header hash / timestamp); this helper performs
/// the pure mapping so the consensus-relevant assembly cannot drift between the paths.
/// Callers resolve an absent committed header to a disengaged hash/timestamp/baseFee, leaving
/// the previous values untouched — matching the historical behavior of both call sites.
inline void applyLedgerConfig(ledger::LedgerConfig& ledgerConfig,
    bcos::consensus::ConsensusNodeList const& nodeList, ledger::SystemConfigs const& sysConfig,
    ledger::Features const& features, protocol::BlockNumber blockNumber,
    std::optional<int64_t> const& timestamp, std::optional<crypto::HashType> const& blockHash,
    std::optional<u256> const& headBaseFee)
{
    if (headBaseFee)
    {
        ledgerConfig.setBaseFeePerGas(headBaseFee);
    }
    ledgerConfig.setConsensusNodeList(std::ranges::views::filter(nodeList, [](auto const& node) {
        return node.type == consensus::Type::consensus_sealer;
    }) | std::ranges::to<std::vector>());
    ledgerConfig.setObserverNodeList(std::ranges::views::filter(nodeList, [](auto const& node) {
        return node.type == consensus::Type::consensus_observer;
    }) | std::ranges::to<std::vector>());

    if (auto txLimitConfig = sysConfig.get(ledger::SystemConfig::tx_count_limit))
    {
        ledgerConfig.setBlockTxCountLimit(
            boost::lexical_cast<uint64_t>(txLimitConfig.value().first));
    }
    if (auto ledgerSwitchPeriodConfig =
            sysConfig.get(ledger::SystemConfig::consensus_leader_period))
    {
        ledgerConfig.setLeaderSwitchPeriod(
            boost::lexical_cast<uint64_t>(ledgerSwitchPeriodConfig.value().first));
    }
    auto txGasLimit = sysConfig.getOrDefault(ledger::SystemConfig::tx_gas_limit, "0");
    ledgerConfig.setGasLimit({boost::lexical_cast<uint64_t>(txGasLimit.first), txGasLimit.second});

    if (auto versionConfig = sysConfig.get(ledger::SystemConfig::compatibility_version))
    {
        ledgerConfig.setCompatibilityVersion(tool::toVersionNumber(versionConfig.value().first));
    }
    auto gasPrice = sysConfig.getOrDefault(ledger::SystemConfig::tx_gas_price, "0x0");
    ledgerConfig.setGasPrice(std::make_tuple(gasPrice.first, gasPrice.second));

    // Excess blob gas (EIP-4844) — consumed only by the pure-Ethereum EthereumExecutor
    // (executor_version=2) to derive the blob base fee. Persisted at genesis by
    // Ledger::buildGenesisBlock from tx.excess_blob_gas; when absent the executor defaults
    // to an excess of 0 (blob base fee 1).
    if (auto excessBlobGas = sysConfig.get(ledger::SystemConfig::excess_blob_gas); excessBlobGas)
    {
        ledgerConfig.setExcessBlobGas(boost::lexical_cast<uint64_t>(excessBlobGas.value().first));
    }

    ledgerConfig.setBlockNumber(blockNumber);
    if (blockHash)
    {
        ledgerConfig.setHash(*blockHash);
    }
    if (timestamp)
    {
        ledgerConfig.setTimestamp(*timestamp);
    }
    ledgerConfig.setFeatures(features);

    auto enableRPBFT =
        (sysConfig.getOrDefault(ledger::SystemConfig::feature_rpbft, "0").first == "1");
    ledgerConfig.setConsensusType(
        std::string(enableRPBFT ? ledger::RPBFT_CONSENSUS_TYPE : ledger::PBFT_CONSENSUS_TYPE));
    if (enableRPBFT)
    {
        ledgerConfig
            .setCandidateSealerNodeList(std::ranges::views::filter(nodeList, [](auto& node) {
                return node.type == consensus::Type::consensus_candidate_sealer;
            }) | std::ranges::to<std::vector>());

        auto epochSealer =
            sysConfig.getOrDefault(ledger::SystemConfig::feature_rpbft_epoch_sealer_num,
                std::to_string(DEFAULT_EPOCH_SEALER_NUM));
        ledgerConfig.setEpochSealerNum(
            {boost::lexical_cast<uint64_t>(epochSealer.first), epochSealer.second});

        auto epochBlock =
            sysConfig.getOrDefault(ledger::SystemConfig::feature_rpbft_epoch_block_num,
                std::to_string(DEFAULT_EPOCH_BLOCK_NUM));
        ledgerConfig.setEpochBlockNum(
            {boost::lexical_cast<uint64_t>(epochBlock.first), epochBlock.second});

        auto notifyRotateFlagInfo =
            sysConfig.getOrDefault(ledger::SystemConfig::feature_rpbft_notify_rotate,
                std::to_string(DEFAULT_INTERNAL_NOTIFY_FLAG));
        ledgerConfig.setNotifyRotateFlagInfo(
            boost::lexical_cast<uint64_t>(notifyRotateFlagInfo.first));
    }
    auto auth = sysConfig.getOrDefault(ledger::SystemConfig::auth_check_status, "0");
    ledgerConfig.setAuthCheckStatus(boost::lexical_cast<uint32_t>(auth.first));
    auto [chainId, _] = sysConfig.getOrDefault(ledger::SystemConfig::web3_chain_id, "0");
    // Fail-stop on a malformed value (InvalidWeb3ChainIdConfig) via the shared helper —
    // same policy as the LedgerInterface variant and evmc_revision; absent config arrives
    // as the "0" default and parses fine.
    ledgerConfig.setChainId(bcos::toEvmC(ledger::parseConfiguredWeb3ChainId(chainId)));
    ledgerConfig.setBalanceTransfer(
        sysConfig.getOrDefault(ledger::SystemConfig::balance_transfer, "0").first != "0");

    int const executorVersion = executorVersionOf(sysConfig);
    if (sysConfig.get(ledger::SystemConfig::executor_version))
    {
        ledgerConfig.setExecutorVersion(executorVersion);
    }
    if (executorVersion >= ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        // Ethereum lanes write no compatibility_version row; the block header version and
        // the PBFT/sealer path read the lane constant instead.
        ledgerConfig.setCompatibilityVersion(ledger::ETHEREUM_LANE_COMPATIBILITY_VERSION);
    }

    // EVMC revision row — read on executor_version >= 2 only. No genesis writes it any more:
    // a v2 genesis derives the revision from [fork_timestamps] (the block verifier stamps it
    // per block; the dry run and admission get ledger::EvmcRevisionSchedule), and the OP lane
    // from [op_fork_timestamps]. The row is still parsed when a datadir carries one (the
    // Initializer's runtime-switch probe, engine tests that seed it). Absent, the revision
    // stays UNCONFIGURED here (no binary-side default injected): a consumer with no other
    // source fails closed — EthereumExecutor throws EvmcRevisionNotConfigured and
    // EngineService buildPayload throws UnsupportedFork.
    //
    // No per-call logging here: getLedgerConfig sits on the per-block / per-RPC hot path.
    if (executorVersion >= ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        if (auto evmcRevision = sysConfig.get(ledger::SystemConfig::evmc_revision); evmcRevision)
        {
            // A corrupt persisted value halts loudly (InvalidEVMCRevisionConfig) instead of
            // silently running a compile-time default that could differ between binaries.
            ledger::applyEVMCRevisionConfig(ledgerConfig, evmcRevision.value().first);
        }
    }
    if (ledger::isOpLaneVersion(executorVersion))
    {
        // The OP lane's declared EIP-1559 triple rides the same snapshot so the RPC fee
        // prediction (part B — at this head bcos-rpc still prices pre-Holocene blocks with
        // the preset constants, FeeHistory.cpp) can price with the chain's own parameters.
        // Fail closed on a malformed row, same policy as evmc_revision above.
        if (auto opEip1559 = sysConfig.get(ledger::SystemConfig::op_eip1559_params); opEip1559)
        {
            ledgerConfig.setOpEip1559Params(ledger::parseOpEip1559Params(opEip1559.value().first));
        }
        // The resolved fork schedule rides the snapshot too: the RPC estimate gas-cap gate
        // (M1, part B) will apply EIP-7825 only where the chain has actually activated
        // Karst at the target block. Absent on OP chains initialized before the row
        // existed — the gate treats that as "no Karst activation known" and leaves the
        // budget unclamped.
        if (auto opForkSchedule = sysConfig.get(ledger::SystemConfig::op_fork_schedule);
            opForkSchedule)
        {
            ledgerConfig.setOpForkSchedule(
                ledger::opForkScheduleFromCanonical(opForkSchedule.value().first));
        }
    }
}

/// The boot probe's integrity-triple validation, with the binding target resolved HERE so
/// a schedule-carrying genesis built without a config-side [eth_genesis_header] boots
/// instead of being unbootable (review F5): the config's declared hash when the node
/// carries the section, else the chain's OWN block-0 header (the writer bound the triple
/// to exactly that hash at genesis, so a self-consistent datadir passes while a tampered
/// or foreign triple still refuses). Absent rows co_return nullopt (a pre-triple chain is
/// legal); partial/corrupt/mis-bound rows throw InvalidOpForkSchedule, as before.
template <class Storage>
task::Task<std::optional<OpForkScheduleMetadata>> readValidatedOpForkScheduleMetadataForBoot(
    Storage& storage, protocol::BlockFactory& blockFactory,
    std::optional<crypto::HashType> const& configGenesisHash)
{
    auto rows = co_await readOpForkScheduleMetadataRows(storage);
    if (opForkScheduleMetadataRowsAbsent(rows))
    {
        co_return std::nullopt;
    }
    if (configGenesisHash.has_value())
    {
        co_return validateOpForkScheduleMetadataRows(std::move(rows), *configGenesisHash);
    }
    auto entry = co_await storage2::readOne(
        storage, executor_v1::StateKeyView{SYS_NUMBER_2_BLOCK_HEADER, "0"});
    if (!entry)
    {
        BOOST_THROW_EXCEPTION(InvalidOpForkSchedule() << errinfo_comment(
                                  "SYS_OP_CHAIN_METADATA triple is present but the chain's "
                                  "genesis block (block 0) cannot be read to validate its "
                                  "genesis binding against"));
    }
    auto field = entry->get();
    auto headerPtr = blockFactory.blockHeaderFactory()->createBlockHeader(
        bcos::bytesConstRef((bcos::byte*)field.data(), field.size()));
    co_return validateOpForkScheduleMetadataRows(std::move(rows), headerPtr->hash());
}

task::Task<void> tag_invoke(ledger::tag_t<getLedgerConfig> /*unused*/, auto& storage,
    LedgerConfig& ledgerConfig, protocol::BlockNumber blockNumber,
    protocol::BlockFactory& blockFactory)
{
    // Resolve all inputs first (node list, system configs at @p blockNumber's basis, the
    // committed header's hash / timestamp), then let applyLedgerConfig do the shared
    // assembly. Block hash / timestamp come from the SYS_NUMBER_2_BLOCK_HEADER row.
    auto nodeList = co_await ledger::getNodeList(storage);

    ledger::SystemConfigs sysConfig;
    co_await readFromStorage(sysConfig, storage, blockNumber);

    std::optional<int64_t> timestamp;
    std::optional<crypto::HashType> blockHash;
    std::optional<u256> headBaseFee;
    auto blockNumberStr = std::to_string(blockNumber);
    if (auto entry = co_await storage2::readOne(
            storage, executor_v1::StateKeyView{SYS_NUMBER_2_BLOCK_HEADER, blockNumberStr}))
    {
        auto field = entry->get();
        auto headerPtr = blockFactory.blockHeaderFactory()->createBlockHeader(
            bcos::bytesConstRef((bcos::byte*)field.data(), field.size()));
        timestamp = headerPtr->timestamp();
        blockHash = headerPtr->hash();
        headBaseFee = protocol::blockBaseFee(*headerPtr);
    }

    Features features;
    if (executorVersionOf(sysConfig) < ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        co_await readFromStorage(features, storage, blockNumber);
    }

    applyLedgerConfig(ledgerConfig, nodeList, sysConfig, features, blockNumber, timestamp,
        blockHash, headBaseFee);
}

task::Task<Features> tag_invoke(ledger::tag_t<getFeatures> /*unused*/, LedgerInterface& ledger);

task::Task<bool> tag_invoke(ledger::tag_t<getFeature> /*unused*/, LedgerInterface& ledger,
    ledger::Features::Flag flag, protocol::BlockNumber blockNumber);

template <class Storage>
task::Task<protocol::TransactionReceipt::Ptr> tag_invoke(ledger::tag_t<getReceipt>,
    Storage& storage, crypto::HashType const& hash, protocol::BlockFactory& blockFactory)
{
    auto entry = co_await storage2::readOne(
        storage, executor_v1::StateKeyView{SYS_HASH_2_RECEIPT, concepts::bytebuffer::toView(hash)});
    if (!entry)
        co_return nullptr;
    auto const encoded = entry->get();
    co_return blockFactory.receiptFactory()->createReceipt(
        bytesConstRef(reinterpret_cast<byte const*>(encoded.data()), encoded.size()));
}

task::Task<protocol::TransactionReceipt::Ptr> tag_invoke(
    ledger::tag_t<getReceipt>, LedgerInterface& ledger, crypto::HashType const& txHash);

task::Task<protocol::TransactionsConstPtr> tag_invoke(
    ledger::tag_t<getTransactions>, LedgerInterface& ledger, crypto::HashListPtr hashes);

task::Task<std::optional<bcos::storage::Entry>> tag_invoke(ledger::tag_t<getStorageAt>,
    LedgerInterface& ledger, std::string_view address, std::string_view key,
    bcos::protocol::BlockNumber number);

task::Task<std::shared_ptr<std::map<protocol::BlockNumber, protocol::NonceListPtr>>> tag_invoke(
    ledger::tag_t<getNonceList> /*unused*/, LedgerInterface& ledger,
    bcos::protocol::BlockNumber startNumber, int64_t offset);

bcos::task::Task<bcos::crypto::HashType> tag_invoke(ledger::tag_t<getBlockHash> /*unused*/,
    LedgerInterface& ledger, protocol::BlockNumber blockNumber);

task::Task<std::optional<crypto::HashType>> tag_invoke(ledger::tag_t<getBlockHash> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& storage,
    protocol::BlockNumber blockNumber, FromStorage /*unused*/)
{
    LEDGER_LOG(TRACE) << "GetBlockHashByNumber request" << LOG_KV("blockNumber", blockNumber);
    if (blockNumber < 0)
    {
        BOOST_THROW_EXCEPTION(
            BCOS_ERROR(LedgerError::ErrorArgument, "GetBlockHashByNumber error, wrong argument"));
    }
    auto blockNumberString = boost::lexical_cast<std::string>(blockNumber);
    if (auto entry = co_await storage2::readOne(
            storage, executor_v1::StateKeyView{SYS_NUMBER_2_HASH, blockNumberString}))
    {
        auto hashStr = entry->get();
        bcos::crypto::HashType hash(hashStr, bcos::crypto::HashType::FromBinary);

        co_return std::make_optional(hash);
    }
    co_return {};
}

task::Task<std::optional<protocol::BlockNumber>> tag_invoke(
    ledger::tag_t<getBlockNumber> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKey> auto& storage, crypto::HashType hash,
    FromStorage /*unused*/)
{
    LEDGER_LOG(TRACE) << "GetBlockNumberByHash request" << LOG_KV("blockHash", hash);
    if (auto entry = co_await storage2::readOne(storage,
            executor_v1::StateKeyView{SYS_HASH_2_NUMBER, bcos::concepts::bytebuffer::toView(hash)}))
    {
        auto blockNumberStr = entry->get();
        auto blockNumber = boost::lexical_cast<protocol::BlockNumber>(blockNumberStr);

        co_return std::make_optional(blockNumber);
    }
    co_return {};
}

task::Task<protocol::BlockNumber> tag_invoke(ledger::tag_t<getCurrentBlockNumber> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKey> auto& storage, FromStorage /*unused*/)
{
    if (auto blockNumberEntry = co_await storage2::readOne(
            storage, executor_v1::StateKeyView{SYS_CURRENT_STATE, SYS_KEY_CURRENT_NUMBER}))
    {
        bcos::protocol::BlockNumber blockNumber = -1;
        try
        {
            blockNumber = boost::lexical_cast<bcos::protocol::BlockNumber>(blockNumberEntry->get());
        }
        catch (boost::bad_lexical_cast& e)
        {
            // Ignore the exception
            LEDGER_LOG(INFO) << "Cast blockNumber failed, may be empty, set to default value -1"
                             << LOG_KV("blockNumber str", blockNumberEntry->get());
        }
        LEDGER_LOG(TRACE) << "GetBlockNumber success" << LOG_KV("blockNumber", blockNumber);
        co_return blockNumber;
    }
    co_return -1;
}

task::Task<consensus::ConsensusNodeList> tag_invoke(ledger::tag_t<getNodeList> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKey> auto& storage)
{
    LEDGER_LOG(DEBUG) << "getNodeList";
    auto nodeListEntry =
        co_await storage2::readOne(storage, executor_v1::StateKeyView{SYS_CONSENSUS, "key"});
    if (!nodeListEntry)
    {
        co_return consensus::ConsensusNodeList{};
    }

    auto ledgerConsensusNodeList = decodeConsensusList(nodeListEntry->get());
    consensus::ConsensusNodeList nodes =
        ledgerConsensusNodeList | std::ranges::views::transform([](auto const& node) {
            auto nodeIDBin = fromHex(node.nodeID);
            crypto::NodeIDPtr nodeID = std::make_shared<crypto::KeyImpl>(nodeIDBin);
            auto type = magic_enum::enum_cast<consensus::Type>(node.type);
            if (!type)
            {
                BOOST_THROW_EXCEPTION(
                    InvalidConsensusType{} << bcos::Error::ErrorMessage(
                        fmt::format("GetNodeListByType failed, invalid node type: ", node.type)));
            }
            return consensus::ConsensusNode{nodeID, *type,
                node.voteWeight.template convert_to<uint64_t>(), 0,
                boost::lexical_cast<protocol::BlockNumber>(node.enableNumber)};
        }) |
        std::ranges::to<std::vector>();

    auto entries = co_await storage2::readSome(
        storage, std::ranges::views::transform(nodes, [](auto const& node) {
            std::string_view extraKey{node.nodeID->constData(), node.nodeID->size()};
            return executor_v1::StateKeyView{SYS_CONSENSUS, extraKey};
        }));
    for (auto&& [node, entry] : std::ranges::views::zip(nodes, entries))
    {
        if (entry)
        {
            bcostars::ConsensusNode tarsConsensusNode;
            concepts::serialize::decode(entry->get(), tarsConsensusNode);
            node.termWeight = tarsConsensusNode.termWeight;
        }
    }

    LEDGER_LOG(DEBUG) << "GetNodeListByType success" << LOG_KV("nodes size", nodes.size());
    co_return nodes;
}

task::Task<void> tag_invoke(ledger::tag_t<setNodeList> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKey> auto& storage,
    std::ranges::input_range auto&& nodeList, bool forceSet = false)
{
    LEDGER_LOG(DEBUG) << "SetNodeList request";
    auto ledgerNodeList = std::ranges::views::transform(nodeList, [&](auto const& node) {
        ledger::ConsensusNode ledgerNode{.nodeID = node.nodeID->hex(),
            .voteWeight = node.voteWeight,
            .type = std::string(magic_enum::enum_name(node.type)),
            .enableNumber = boost::lexical_cast<std::string>(node.enableNumber)};
        return ledgerNode;
    }) | std::ranges::to<std::vector>();
    auto nodeListEntry = encodeConsensusList(ledgerNodeList);
    co_await storage2::writeOne(storage, executor_v1::StateKey{SYS_CONSENSUS, "key"},
        storage::Entry(std::move(nodeListEntry)));

    auto tarsNodeList = std::ranges::views::filter(nodeList, [&](auto const& node) {
        return forceSet || node.termWeight > 0;
    }) | std::ranges::views::transform([](auto const& node) {
        bcostars::ConsensusNode tarsConsensusNode;
        tarsConsensusNode.nodeID.assign(
            node.nodeID->constData(), node.nodeID->constData() + node.nodeID->size());
        tarsConsensusNode.type = static_cast<int>(node.type);
        tarsConsensusNode.voteWeight = node.voteWeight;
        tarsConsensusNode.termWeight = node.termWeight;
        tarsConsensusNode.enableNumber = node.enableNumber;
        return tarsConsensusNode;
    }) | std::ranges::to<std::vector>();
    if (!tarsNodeList.empty())
    {
        co_await storage2::writeSome(
            storage, std::ranges::views::transform(tarsNodeList, [](auto const& node) {
                bytes data;
                concepts::serialize::encode(node, data);
                return std::make_tuple(
                    executor_v1::StateKey{
                        SYS_CONSENSUS, std::string_view(node.nodeID.data(), node.nodeID.size())},
                    storage::Entry(std::move(data)));
            }));
    }
    LEDGER_LOG(DEBUG) << "SetNodeList success" << LOG_KV("nodeList size", nodeList.size());
}

task::Task<std::optional<SystemConfigEntry>> tag_invoke(ledger::tag_t<getSystemConfig> /*unused*/,
    storage2::ReadableStorage<executor_v1::StateKey> auto& storage, std::string_view key)
{
    if (auto entry =
            co_await storage2::readOne(storage, executor_v1::StateKeyView(SYS_CONFIG, key)))
    {
        co_return bcos::storage::serialize::decode<SystemConfigEntry>(entry->get());
    }
    co_return {};
}

}  // namespace bcos::ledger
