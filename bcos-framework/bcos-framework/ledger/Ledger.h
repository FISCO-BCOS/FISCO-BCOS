#pragma once

#include "GenesisConfig.h"
#include "LedgerConfig.h"
#include "LedgerTypeDef.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/protocol/Block.h"
#include "bcos-framework/protocol/BlockFactory.h"
#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-task/Task.h"
#include <bcos-utilities/LogStream.h>
#include <concepts>
#include <ranges>

#define LEDGER_LOG(LEVEL) BCOS_MODULE_LOG(LEDGER, LEVEL) << LOG_BADGE("LEDGER")

namespace bcos::ledger
{

class LedgerInterface;

namespace detail
{
template <class Storage>
concept LedgerReadableStorage = storage2::ReadableStorage<Storage, executor_v1::StateKeyView>;

template <class Storage>
concept LedgerWritableStorage =
    storage2::WritableStorage<Storage, executor_v1::StateKey, executor_v1::StateValue>;
}  // namespace detail

inline constexpr struct FromStorage
{
} fromStorage{};

inline constexpr struct BuildGenesisBlock
{
    template <class LedgerType>
        requires requires(LedgerType& ledger, GenesisConfig const& genesis,
            ledger::LedgerConfig const& config) { ledger.buildGenesisBlock(genesis, config); }
    task::Task<bool> operator()(LedgerType& ledger, GenesisConfig const& genesis,
        ledger::LedgerConfig const& ledgerConfig) const
    {
        co_return ledger.buildGenesisBlock(genesis, ledgerConfig);
    }
} buildGenesisBlock{};

inline constexpr struct PrewriteBlock
{
    template <class Storage>
    task::Task<void> operator()(LedgerInterface& ledger,
        bcos::protocol::ConstTransactionsPtr transactions, bcos::protocol::Block::ConstPtr block,
        bool withTransactionsAndReceipts, Storage& storage,
        std::optional<bcos::crypto::HashType> blockHashOverride = std::nullopt,
        bool writeNonces = true) const;
} prewriteBlockRows{};

// FIB-104: Routes the entire block (header, hash mappings, nonces, current number,
// tx metadata, transactions, receipts) into the caller-provided storage buffer so
// that a subsequent mergeBack/commit can persist all of it atomically.
//
// NOTE: This bypasses the m_blockStorage / m_stateStorage separation honored by
// PrewriteBlock; transactions and receipts always go to the passed `storage`.
// Only suitable for single-backend deployments (e.g. AIR mode). Archive-mode
// callers that require a separate block-data backend must continue to use
// PrewriteBlock + StoreTransactionsAndReceipts.
inline constexpr struct PrewriteBlockToBuffer
{
    template <class Storage>
    task::Task<void> operator()(LedgerInterface& ledger,
        bcos::protocol::ConstTransactionsPtr transactions, bcos::protocol::Block::ConstPtr block,
        Storage& storage, std::optional<bcos::crypto::HashType> blockHashOverride = std::nullopt,
        bool writeNonces = true,
        std::optional<std::pair<int64_t, int64_t>> parentTotals = std::nullopt,
        bool writeAllTransactions = false) const;
} prewriteBlockToBuffer{};

inline constexpr struct StoreTransactionsAndReceipts
{
    task::Task<void> operator()(LedgerInterface& ledger,
        bcos::protocol::ConstTransactionsPtr transactions,
        bcos::protocol::Block::ConstPtr block) const;
} storeTransactionsAndReceipts{};

inline constexpr struct GetBlockData
{
    task::Task<protocol::Block::Ptr> operator()(
        LedgerInterface& ledger, protocol::BlockNumber blockNumber, int32_t blockFlag) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<protocol::Block::Ptr> operator()(Storage& storage, protocol::BlockNumber blockNumber,
        int32_t blockFlag, protocol::BlockFactory& blockFactory) const;
} getBlockData{};

struct TransactionCount
{
    int64_t total{};
    int64_t failed{};
    bcos::protocol::BlockNumber blockNumber{};
};
inline constexpr struct GetTransactionCount
{
    task::Task<TransactionCount> operator()(LedgerInterface& ledger) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<TransactionCount> operator()(Storage& storage, FromStorage fromStorage) const;
} getTransactionCount{};

inline constexpr struct GetCurrentBlockNumber
{
    task::Task<protocol::BlockNumber> operator()(LedgerInterface& ledger) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<protocol::BlockNumber> operator()(Storage& storage, FromStorage fromStorage) const;
} getCurrentBlockNumber{};

inline constexpr struct GetBlockHash
{
    task::Task<crypto::HashType> operator()(
        LedgerInterface& ledger, protocol::BlockNumber blockNumber) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<std::optional<crypto::HashType>> operator()(
        Storage& storage, protocol::BlockNumber blockNumber, FromStorage fromStorage) const;
} getBlockHash{};

inline constexpr struct GetBlockNumber
{
    task::Task<protocol::BlockNumber> operator()(
        LedgerInterface& ledger, crypto::HashType hash) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<std::optional<protocol::BlockNumber>> operator()(
        Storage& storage, crypto::HashType hash, FromStorage fromStorage) const;
} getBlockNumber{};

using SystemConfigEntry = std::tuple<std::string, protocol::BlockNumber>;
inline constexpr struct GetSystemConfig
{
    task::Task<std::optional<SystemConfigEntry>> operator()(
        LedgerInterface& ledger, std::string_view key) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<std::optional<SystemConfigEntry>> operator()(
        Storage& storage, std::string_view key) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<std::optional<SystemConfigEntry>> operator()(
        Storage& storage, std::string_view key, FromStorage /*unused*/) const
    {
        return (*this)(storage, key);
    }
} getSystemConfig{};

inline constexpr struct GetNodeList
{
    task::Task<consensus::ConsensusNodeList> operator()(
        LedgerInterface& ledger, std::string_view type) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<consensus::ConsensusNodeList> operator()(Storage& storage) const;
} getNodeList{};

inline constexpr struct SetNodeList
{
    template <detail::LedgerWritableStorage Storage, std::ranges::input_range NodeList>
    task::Task<void> operator()(Storage& storage, NodeList&& nodeList, bool forceSet = false) const;
} setNodeList{};

inline constexpr struct GetLedgerConfig
{
    task::Task<void> operator()(LedgerInterface& ledger, LedgerConfig& ledgerConfig) const;
    task::Task<LedgerConfig::Ptr> operator()(LedgerInterface& ledger) const;

    // Read from storage
    task::Task<void> operator()(storage2::ReadableStorage<executor_v1::StateKey> auto& storage,
        LedgerConfig& ledgerConfig, protocol::BlockNumber blockNumber,
        protocol::BlockFactory& blockFactory) const
    {
        co_await tag_invoke(*this, storage, ledgerConfig, blockNumber, blockFactory);
    }
    task::Task<LedgerConfig::Ptr> operator()(
        storage2::ReadableStorage<executor_v1::StateKey> auto& storage,
        protocol::BlockNumber blockNumber, protocol::BlockFactory& blockFactory) const
    {
        auto ledgerConfig = std::make_shared<LedgerConfig>();
        co_await tag_invoke(*this, storage, *ledgerConfig, blockNumber, blockFactory);
        co_return ledgerConfig;
    }
} getLedgerConfig{};

inline constexpr struct GetFeatures
{
    task::Task<Features> operator()(LedgerInterface& ledger) const;
} getFeatures{};

inline constexpr struct GetFeature
{
    /// Read ONE feature flag's enabled state at @p blockNumber (single SYS_CONFIG read,
    /// vs getFeatures' read of every flag). Degrades to false on any read failure, the
    /// same honest scenario-A default as getFeatures' empty-set fallback.
    task::Task<bool> operator()(
        LedgerInterface& ledger, Features::Flag flag, protocol::BlockNumber blockNumber) const;
} getFeature{};

inline constexpr struct GetReceipt
{
    task::Task<protocol::TransactionReceipt::Ptr> operator()(
        LedgerInterface& ledger, crypto::HashType hash) const;

    template <detail::LedgerReadableStorage Storage>
    task::Task<protocol::TransactionReceipt::Ptr> operator()(
        Storage& storage, crypto::HashType hash, protocol::BlockFactory& blockFactory) const;
} getReceipt{};

inline constexpr struct GetTransactions
{
    task::Task<protocol::TransactionsConstPtr> operator()(
        LedgerInterface& ledger, crypto::HashListPtr hashes) const;
} getTransactions{};

inline constexpr struct GetStorageAt
{
    task::Task<std::optional<bcos::storage::Entry>> operator()(LedgerInterface& ledger,
        std::string_view address, std::string_view key, bcos::protocol::BlockNumber number) const;
} getStorageAt{};

inline constexpr struct GetNonceList
{
    task::Task<std::shared_ptr<std::map<protocol::BlockNumber, protocol::NonceListPtr>>> operator()(
        LedgerInterface& ledger, bcos::protocol::BlockNumber startNumber, int64_t offset) const;
} getNonceList{};

template <auto& Tag>
using tag_t = std::decay_t<decltype(Tag)>;
}  // namespace bcos::ledger
