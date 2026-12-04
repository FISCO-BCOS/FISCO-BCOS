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
 * @file Web3NonceChecker.h
 * @author: kyonGuo
 * @date 2024/8/26
 */

#pragma once
#include "bcos-protocol/TransactionStatus.h"
#include <bcos-framework/ledger/LedgerInterface.h>
#include <bcos-framework/storage2/MemoryStorage.h>
#include <bcos-framework/txpool/TxPoolTypeDef.h>
#include <concepts>
#include <functional>
#include <ranges>

namespace bcos::txvalidator
{
constexpr static uint16_t DefaultBucketSize = 256;
struct PairHash
{
    // Hash both pair.first (sender) and pair.second (nonce) so that different nonces from the
    // same sender land in different buckets and can be independently looked up (FIB-52).
    // Uses std::string_view for consistent hashing regardless of the concrete string type.
    template <std::convertible_to<std::string_view> First,
        std::convertible_to<std::string_view> Second>
    std::size_t operator()(const std::pair<First, Second>& pair) const
    {
        std::size_t seed = 0;
        boost::hash_combine(seed, std::string_view{pair.first});
        boost::hash_combine(seed, std::string_view{pair.second});
        return seed;
    }
    template <std::convertible_to<std::string_view> LFirst,
        std::convertible_to<std::string_view> LSecond, std::convertible_to<std::string_view> RFirst,
        std::convertible_to<std::string_view> RSecond>
    bool operator()(
        const std::pair<LFirst, LSecond>& lhs, const std::pair<RFirst, RSecond>& rhs) const
    {
        return std::string_view{lhs.first} == std::string_view{rhs.first} &&
               std::string_view{lhs.second} == std::string_view{rhs.second};
    }
};
struct NonceKeyHash
{
    using is_transparent = void;
    template <std::convertible_to<std::string_view> S>
    std::size_t operator()(const std::pair<S, u256>& pair) const
    {
        std::size_t seed = 0;
        boost::hash_combine(seed, std::string_view{pair.first});
        boost::hash_combine(seed, static_cast<uint64_t>(pair.second));
        return seed;
    }
    template <std::convertible_to<std::string_view> Lhs, std::convertible_to<std::string_view> Rhs>
    bool operator()(const std::pair<Lhs, u256>& lhs, const std::pair<Rhs, u256>& rhs) const
    {
        return std::string_view{lhs.first} == std::string_view{rhs.first} &&
               lhs.second == rhs.second;
    }
};
struct StateNonceHash
{
    template <std::convertible_to<std::string_view> StringView>
    std::size_t operator()(const StringView& sender) const
    {
        return std::hash<std::string_view>{}(std::string_view{sender});
    }
    template <std::convertible_to<std::string_view> Lhs, std::convertible_to<std::string_view> Rhs>
    bool operator()(const Lhs& lhs, const Rhs& rhs) const
    {
        return std::string_view{lhs} == std::string_view{rhs};
    }
};
/**
 * Implementation for web3 nonce-checker
 */
class Web3NonceChecker
{
public:
    using Ptr = std::shared_ptr<Web3NonceChecker>;
    using CommittedNonceReader =
        std::function<task::Task<std::optional<u256>>(std::string_view sender)>;

    explicit Web3NonceChecker(
        bcos::ledger::LedgerInterface::Ptr ledger, CommittedNonceReader committedNonceReader = {})
      : m_ledgerStateNonces(DefaultBucketSize),
        m_memoryNonces(DefaultBucketSize),
        m_maxNonces(DefaultBucketSize),
        m_ledger(std::move(ledger)),
        m_committedNonceReader(std::move(committedNonceReader))
    {}
    virtual ~Web3NonceChecker() = default;
    Web3NonceChecker(const Web3NonceChecker&) = delete;
    Web3NonceChecker& operator=(const Web3NonceChecker&) = delete;
    Web3NonceChecker(Web3NonceChecker&&) = default;
    Web3NonceChecker& operator=(Web3NonceChecker&&) = default;
    /**
     * check nonce for web3 transaction
     * @param _tx: the transaction to be checked
     * @param onlyCheckLedgerNonce: whether only check the nonce in ledger state; if tx verified
     * from rpc, then it will be false; if tx verified from txpool, then it will be true for skip
     * check tx nonce self failed.
     * @return TransactionStatus: the status of the transaction
     */
    virtual task::Task<bcos::protocol::TransactionStatus> checkWeb3Nonce(
        const bcos::protocol::Transaction& _tx, bool onlyCheckLedgerNonce = false);

    virtual task::Task<bcos::protocol::TransactionStatus> checkWeb3Nonce(
        std::string_view sender, std::string_view nonce, bool onlyCheckLedgerNonce = false);

    /**
     * batch insert sender and nonce into ledger state nonce and memory nonce, call when block is
     * committed
     * @param senderNonces sender and nonce set list
     */
    task::Task<void> updateNonceCache(std::ranges::input_range auto senderNonces)
    {
        for (auto&& [sender, nonceSet] : senderNonces)
        {
            // Update ledger nonce cache and remove memory nonce cache here. When a new transaction
            // is coming with the same nonce, it should be refused by ledger nonce layer.
            if (!nonceSet.empty())
            {
                // because the nonce is sorted, so the last element is the max nonce
                // and the max nonce is in one certain tx, so here should update the max nonce,
                // expecting next nonce in next tx
                auto maxNonce = *nonceSet.rbegin() + 1;
                if (c_fileLogLevel == TRACE) [[unlikely]]
                {
                    TXPOOL_LOG(TRACE)
                        << LOG_DESC("Web3Nonce: update ledger nonce cache")
                        << LOG_KV("sender", toHex(sender)) << LOG_KV("nonce", maxNonce);
                }
                co_await storage2::writeOneIf(m_ledgerStateNonces, sender, maxNonce,
                    [&](u256 const& existing) { return maxNonce > existing; });
                // FIB-157: atomic predicate-guarded delete of m_maxNonces. The previous
                // read-then-remove sequence had a TOCTOU window: a concurrent
                // insertMemoryNonce() could publish a higher m_maxNonces value after the
                // read but before the remove, and the unconditional remove would then drop
                // the fresher value, causing getPendingNonce() to regress to the ledger
                // nonce. removeOneIf evaluates the predicate and performs the remove under
                // the same bucket lock so the value cannot change between the two.
                bool removed = co_await storage2::removeOneIf(m_maxNonces, sender,
                    [&](u256 const& existing) { return maxNonce >= existing; });
                if (removed && c_fileLogLevel == TRACE) [[unlikely]]
                {
                    TXPOOL_LOG(TRACE)
                        << LOG_DESC("Web3Nonce: rm max nonce cache")
                        << LOG_KV("sender", toHex(sender)) << LOG_KV("nonce", maxNonce);
                }
            }
            for (auto&& nonce : nonceSet)
            {
                if (c_fileLogLevel == TRACE) [[unlikely]]
                {
                    TXPOOL_LOG(TRACE) << LOG_DESC("Web3Nonce: rm mem nonce cache")
                                      << LOG_KV("sender", toHex(sender)) << LOG_KV("nonce", nonce);
                }
                co_await storage2::removeOne(m_memoryNonces, std::make_pair(sender, nonce));
            }
        }
    }

    /**
     * batch remove sender and nonce from memory nonce, call when tx is invalid
     * @param senders sender string list
     * @param nonces nonce string list
     */
    task::Task<void> batchRemoveMemoryNonce(
        std::ranges::input_range auto&& senders, std::ranges::input_range auto&& nonces)
    {
        // 假设交易池里有0xabcd的3笔交易，nonce分别是5，7，9。如果nonce为7的交易先被打包进区块，ledger
        // state nonce将会更新到7，那么交易池中memory nonce中小等于ledger
        // nonce的5和7的交易就会被移除。
        // Suppose there are 3 transactions with nonce 5, 7,
        // 9 in the transaction pool sent by 0xabcd. If the transaction with nonce 7 is packaged
        // into a block first, the ledge state nonce will be updated to 7, then the transactions
        // with nonce 5 and 7 in the memory nonce of the transaction pool will be removed.
        std::stringstream ss;
        for (auto&& [sender, nonce] : std::ranges::views::zip(senders, nonces))
        {
            if (c_fileLogLevel == TRACE) [[unlikely]]
            {
                ss << toHex(sender) << ":" << nonce << ", ";
            }
            co_await storage2::removeOne(m_memoryNonces, std::make_pair(sender, u256(nonce)));
        }
        // Clear stale m_maxNonces for affected senders so getPendingNonce()
        // falls through to the ledger nonce instead of returning inflated values
        co_await storage2::removeSome(m_maxNonces, senders);
        TXPOOL_LOG(DEBUG) << LOG_DESC("Web3Nonce: rm mem nonce cache for invalid txs.") << ss.str();
    }

    /**
     * insert sender nonce to memory layer, it will be called when transaction verifies, which is
     * from rpc or p2p
     * @param sender eoa address, bytes string
     * @param nonce transaction nonce, number string
     * @return coroutine void
     */
    virtual task::Task<bool> insertMemoryNonce(std::string sender, std::string nonce);

    virtual task::Task<std::optional<u256>> getPendingNonce(std::string_view sender);

    /// The account's nonce as of the last committed block. The PBFT pool maintains a monotonic
    /// cache as blocks commit; Engine/mempool lanes inject a CommittedNonceReader that follows
    /// the current committed state across both advances and rollbacks.
    ///
    /// @param sender RAW 20 bytes, as Transaction::sender() returns them -- not hex. Used
    /// verbatim as the m_ledgerStateNonces key and hex-encoded once for the ledger read, which
    /// is what checkWeb3Nonce() and insert() do. Note that getPendingNonce() above is the
    /// exception on this class: it takes HEX and fromHex()es it to reach the same key. Passing
    /// hex here would silently miss every cache entry and then hex-encode it a second time for
    /// the ledger read -- a miss that looks like a cold cache, not like a bug.
    ///
    /// getPendingNonce() cannot be used for this. It prefers m_maxNonces, which is "the next
    /// nonce this pool would accept" -- using that as a lower bound would reject every legitimate
    /// queued transaction. This deliberately consults neither m_maxNonces nor m_memoryNonces.
    ///
    /// Split out of checkWeb3Nonce so the admission layer can independently apply the same window
    /// rule.
    virtual task::Task<std::optional<u256>> committedNonce(std::string_view sender);

    /// The committed-nonce window, stated once: a Web3 transaction may queue when its nonce is at
    /// or above the account's committed nonce and at most DEFAULT_WEB3_NONCE_CHECK_LIMIT beyond
    /// it. Both readers of a committed nonce apply this and nothing else to it -- checkWeb3Nonce()
    /// here, which the pool's re-checks of pooled transactions call (seal-time, txs-status
    /// response and cleanup), and the admission layer's Web3NonceWindow check over the value
    /// committedNonce() returned -- so the two verdicts cannot drift.
    ///
    /// The addition is u256 arithmetic under boost's unchecked policy and would wrap for a
    /// committed nonce within the limit of 2^256. A nonce read from the ledger is below 2^64 --
    /// EIP-2681 in the Ethereum executors, and the v1 executor derives it from uint64
    /// transaction nonces -- so it cannot.
    static bool withinCommittedWindow(u256 const& txNonce, u256 const& committedNonce);

    /// Whether a PENDING transaction in this pool already holds (sender, nonce) -- the read half
    /// of insertMemoryNonce's reservation, split out for the same reason committedNonce was:
    /// the admission layer states the rule as its own check instead of calling a function that
    /// also re-applies the ledger window it has already applied.
    ///
    /// This does NOT make insertMemoryNonce redundant. That call remains the authority: it
    /// reserves and refuses in one atomic step, which is the only thing that closes the window
    /// between two threads submitting the same pair (FIB-51). Asking here answers the same
    /// question before that write, so the rule can be stated as a check rather than lived inside
    /// the storage call.
    ///
    /// @param sender RAW 20 bytes, as committedNonce takes them and insertMemoryNonce stores
    /// them -- not hex.
    /// @param nonce decimal or 0x-prefixed; converted to u256 exactly as insertMemoryNonce
    /// converts it, so "0x10" and "16" are one entry rather than two (FIB-58).
    virtual task::Task<bool> existsMemoryNonce(std::string_view sender, std::string_view nonce);

    // only for test, inset nonce into ledgerStateNonces
    virtual void insert(std::string sender, u256 nonce);

private:
    // sender address(bytes string) -> nonce
    // ledger state nonce cache the nonce of the sender in storage, every tx send by the sender,
    // should bigger than the nonce in ledger state
    bcos::storage2::memory_storage::MemoryStorage<std::string, u256,
        storage2::memory_storage::LRU | storage2::memory_storage::CONCURRENT, StateNonceHash,
        StateNonceHash>
        m_ledgerStateNonces;

    // <sender address(bytes string), nonce>
    // memory nonce cache the nonce of the sender in memory
    // every tx send by the sender, should bigger than the nonce in ledger state and unique in
    // memory
    bcos::storage2::memory_storage::MemoryStorage<std::pair<std::string, u256>, std::monostate,
        storage2::memory_storage::LRU | storage2::memory_storage::CONCURRENT, NonceKeyHash,
        NonceKeyHash>
        m_memoryNonces;

    // <sender address(bytes string) => nonce>
    // Only store max nonce of memory nonce. This is used to response the pending nonce request
    bcos::storage2::memory_storage::MemoryStorage<std::string, u256,
        storage2::memory_storage::LRU | storage2::memory_storage::CONCURRENT>
        m_maxNonces;
    bcos::ledger::LedgerInterface::Ptr m_ledger;
    CommittedNonceReader m_committedNonceReader;
};
}  // namespace bcos::txvalidator
