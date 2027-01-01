#pragma once

#include "bcos-framework/bcos-framework/engine/Types.h"
#include "bcos-framework/bcos-framework/protocol/BlobSchedule.h"
#include "bcos-framework/bcos-framework/protocol/Transaction.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-framework/txpool/AdmissionBudget.h"
#include "bcos-protocol/TransactionStatus.h"
#include "bcos-task/Wait.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/Exceptions.h"
#include <boost/multi_index/composite_key.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/mem_fun.hpp>
#include <boost/multi_index/member.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index/sequenced_index.hpp>
#include <boost/multi_index_container.hpp>
#include <algorithm>
#include <chrono>
#include <concepts>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <ranges>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

namespace bcos::txpool
{

DERIVE_BCOS_EXCEPTION(InvalidNonce);
DERIVE_BCOS_EXCEPTION(InvalidTaintedTransaction);
DERIVE_BCOS_EXCEPTION(InvalidBlobTransaction);
/// tryAdd() was handed no transaction. Its siblings above describe a transaction the pool
/// refuses; this one describes a caller that has nothing to offer, which is a wiring defect and
/// not something to report back as a transaction status.
DERIVE_BCOS_EXCEPTION(NullTransaction);

/// The pool's nonce form: a "0x" hex (Web3) or decimal (BCOS) string to int64; nullopt when
/// the string is neither.
std::optional<int64_t> parseNonce(std::string_view nonce);

struct TransactionData
{
    protocol::Transaction::Ptr m_transaction;
    int64_t m_nonce;
    std::size_t m_bodySize;
    int64_t m_importTime;

    int64_t importTime() const;
    crypto::HashType hash() const;
    std::string_view sender() const;
    int64_t nonce() const;
    u256 feeTip() const;
    std::size_t bodySize() const { return m_bodySize; }

    TransactionData(protocol::Transaction::Ptr transaction, int64_t importTime);
};

inline std::size_t blobSidecarSize(engine::BlobTxSidecar const& sidecar)
{
    std::size_t size = 0;
    for (auto const* items : {&sidecar.blobs, &sidecar.commitments, &sidecar.proofs})
    {
        for (auto const& item : *items)
        {
            size += item.size();
        }
    }
    return size;
}

/// Which chain shape the pool serves. The kind fixes two admission rules at once: whether a
/// taken (sender, nonce) is a fee-market decision (the incoming transaction must outbid the
/// stored one, bumpsFee) or first come first served, and whether blob (type-3) transactions
/// are admitted at all.
enum class ChainKind : std::uint8_t
{
    Fisco,  ///< executor v0/v1: FISCO transactions, no fee market, no blobs
    Op,     ///< the OP Stack lane: EIP-1559 fee market, no blobs (Ecotone onwards)
    L1,     ///< vanilla Ethereum: fee market and blob transactions
};

/// A taken (sender, nonce) is priced on every lane that charges EIP-1559 fees; the FISCO
/// lanes have no fee to compare and go first come first served.
inline constexpr bool hasFeeMarket(ChainKind kind)
{
    return kind != ChainKind::Fisco;
}
/// Blob (type-3) transactions are the L1 fee market's point; the OP Stack never carries them
/// (Ecotone onwards) and the FISCO lanes do not know the type.
inline constexpr bool admitsBlobs(ChainKind kind)
{
    return kind == ChainKind::L1;
}

/// The least gas a sealed transaction spends from the block budget: Ethereum's intrinsic
/// minimum (21000, TX_BASE_COST). Every admitted Web3 transaction already carries at least
/// this much, so the floor changes nothing on the L1/OP lanes; it exists for the lanes that
/// do not meter gas (FISCO transactions may declare gasLimit 0), where a budget that never
/// decreased would let one seal take the whole pool into one block.
inline constexpr int64_t c_minSealGas = 21000;

struct MemPoolConfig
{
    ChainKind chainKind = ChainKind::Fisco;
    /// Max pooled transactions; 0 = unlimited (the Fisco default). On overflow, the cheapest
    /// account by static tip key loses its highest-nonce transaction.
    std::size_t capacity = 0;
    /// Milliseconds a transaction may sit in the pool before it is evicted; 0 = never
    /// expires (the Fisco default).
    int64_t txLifetimeMs = 0;
    /// Max pooled transactions per sender, executable and gapped alike; 0 = unlimited (the
    /// Fisco default). A new (sender, nonce) slot past the cap is refused with
    /// SenderTxLimitExceeded; replacing a held nonce does not count. Stricter than geth,
    /// which has no per-account cap on executable transactions (AccountSlots 16 is a
    /// guaranteed minimum under global pressure; AccountQueue 64 bounds gapped ones only).
    std::size_t maxTxsPerSender = 0;
    /// Executable and gapped transaction limits applied when admission supplies the chain nonce.
    std::size_t maxPendingTxsPerSender = 0;
    std::size_t maxQueuedTxsPerSender = 0;
    /// Byte limits for transaction payloads and blob sidecars; 0 = unlimited.
    std::size_t maxTransactionBytes = 0;
    std::size_t maxTotalTransactionBytes = 0;
    std::size_t maxTotalBlobBytes = 0;
    /// EIP-4844: max blob versioned hashes one transaction may carry (L1 only).
    std::size_t maxBlobsPerTransaction = 6;
    /// When set (EL mode), the per-transaction blob limit resolves dynamically instead of
    /// reading the static field above: the EIP-7840 schedule (blobForks) is evaluated at
    /// the chain-head timestamp this provider returns, in seconds. A BPO bump activating
    /// while the node runs takes effect without a restart, and a chain still syncing
    /// behind wall-clock time is gated by the fork its head is actually on.
    std::function<uint64_t()> headTimestampSeconds{};
    /// Canonical head used to reject validation results captured before a chain update.
    std::function<crypto::HashType()> headHash{};
    protocol::BlobForkTimes blobForks{};
    std::function<int64_t()> clock{};
    int64_t cleanupIntervalMs = 1000;
    int64_t statsIntervalMs = 60 * 1000;
};

/// Static fee keys of a transaction, without the block's base fee: the most the
/// transaction can pay. BCOS-native transactions carry no fee market and key to 0.
inline u256 feeTipKey(protocol::Transaction const& transaction)
{
    if (auto const& tip = transaction.maxPriorityFeePerGas(); tip.has_value())
    {
        return *tip;
    }
    if (auto const& gasPrice = transaction.gasPrice(); gasPrice.has_value())
    {
        return *gasPrice;
    }
    return 0;
}

inline u256 feeCapKey(protocol::Transaction const& transaction)
{
    if (auto const& feeCap = transaction.maxFeePerGas(); feeCap.has_value())
    {
        return *feeCap;
    }
    if (auto const& gasPrice = transaction.gasPrice(); gasPrice.has_value())
    {
        return *gasPrice;
    }
    return 0;
}

/// The priority fee the transaction effectively pays under @p baseFee (geth's
/// effectiveTip): min(tipCap, feeCap - baseFee), clamped at zero.
inline u256 effectivePriorityTip(protocol::Transaction const& transaction, u256 const& baseFee)
{
    auto const feeCap = feeCapKey(transaction);
    if (feeCap <= baseFee)
    {
        return 0;
    }
    return std::min(feeTipKey(transaction), feeCap - baseFee);
}

/// The replacement rule (geth's PriceBump = 10%): the incoming transaction must bump its
/// execution tip cap and fee cap, plus the blob fee cap for a type-3 transaction. Blob and
/// non-blob transactions cannot replace each other. Computed exactly in u512.
inline bool bumpsFee(protocol::Transaction const& stored, protocol::Transaction const& incoming)
{
    auto const storedBlob = !stored.blobVersionedHashes().empty();
    auto const incomingBlob = !incoming.blobVersionedHashes().empty();
    if (storedBlob != incomingBlob)
    {
        return false;
    }
    auto const executionFeesBump = u512(feeTipKey(incoming)) * 10 >= u512(feeTipKey(stored)) * 11 &&
                                   u512(feeCapKey(incoming)) * 10 >= u512(feeCapKey(stored)) * 11;
    if (!storedBlob)
    {
        return executionFeesBump;
    }
    auto const incomingBlobFee = incoming.maxFeePerBlobGas().value_or(0);
    auto const storedBlobFee = stored.maxFeePerBlobGas().value_or(0);
    return executionFeesBump && u512(incomingBlobFee) * 10 >= u512(storedBlobFee) * 11;
}

/// One entry of MemPoolImpl::snapshotPendingQueued.
struct PooledTransaction
{
    protocol::Transaction::Ptr transaction;
    int64_t nonce = 0;
    bool pending = false;  ///< sealable now (false = queued)
};

struct MemPoolStats
{
    std::size_t transactions = 0;
    std::size_t transactionBytes = 0;
    std::size_t blobBytes = 0;
    uint64_t expiredTransactions = 0;
    uint64_t capacityEvictedTransactions = 0;
};

template <class TransactionsType>
concept InputTransactions =
    std::ranges::input_range<TransactionsType> &&
    std::same_as<std::ranges::range_value_t<TransactionsType>, protocol::Transaction::Ptr>;

template <class InputHashesType>
concept InputHashes =
    std::ranges::input_range<InputHashesType> &&
    std::same_as<std::ranges::range_value_t<InputHashesType>, bcos::crypto::HashType>;

template <class SenderNonceTuple>
concept SenderNonce = requires(SenderNonceTuple senderNonce) {
    { std::get<0>(senderNonce) } -> std::convertible_to<std::string_view>;
    { std::get<1>(senderNonce) } -> std::convertible_to<int64_t>;
};


template <class SenderNoncesType>
concept SenderNonces = std::ranges::input_range<SenderNoncesType> &&
                       SenderNonce<std::ranges::range_value_t<SenderNoncesType>>;


class MemPoolImpl
{
private:
    // Transactions: A boost::multi_index_container that maintains multiple indexes over
    // TransactionData for different query patterns and ordering policies.
    //
    // 该容器为交易缓存的多索引结构，针对不同访问/遍历需求建立多个索引，便于快速按哈希查找、
    // 按账户与 nonce 顺序扫描，以及按发送者聚合遍历，同时保留插入顺序。
    //
    // Index layout 索引布局（get<N>() 对应关系）：
    //   0 -> SenderNonceIndex（ordered_unique by (sender, nonce)）
    //        - 保证同一 sender 下 nonce 的唯一性与有序性；
    //        - 便于按照 (sender, currentNonce..) 连续扫描，用于 seal / remove等流程；
    //   1 -> HashIndex（hashed_unique by tx hash）
    //        - 按交易哈希 O(1) 近似查找/去重，用于交易按 hash 去重；
    //   2 -> SenderIndex（hashed_non_unique by sender）
    //        - 快速按发送者分组遍历（一个 sender 对应多笔交易），用于按 sender 遍历；
    //   3 -> SequenceIndex（sequenced）
    //        - 维护插入顺序（FIFO），便于基于时间/先来先服务的策略，用于超时淘汰；
    //   4 -> PriceIndex（ordered_non_unique by (feeTip, hash)）
    //        - 对数复杂度定位低价账户，用于容量和字节预算淘汰；
    //
    // Notes:
    // - ordered_unique composite key uses (sender, nonce) to avoid duplicates and keep
    //   per-sender nonce strictly increasing when scanning.
    // - hashed_unique by hash prevents duplicate transactions with the same hash.
    // - hashed_non_unique by sender supports grouping operations across all txs of a sender.
    // - sequenced keeps push order; useful for strategies relying on arrival order.
    //
    // 注意：本结构仅添加索引与顺序语义，不改变交易对象本身；增删改查均通过对应索引视图完成。
    using Transactions = boost::multi_index_container<TransactionData,
        boost::multi_index::indexed_by<
            boost::multi_index::ordered_unique<
                boost::multi_index::composite_key<TransactionData,
                    boost::multi_index::const_mem_fun<TransactionData, std::string_view,
                        &TransactionData::sender>,
                    boost::multi_index::const_mem_fun<TransactionData, int64_t,
                        &TransactionData::nonce>>,
                boost::multi_index::composite_key_compare<std::less<>, std::less<>>>,
            boost::multi_index::hashed_unique<boost::multi_index::const_mem_fun<TransactionData,
                bcos::crypto::HashType, &TransactionData::hash>>,
            boost::multi_index::hashed_non_unique<boost::multi_index::const_mem_fun<TransactionData,
                std::string_view, &TransactionData::sender>>,
            boost::multi_index::sequenced<>,
            boost::multi_index::ordered_non_unique<boost::multi_index::composite_key<
                TransactionData,
                boost::multi_index::const_mem_fun<TransactionData, u256, &TransactionData::feeTip>,
                boost::multi_index::const_mem_fun<TransactionData, bcos::crypto::HashType,
                    &TransactionData::hash>>>>>;

    struct SenderCosts
    {
        u512 maxCost = 0;
        u512 value = 0;
    };
    Transactions m_transactions;
    std::unordered_map<std::string, SenderCosts> m_senderCosts;
    std::size_t m_transactionBytes = 0;
    std::size_t m_blobBytes = 0;
    /// EIP-4844 blob sidecars of pooled blob transactions, keyed by transaction hash (L1
    /// only; the Fisco and Op pools never admit blob transactions). Registered atomically with the
    /// admission that carries them and dropped at every eviction point below, so the map
    /// can never hold a sidecar whose transaction is gone. The map and m_blobBytes are guarded by
    /// m_mutex.
    std::unordered_map<crypto::HashType, engine::BlobTxSidecar> m_blobSidecars;
    // Allocate the shared history when its first consumer starts listening. The pool mutex
    // protects both the admission decision and publication, so hashes are ordered by admission.
    std::vector<crypto::HashType> m_pendingAdmissions;
    uint64_t m_nextPendingAdmission = 0;
    // mutable: the const query entries (blobSidecar / blobsByVersionedHashes) lock it too.
    mutable std::mutex m_mutex;
    MemPoolConfig m_config;
    uint64_t m_expiredTransactions = 0;
    uint64_t m_capacityEvictedTransactions = 0;
    std::mutex m_cleanupMutex;
    std::condition_variable m_cleanupCv;
    std::thread m_cleanupThread;
    bool m_cleanupStopped = false;

    int64_t currentTime() const
    {
        return m_config.clock ? m_config.clock() : static_cast<int64_t>(utcTime());
    }

    /// The mempool stores the sender as raw address bytes (TransactionImpl::sender());
    /// convert them to an evmc_address so EVMAccount resolves the same account table path
    /// the executor writes and reads.
    static evmc_address senderToAddress(std::string_view sender)
    {
        evmc_address addr{};
        if (sender.size() >= sizeof(addr.bytes))
        {
            std::copy_n(sender.begin(), sizeof(addr.bytes), addr.bytes);
        }
        return addr;
    }

    /// The sender's committed account nonce in @p state (0 for an absent account). The raw
    /// sender bytes go through the evmc_address overload so the read finds the account table
    /// path the executor writes (see senderToAddress).
    static int64_t accountNonce(auto& state, std::string_view sender)
    {
        ledger::account::EVMAccount account(
            state, senderToAddress(sender), ledger::account::nodeAddressTableMode());
        int64_t nonce = 0;
        if (auto nonceStr = task::syncWait(account.nonce()))
        {
            if (auto result =
                    std::from_chars(nonceStr->data(), nonceStr->data() + nonceStr->size(), nonce);
                result.ec != std::errc{})
            {
                bcos::throwTrace(InvalidNonce{} << bcos::errinfo_comment(*nonceStr));
            }
        }
        return nonce;
    }

    /// What the pool does when (sender, nonce) is already taken and there is no fee market to
    /// price it (with one, bumpsFee decides on both entries): the one policy difference
    /// between its two entries, kept as a value so admission has one implementation, not two.
    enum class OnTakenNonce : std::uint8_t
    {
        Replace,  ///< add(): the newer transaction takes the slot
        Refuse,   ///< tryAdd(): first come first served
    };
    /// Shared body of add() and tryAdd(); the caller holds m_mutex. A blob sidecar handed
    /// in with the transaction is registered on the same admission step (and the replaced
    /// transaction's sidecar dropped on a taken-nonce replacement), so the pool never
    /// observes a blob transaction without its sidecar.
    protocol::TransactionStatus insertLocked(protocol::Transaction::Ptr transaction,
        OnTakenNonce onTakenNonce, std::optional<engine::BlobTxSidecar> sidecar,
        AdmissionBudget const* budget);
    bool senderQuotaExceededLocked(TransactionData const& candidate, u256 const& chainNonce);
    u512 pendingCostLocked(std::string_view sender, std::string_view excludeNonce,
        protocol::CostBasis basis, std::optional<u256> const& fromNonce);

    void eraseBlobSidecarLocked(crypto::HashType const& hash)
    {
        if (auto it = m_blobSidecars.find(hash); it != m_blobSidecars.end())
        {
            m_blobBytes -= blobSidecarSize(it->second);
            m_blobSidecars.erase(it);
        }
    }

    void registerBlobSidecarLocked(
        crypto::HashType const& hash, std::optional<engine::BlobTxSidecar>& sidecar)
    {
        if (sidecar)
        {
            m_blobBytes += blobSidecarSize(*sidecar);
            m_blobSidecars.emplace(hash, std::move(*sidecar));
        }
    }

    void registerTransactionCostsLocked(TransactionData const& data)
    {
        auto& costs = m_senderCosts[std::string(data.sender())];
        costs.maxCost += protocol::maxCost(*data.m_transaction);
        costs.value += data.m_transaction->value();
    }

    template <class Index>
    auto eraseTransactionLocked(Index& index, typename Index::iterator it)
        -> decltype(index.erase(it))
    {
        eraseBlobSidecarLocked(it->hash());
        m_transactionBytes -= it->bodySize();
        std::string const sender{it->sender()};
        auto& costs = m_senderCosts.at(sender);
        costs.maxCost -= protocol::maxCost(*it->m_transaction);
        costs.value -= it->m_transaction->value();
        if (m_transactions.get<2>().count(sender) == 1)
        {
            m_senderCosts.erase(sender);
        }
        return index.erase(it);
    }

    /// Drop transactions older than the configured lifetime; a no-op when the lifetime
    /// is 0 (the default; the FISCO lanes never set it). The sequenced index is insertion order and
    /// every insert stamps importTime, so the expired transactions form a prefix of it.
    void evictExpiredLocked()
    {
        if (m_config.txLifetimeMs <= 0)
        {
            return;
        }
        auto const cutoff = currentTime() - m_config.txLifetimeMs;
        auto& sequenceIndex = m_transactions.get<3>();
        while (!sequenceIndex.empty() && sequenceIndex.front().importTime() < cutoff)
        {
            eraseTransactionLocked(sequenceIndex, sequenceIndex.begin());
            ++m_expiredTransactions;
        }
    }

    /// Evict the highest nonce of the account containing the cheapest transaction. Choosing
    /// the suffix preserves the account's executable prefix and uses the ordered price index.
    void evictOverCapacityLocked()
    {
        auto const overCapacity = [this] {
            return (m_config.capacity != 0 && m_transactions.size() > m_config.capacity) ||
                   (m_config.maxTotalTransactionBytes != 0 &&
                       m_transactionBytes > m_config.maxTotalTransactionBytes) ||
                   (m_config.maxTotalBlobBytes != 0 && m_blobBytes > m_config.maxTotalBlobBytes);
        };
        while (overCapacity())
        {
            auto& priceIndex = m_transactions.get<4>();
            std::string const sender{priceIndex.begin()->sender()};
            auto& nonceIndex = m_transactions.get<0>();
            auto tail = nonceIndex.upper_bound(
                std::make_tuple(sender, std::numeric_limits<int64_t>::max()));
            --tail;
            eraseTransactionLocked(nonceIndex, tail);
            ++m_capacityEvictedTransactions;
        }
    }

    std::vector<std::string> sendersSnapshot()
    {
        std::vector<std::string> senders;
        std::unique_lock lock(m_mutex);
        evictExpiredLocked();
        auto const& senderIndex = m_transactions.get<2>();
        for (auto const& data : senderIndex)
        {
            if (senders.empty() || senders.back() != data.sender())
            {
                senders.emplace_back(data.sender());
            }
        }
        return senders;
    }

    static std::unordered_map<std::string, int64_t> readAccountNonces(
        auto& state, std::vector<std::string> const& senders)
    {
        std::unordered_map<std::string, int64_t> nonces;
        nonces.reserve(senders.size());
        for (auto const& sender : senders)
        {
            nonces.emplace(sender, accountNonce(state, sender));
        }
        return nonces;
    }

    void add(protocol::Transaction::Ptr transaction);
    void removeBySenderNonces(SenderNonces auto senderNonces)
    {
        auto& senderNonceIndex = m_transactions.get<0>();

        for (auto&& [sender, nonce] : senderNonces)
        {
            auto start = senderNonceIndex.lower_bound(std::make_tuple(sender, 0));
            auto end = senderNonceIndex.upper_bound(std::make_tuple(sender, nonce));
            for (auto it = start; it != end;)
            {
                it = eraseTransactionLocked(senderNonceIndex, it);
            }
        }
    }

public:
    /// The default config is the FISCO-lane pool; the Ethereum lanes pass a config.
    explicit MemPoolImpl(MemPoolConfig config = {}) : m_config(std::move(config)) {}
    ~MemPoolImpl();

    void startCleanup();
    void stopCleanup();
    MemPoolStats stats() const
    {
        std::lock_guard lock(m_mutex);
        return MemPoolStats{.transactions = m_transactions.size(),
            .transactionBytes = m_transactionBytes,
            .blobBytes = m_blobBytes,
            .expiredTransactions = m_expiredTransactions,
            .capacityEvictedTransactions = m_capacityEvictedTransactions};
    }

    MemPoolConfig const& config() const { return m_config; }

    std::size_t size() const
    {
        std::lock_guard lock(m_mutex);
        return m_transactions.size();
    }
    std::size_t transactionBytes() const
    {
        std::lock_guard lock(m_mutex);
        return m_transactionBytes;
    }
    std::size_t blobBytes() const
    {
        std::lock_guard lock(m_mutex);
        return m_blobBytes;
    }

    /// The per-transaction blob limit in force now: the EIP-7840 schedule resolved at the
    /// chain head's timestamp when the config wires a provider (EL mode), else the static
    /// field. Pre-Cancun heads resolve to the zero schedule (maxBlobs 0: no blobs).
    std::size_t maxBlobsPerTransaction() const
    {
        if (m_config.headTimestampSeconds)
        {
            return static_cast<std::size_t>(protocol::blobScheduleForTimestamp(
                m_config.blobForks, m_config.headTimestampSeconds())
                    .maxBlobs);
        }
        return m_config.maxBlobsPerTransaction;
    }

    /// The per-BLOCK blob limit (EIP-7840 max blobs) for a block sealed at
    /// @p timestampSeconds: the timestamp-keyed schedule when the config wires a
    /// provider (EL mode), else the static per-transaction field — a statically
    /// configured L1 chain runs one fixed fork, whose per-block and per-transaction
    /// maxima coincide. A Fisco or Op pool never holds blob transactions (admission refuses
    /// them), so the cap never binds there.
    std::size_t maxBlobsPerBlock(uint64_t timestampSeconds) const
    {
        if (m_config.headTimestampSeconds)
        {
            return static_cast<std::size_t>(
                protocol::blobScheduleForTimestamp(m_config.blobForks, timestampSeconds).maxBlobs);
        }
        return m_config.maxBlobsPerTransaction;
    }

    void add(InputTransactions auto transactions)
    {
        std::unique_lock lock(m_mutex);
        for (auto&& transaction : transactions)
        {
            add(std::forward<decltype(transaction)>(transaction));
        }
    }

    /// Admit one transaction and SAY what happened. add() above answers nothing, and its four
    /// silent endings are not equally harmless:
    ///
    ///   no computable hash / unreadable nonce -- nothing is stored, so a caller that reports
    ///   success on the strength of add() having returned hands its user a transaction hash for
    ///   a transaction the pool does not hold, and the user polls for a receipt until they give
    ///   up;
    ///   taken (sender, nonce) -- the newer transaction REPLACES the stored one (with a fee
    ///   market, only when it bumps the fee), so it is an EARLIER submitter whose hash
    ///   quietly stops being pollable;
    ///   duplicate hash -- the transaction is in the pool (someone already submitted it), and
    ///   the only thing lost is the caller's ability to tell that from a fresh admission.
    ///
    /// The two entries also differ on that taken pair, but only where there is no fee market
    /// (ChainKind::Fisco): this one refuses -- first come first served, what the other pool
    /// does (MemoryStorage's insertMemoryNonce) -- while add() replaces. With a fee market
    /// (Op, L1) the pair is priced on both entries: the incoming transaction replaces the
    /// stored one when it bumps every fee cap by 10% (bumpsFee) and is ReplacementUnderpriced
    /// otherwise, which is what gives eth_sendRawTransaction and gossip geth's replace-by-fee.
    ///
    /// Refusing and reserving are ONE step here, under the same lock as the lookup. Asking the
    /// pool whether a pair is free and then adding it would be two, and two admissions racing
    /// through that gap both pass -- the TOCTOU FIB-51 removed from the other pool.
    ///
    /// @return None when the transaction is now in the pool; AlreadyInTxPool, NonceCheckFail,
    /// ReplacementUnderpriced, SenderTxLimitExceeded, TxPoolIsFull, InsufficientFunds,
    /// StaleAdmission or Malformed when it is not. THROWS on a
    /// null or tainted transaction, and on a blob transaction where the kind admits none: none
    /// of those is a verdict about an otherwise well-formed transaction -- they mean the caller
    /// skipped admission, so they must not be reportable as one of its statuses. On L1 a blob
    /// transaction is admitted like any other.
    ///
    /// A blob transaction's EIP-4844 sidecar (network-wrapper payload) is registered
    /// atomically with the admission: passing it separately would open a window in which a
    /// seal could pick the transaction without its sidecar. An enabled AdmissionBudget also
    /// rechecks the sender's balance, quotas, and canonical head in the same critical section.
    protocol::TransactionStatus tryAdd(protocol::Transaction::Ptr transaction,
        std::optional<engine::BlobTxSidecar> sidecar = std::nullopt,
        AdmissionBudget const* budget = nullptr);

    static constexpr size_t PENDING_ADMISSION_HISTORY_CAPACITY = 4096;

    /// Start reading successful tryAdd() events at the next admission. Each consumer owns its
    /// cursor. Once enabled, the pool retains at most PENDING_ADMISSION_HISTORY_CAPACITY hashes.
    uint64_t pendingAdmissionCursor();

    /// Read from the caller's cursor, inclusive. nullopt means the requested history is gone.
    std::optional<std::vector<crypto::HashType>> pendingAdmissions(uint64_t cursor) const;

    /// The most the sender's pooled transactions can cost together (Σ protocol::costAt on
    /// @p basis, 512-bit), leaving out the one at @p excludeNonce (the slot an incoming transaction
    /// would replace) and any below @p fromNonce, which the caller's selected state already paid
    /// for. The pending balance budget: admission charges a new transaction
    /// against this on top of its own cost (geth's ValidateTransactionWithState +
    /// list.totalcost), so a sender cannot pool more than its balance funds.
    /// Every eligible pooled nonce counts, including gapped transactions unlocked by a
    /// gap-filling transaction. This method provides the validator's early rejection; tryAdd
    /// repeats the reservation under the pool lock when its AdmissionBudget is supplied, so
    /// concurrent submissions cannot overdraw the same balance snapshot.
    /// @p basis is the chain's cost basis (protocol::CostBasis): the full maxCost where gas is
    /// charged, the value alone on a free-gas chain -- the same basis admission charges the new
    /// transaction on. No default: the validator decides the basis once, callers forward it.
    u512 pendingCost(std::string_view sender, std::string_view excludeNonce,
        protocol::CostBasis basis, std::optional<u256> const& fromNonce = std::nullopt);

    /// The sidecar of a pooled blob transaction, or nullopt when the transaction is not
    /// pooled or carries none.
    std::optional<engine::BlobTxSidecar> blobSidecar(crypto::HashType const& txHash) const
    {
        std::unique_lock lock(m_mutex);
        if (auto it = m_blobSidecars.find(txHash); it != m_blobSidecars.end())
        {
            return it->second;
        }
        return std::nullopt;
    }

    /// Whether a sidecar is registered for @p txHash — the existence probe for callers that
    /// do not need the payload (blobSidecar() copies the whole sidecar, blobs included).
    bool hasBlobSidecar(crypto::HashType const& txHash) const
    {
        std::unique_lock lock(m_mutex);
        return m_blobSidecars.contains(txHash);
    }

    /// Invoke @p visitor with the registered sidecar under the pool lock, avoiding the
    /// whole-sidecar copy blobSidecar() makes. @return false when none is registered.
    bool visitBlobSidecar(crypto::HashType const& txHash, auto&& visitor) const
    {
        std::unique_lock lock(m_mutex);
        auto const it = m_blobSidecars.find(txHash);
        if (it == m_blobSidecars.end())
        {
            return false;
        }
        visitor(it->second);
        return true;
    }

    /// engine_getBlobsV1's pool half: for every requested versioned hash, the pooled blob
    /// item whose commitment hashes to it (sha256(commitment) with the 0x01 version byte).
    /// Versioned hashes are recomputed per call; the pool is small and this is a rare CL
    /// recovery path, so no versioned-hash index is kept.
    std::vector<std::optional<engine::BlobItem>> blobsByVersionedHashes(
        std::span<const crypto::HashType> versionedHashes) const;

    /// Pick the block's transactions against a GAS budget, not a count: @p gasLimit is the
    /// block gasLimit the header will carry and every emitted transaction's gasLimit() is
    /// debited from it, so the block the executor is handed already fits (geth's
    /// commitTransactions over its gasPool). A transaction that does not fit ends its
    /// sender's run for this block — the later nonces cannot follow it — and the walk goes on
    /// with the other senders; nothing is dropped from the pool.
    void seal(int64_t gasLimit,
        storage2::ReadWriteStorage<executor_v1::StateKeyView, executor_v1::StateValue> auto& state,
        std::output_iterator<protocol::Transaction::Ptr> auto out)
    {
        auto const senders = sendersSnapshot();
        auto const nonces = readAccountNonces(state, senders);
        int64_t gasLeft = gasLimit;
        std::unique_lock lock(m_mutex);
        auto& senderNonceIndex = m_transactions.get<0>();
        for (auto const& sender : senders)
        {
            if (gasLeft <= 0)
            {
                break;
            }
            auto currentNonce = nonces.at(sender);
            for (auto nonceIt = senderNonceIndex.lower_bound(std::make_tuple(sender, currentNonce));
                nonceIt != senderNonceIndex.end() && nonceIt->sender() == sender &&
                nonceIt->nonce() == currentNonce;
                ++nonceIt)
            {
                auto const gas =
                    std::max<int64_t>(nonceIt->m_transaction->gasLimit(), c_minSealGas);
                if (gas > gasLeft)
                {
                    break;
                }
                gasLeft -= gas;
                ++currentNonce;
                *out++ = nonceIt->m_transaction;
            }
        }
    }

    /// Fee-market seal (the L1 and OP lanes): the per-sender selection is the same gapless
    /// prefix as seal() above, but the prefixes are emitted ordered by effective priority fee
    /// — geth's best_transactions(): one cursor per sender walks that sender's executable
    /// nonces, and a heap picks the best cursor head by (effectivePriorityTip desc, hash
    /// asc). @p baseFee is the block's base fee. A head whose fee cap is below it cannot pay
    /// for this block and ends its sender's walk right there (geth's
    /// Pending(PendingFilter{BaseFee}) cuts the executable list at the first such nonce); the
    /// transaction is NOT dropped — it stays pooled for a block whose base fee has come down.
    /// That gate is what makes the admission/seal gap harmless: admission prices against the
    /// chain head's base fee, one EIP-1559 step behind the block being built. A fee cap equal
    /// to the base fee is still includable, with tip 0. @p gasLimit is the block gas budget,
    /// debited per emitted transaction as in seal() above; a head that does not fit pops its
    /// sender for this block (geth's txs.Pop()) and the heap moves on.
    void seal(int64_t gasLimit,
        storage2::ReadWriteStorage<executor_v1::StateKeyView, executor_v1::StateValue> auto& state,
        std::output_iterator<protocol::Transaction::Ptr> auto out, u256 const& baseFee)
    {
        auto const senders = sendersSnapshot();
        auto const nonces = readAccountNonces(state, senders);
        int64_t gasLeft = gasLimit;
        std::unique_lock lock(m_mutex);
        auto& senderNonceIndex = m_transactions.get<0>();

        using SenderNonceIt = decltype(senderNonceIndex.begin());
        struct Cursor
        {
            u256 tip;
            crypto::HashType hash;
            std::string_view sender;
            SenderNonceIt it;
            int64_t nextNonce;
        };
        // std::priority_queue keeps the "largest" element on top: the highest effective
        // tip, ties broken by the smaller hash for determinism.
        auto cursorLess = [](Cursor const& a, Cursor const& b) {
            if (a.tip != b.tip)
            {
                return a.tip < b.tip;
            }
            return a.hash > b.hash;
        };
        std::priority_queue<Cursor, std::vector<Cursor>, decltype(cursorLess)> heap(cursorLess);
        // The base-fee gate from the doc comment above: a strict <, as geth's filter.
        auto const affordable = [&baseFee](protocol::Transaction const& transaction) {
            return feeCapKey(transaction) >= baseFee;
        };

        for (auto const& sender : senders)
        {
            auto const currentNonce = nonces.at(sender);
            auto it = senderNonceIndex.lower_bound(std::make_tuple(sender, currentNonce));
            if (it != senderNonceIndex.end() && it->sender() == sender &&
                it->nonce() == currentNonce && affordable(*it->m_transaction))
            {
                heap.push(Cursor{.tip = effectivePriorityTip(*it->m_transaction, baseFee),
                    .hash = it->hash(),
                    .sender = sender,
                    .it = it,
                    .nextNonce = currentNonce + 1});
            }
        }

        while (!heap.empty() && gasLeft > 0)
        {
            auto cursor = heap.top();
            heap.pop();
            auto const gas = std::max<int64_t>(cursor.it->m_transaction->gasLimit(), c_minSealGas);
            if (gas > gasLeft)
            {
                continue;  // pops the sender: its later nonces cannot follow a skipped head
            }
            gasLeft -= gas;
            *out++ = cursor.it->m_transaction;
            // Advance the cursor inside the same sender's gapless prefix; a nonce gap
            // stops this sender for the block, exactly like seal()'s prefix walk, and so
            // does a fee cap below the base fee (the later nonces cannot jump over it).
            auto next = std::next(cursor.it);
            if (next != senderNonceIndex.end() && next->sender() == cursor.sender &&
                next->nonce() == cursor.nextNonce && affordable(*next->m_transaction))
            {
                heap.push(Cursor{.tip = effectivePriorityTip(*next->m_transaction, baseFee),
                    .hash = next->hash(),
                    .sender = cursor.sender,
                    .it = next,
                    .nextNonce = cursor.nextNonce + 1});
            }
        }
    }

    void remove(storage2::ReadableStorage<executor_v1::StateKeyView> auto& state)
    {
        auto const senders = sendersSnapshot();
        auto const nonces = readAccountNonces(state, senders);
        std::unique_lock lock(m_mutex);
        auto& senderNonceIndex = m_transactions.get<0>();
        for (auto const& sender : senders)
        {
            if (auto const nonce = nonces.at(sender); nonce > 0)
            {
                auto start = senderNonceIndex.lower_bound(std::make_tuple(sender, 0));
                auto end = senderNonceIndex.upper_bound(std::make_tuple(sender, nonce - 1));
                for (auto eraseIt = start; eraseIt != end;)
                {
                    eraseIt = eraseTransactionLocked(senderNonceIndex, eraseIt);
                }
            }
        }
    }

    /// Advance an account nonce through the sender's gapless run in the live pool.
    u256 pendingNonce(std::string_view sender, u256 nonce) const
    {
        if (nonce > std::numeric_limits<int64_t>::max())
        {
            return nonce;
        }
        std::lock_guard lock(m_mutex);
        auto const& index = m_transactions.get<0>();
        for (auto it = index.lower_bound(std::make_tuple(sender, nonce.convert_to<int64_t>()));
            it != index.end() && it->sender() == sender && it->nonce() == nonce; ++it)
        {
            ++nonce;
        }
        return nonce;
    }

    /// Own a copy of the hash-index entry across subsequent state and ledger reads.
    std::optional<TransactionData> findTransaction(crypto::HashType const& hash) const
    {
        std::lock_guard lock(m_mutex);
        auto const& index = m_transactions.get<1>();
        auto const it = index.find(hash);
        return it == index.end() ? std::nullopt : std::optional{*it};
    }

    /// As in snapshotPendingQueued, hide transactions whose nonce @p state has consumed.
    static bool isUnconfirmed(TransactionData const& transaction, auto& state)
    {
        return transaction.nonce() >= accountNonce(state, transaction.sender());
    }

    /// The txpool RPC snapshot against @p state. Pending is the sender's gapless run from its
    /// account nonce, and queued contains the transactions beyond a gap. Executed transactions
    /// stay in the pool for rewind but are absent from this snapshot. State reads run after
    /// copying the pool and releasing its lock.
    std::vector<PooledTransaction> snapshotPendingQueued(auto& state)
    {
        std::vector<PooledTransaction> out;
        {
            std::unique_lock lock(m_mutex);
            for (auto const& data : m_transactions.get<0>())  // (sender, nonce) order
            {
                out.push_back({data.m_transaction, data.nonce(), false});
            }
        }
        std::string_view sender;
        int64_t expected = 0;
        auto visible = out.begin();
        for (auto it = out.begin(); it != out.end(); ++it)
        {
            auto const currentSender = it->transaction->sender();
            if (it == out.begin() || currentSender != sender)
            {
                expected = accountNonce(state, currentSender);
            }
            // The transaction that held the previous sender view can be overwritten below.
            sender = currentSender;
            if (it->nonce < expected)
            {
                continue;
            }
            it->pending = it->nonce == expected;
            expected += it->pending && expected < std::numeric_limits<int64_t>::max();
            if (visible != it)
            {
                *visible = std::move(*it);
            }
            ++visible;
        }
        out.erase(visible, out.end());
        return out;
    }

    /// Drop txs by hash during OP and L1 payload building.
    void removeByHash(std::span<bcos::crypto::HashType const> hashes)
    {
        std::unique_lock lock(m_mutex);
        auto& hashIndex = m_transactions.get<1>();
        for (auto const& hash : hashes)
        {
            if (auto it = hashIndex.find(hash); it != hashIndex.end())
            {
                eraseTransactionLocked(hashIndex, it);
            }
        }
    }

    void remove(InputHashes auto hashes)
    {
        std::unordered_map<std::string_view, int64_t> senderNonceMap;
        std::unique_lock lock(m_mutex);
        auto& hashIndex = m_transactions.get<1>();
        for (const auto& hash : hashes)
        {
            if (auto it = hashIndex.find(hash); it != hashIndex.end())
            {
                if (auto nonceIt = senderNonceMap.find(it->sender());
                    nonceIt != senderNonceMap.end())
                {
                    nonceIt->second = std::max(it->nonce(), nonceIt->second);
                }
                else
                {
                    senderNonceMap.emplace(it->sender(), it->nonce());
                }
            }
        }
        removeBySenderNonces(std::ranges::views::all(senderNonceMap));
    }

    template <InputHashes TransactionHashes>
    std::vector<protocol::Transaction::Ptr> get(TransactionHashes hashes)
    {
        std::vector<protocol::Transaction::Ptr> transactions;
        if constexpr (std::ranges::sized_range<TransactionHashes>)
        {
            transactions.reserve(hashes.size());
        }
        std::unique_lock lock(m_mutex);
        auto& hashIndex = m_transactions.get<1>();
        for (const auto& hash : hashes)
        {
            if (auto it = hashIndex.find(hash); it != hashIndex.end())
            {
                transactions.emplace_back(it->m_transaction);
            }
            else
            {
                transactions.emplace_back();
            }
        }
        return transactions;
    }
};

}  // namespace bcos::txpool
