#include "MemPoolImpl.h"
#include "bcos-crypto/kzg/Kzg4844.h"
#include "bcos-framework/engine/RawTransactionDispatch.h"
#include "bcos-utilities/BoostLog.h"
#include "bcos-utilities/Exceptions.h"
#include "bcos-utilities/LogStream.h"
#include <boost/exception/diagnostic_information.hpp>
#include <charconv>
#include <limits>

#define MEMPOOL_LOG(LEVEL) BCOS_LOG(LEVEL) << LOG_BADGE("MEMPOOL")

int64_t bcos::txpool::TransactionData::importTime() const
{
    return m_importTime;
}
bcos::crypto::HashType bcos::txpool::TransactionData::hash() const
{
    return m_transaction->hash();
}
std::string_view bcos::txpool::TransactionData::sender() const
{
    return m_transaction->sender();
}
int64_t bcos::txpool::TransactionData::nonce() const
{
    return m_nonce;
}
bcos::u256 bcos::txpool::TransactionData::feeTip() const
{
    return feeTipKey(*m_transaction);
}
std::optional<int64_t> bcos::txpool::parseNonce(std::string_view view)
{
    // Web3 transactions store the nonce as a "0x"-prefixed hex string
    // (Web3Transaction::takeToTarsTransaction -> toQuantity, e.g. "0x1"), while
    // BCOSTransaction uses a plain decimal string. Parsing "0x1" with a decimal
    // from_chars stops at the 'x' and yields 0, so every web3 tx with nonce > 0
    // would be mis-sorted (nonce 0) and dropped by remove()/never sealed. Strip an
    // optional 0x prefix and parse the remainder as hex when prefixed, else decimal.
    bool isHex = (view.size() >= 2 && view[0] == '0' && (view[1] == 'x' || view[1] == 'X'));
    std::string_view digits = isHex ? view.substr(2) : view;
    int64_t nonce = 0;
    auto [ptr, ec] = std::from_chars(digits.begin(), digits.end(), nonce, isHex ? 16 : 10);
    if (ec != std::errc{} || ptr != digits.end() || digits.empty())
    {
        return std::nullopt;
    }
    return nonce;
}

bcos::txpool::TransactionData::TransactionData(
    protocol::Transaction::Ptr transaction, int64_t importTime)
  : m_transaction(std::move(transaction)),
    m_nonce([&]() {
        auto view = m_transaction->nonce();
        auto nonce = parseNonce(view);
        if (!nonce.has_value())
        {
            bcos::throwTrace(InvalidNonce{} << bcos::errinfo_comment(std::string{view}));
        }
        return *nonce;
    }()),
    m_bodySize(m_transaction->size()),
    m_importTime(importTime)
{}
/// The shared body of add() and tryAdd(). The caller holds m_mutex; the lookup and the insert
/// are one step under it, which is what makes tryAdd's reservation atomic.
///
/// @param transaction non-null, checked by both entries -- they answer a null differently.
bcos::protocol::TransactionStatus bcos::txpool::MemPoolImpl::insertLocked(
    protocol::Transaction::Ptr transaction, OnTakenNonce onTakenNonce,
    std::optional<engine::BlobTxSidecar> sidecar, AdmissionBudget const* budget)
{
    using bcos::protocol::TransactionStatus;

    if (transaction->tainted()) [[unlikely]]
    {
        bcos::throwTrace(InvalidTaintedTransaction{});
    }

    // The Fisco and Op kinds never admit blob (type-3) transactions (OP Stack: Ecotone
    // onwards). The RPC entry rejects them before decoding; this is the second gate for
    // in-process callers. For Web3 transactions the signing payload (extraTransactionBytes)
    // starts with the same EIP-2718 type byte as the raw envelope, so the shared dispatch
    // table applies. On L1 blob transactions are the point of the fee market, so the gate
    // becomes a shape check (TxValidator does the full validation upstream; this gate keeps
    // in-process callers honest).
    if (transaction->type() ==
            static_cast<uint8_t>(bcos::protocol::TransactionType::Web3Transaction) &&
        bcos::engine::dispatchRawTransaction(transaction->extraTransactionBytes()) ==
            bcos::engine::RawTransactionKind::Blob) [[unlikely]]
    {
        if (!admitsBlobs(m_config.chainKind))
        {
            bcos::throwTrace(InvalidBlobTransaction{});
        }
        auto const blobCount = transaction->blobVersionedHashes().size();
        if (blobCount == 0 || blobCount > maxBlobsPerTransaction())
        {
            MEMPOOL_LOG(WARNING) << LOG_DESC("MemPoolImpl: invalid blob transaction, skip")
                                 << LOG_KV("blobCount", blobCount)
                                 << LOG_KV("maxBlobsPerTransaction", maxBlobsPerTransaction());
            return TransactionStatus::Malformed;
        }
    }

    if (budget && budget->enabled && budget->headHash && m_config.headHash &&
        *budget->headHash != m_config.headHash())
    {
        return TransactionStatus::StaleAdmission;
    }
    evictExpiredLocked();

    auto& nonceIndex = m_transactions.get<0>();
    auto& hashIndex = m_transactions.get<1>();

    bcos::crypto::HashType hash;
    try
    {
        hash = transaction->hash();
    }
    catch (std::exception const& e)
    {
        // A transaction whose hash cannot be computed cannot be stored under one, and a caller
        // has nothing to poll for.
        MEMPOOL_LOG(WARNING) << LOG_DESC("MemPoolImpl: get hash failed, skip")
                             << LOG_KV("reason", boost::diagnostic_information(e));
        return TransactionStatus::Malformed;
    }

    if (hashIndex.find(hash) != hashIndex.end())
    {
        return TransactionStatus::AlreadyInTxPool;
    }

    auto importTime = currentTime();
    auto const& sequenceIndex = m_transactions.get<3>();
    if (!sequenceIndex.empty())
    {
        importTime = std::max(importTime, sequenceIndex.back().importTime());
    }
    transaction->setImportTime(importTime);

    try
    {
        TransactionData transactionData{std::move(transaction), importTime};
        if ((m_config.maxTransactionBytes != 0 &&
                transactionData.bodySize() > m_config.maxTransactionBytes) ||
            (m_config.maxTotalTransactionBytes != 0 &&
                transactionData.bodySize() > m_config.maxTotalTransactionBytes) ||
            (m_config.maxTotalBlobBytes != 0 && sidecar &&
                blobSidecarSize(*sidecar) > m_config.maxTotalBlobBytes))
        {
            return TransactionStatus::TxPoolIsFull;
        }
        if (budget && budget->enabled)
        {
            if (budget->senderNonce)
            {
                if (senderQuotaExceededLocked(transactionData, *budget->senderNonce))
                {
                    return TransactionStatus::SenderTxLimitExceeded;
                }
            }
            auto const required =
                protocol::costAt(*transactionData.m_transaction, budget->basis) +
                budget->additionalCost +
                pendingCostLocked(transactionData.sender(), transactionData.m_transaction->nonce(),
                    budget->basis, budget->fromNonce);
            if (budget->balance < required)
            {
                return TransactionStatus::InsufficientFunds;
            }
        }
        auto const bodySize = transactionData.bodySize();
        auto const position = nonceIndex.lower_bound(
            std::make_tuple(transactionData.sender(), transactionData.nonce()));
        if (position != nonceIndex.end() && position->sender() == transactionData.sender() &&
            position->nonce() == transactionData.nonce())
        {
            if (hasFeeMarket(m_config.chainKind))
            {
                // With a fee market a taken (sender, nonce) is priced, on BOTH entries: the
                // incoming transaction must outbid the stored one by the EIP-1559 price bump
                // (geth's ErrReplaceUnderpriced), or the slot stays with the stored one. This
                // is what makes replace-by-fee reachable from eth_sendRawTransaction and
                // gossip, which admit through tryAdd().
                if (!bumpsFee(*position->m_transaction, *transactionData.m_transaction))
                {
                    return TransactionStatus::ReplacementUnderpriced;
                }
            }
            else if (onTakenNonce == OnTakenNonce::Refuse)
            {
                // No fee to compare: first come first served, as the other pool does; only
                // add() replaces, unconditionally.
                return TransactionStatus::NonceCheckFail;
            }
            // The replaced transaction's sidecar goes with it; the incoming transaction's
            // (when it carries one) is registered below. Erase + insert, not replace(): the
            // sequenced index is what evictExpiredLocked() walks as a prefix of import times,
            // so the fresh transaction must take a slot at its back. An in-place replace()
            // would leave a fresh importTime early in that sequence, and every older
            // transaction behind it would stop expiring for as long as the slot kept being
            // re-bid -- reachable from eth_sendRawTransaction now that tryAdd() replaces.
            eraseTransactionLocked(nonceIndex, position);
            auto inserted = nonceIndex.emplace(std::move(transactionData));
            m_transactionBytes += bodySize;
            registerTransactionCostsLocked(*inserted.first);
            registerBlobSidecarLocked(hash, sidecar);
            if (onTakenNonce == OnTakenNonce::Refuse && !m_pendingAdmissions.empty())
            {
                m_pendingAdmissions[m_nextPendingAdmission % PENDING_ADMISSION_HISTORY_CAPACITY] =
                    hash;
                ++m_nextPendingAdmission;
            }
            return TransactionStatus::None;
        }
        if (m_config.maxTxsPerSender != 0 &&
            m_transactions.get<2>().count(transactionData.sender()) >= m_config.maxTxsPerSender)
        {
            return TransactionStatus::SenderTxLimitExceeded;
        }
        auto inserted = nonceIndex.emplace_hint(position, std::move(transactionData));
        m_transactionBytes += bodySize;
        registerTransactionCostsLocked(*inserted);
        registerBlobSidecarLocked(hash, sidecar);
        evictOverCapacityLocked();
        if (!hashIndex.contains(hash))
        {
            return TransactionStatus::TxPoolIsFull;
        }
        if (onTakenNonce == OnTakenNonce::Refuse && !m_pendingAdmissions.empty())
        {
            m_pendingAdmissions[m_nextPendingAdmission % PENDING_ADMISSION_HISTORY_CAPACITY] = hash;
            ++m_nextPendingAdmission;
        }
    }
    catch (InvalidNonce const& e)
    {
        // TransactionData's constructor parses the nonce; one it cannot read is not a nonce this
        // pool can order by.
        MEMPOOL_LOG(WARNING) << LOG_DESC("MemPoolImpl: invalid nonce, skip")
                             << LOG_KV("reason", boost::diagnostic_information(e));
        return TransactionStatus::NonceCheckFail;
    }
    return TransactionStatus::None;
}

bool bcos::txpool::MemPoolImpl::senderQuotaExceededLocked(
    TransactionData const& candidate, u256 const& chainNonce)
{
    if (m_config.maxPendingTxsPerSender == 0 && m_config.maxQueuedTxsPerSender == 0)
    {
        return false;
    }
    std::vector<int64_t> beforeNonces;
    auto& nonceIndex = m_transactions.get<0>();
    for (auto it = nonceIndex.lower_bound(std::make_tuple(candidate.sender(), 0));
        it != nonceIndex.end() && it->sender() == candidate.sender(); ++it)
    {
        beforeNonces.push_back(it->nonce());
    }
    auto afterNonces = beforeNonces;
    if (!std::ranges::binary_search(beforeNonces, candidate.nonce()))
    {
        afterNonces.insert(
            std::ranges::lower_bound(afterNonces, candidate.nonce()), candidate.nonce());
    }
    auto const shape = [&chainNonce](std::vector<int64_t> const& nonces) {
        std::pair<std::size_t, std::size_t> counts{};
        auto next = chainNonce;
        bool gapped = false;
        for (auto const rawNonce : nonces)
        {
            if (rawNonce < 0)
            {
                gapped = true;
                ++counts.second;
                continue;
            }
            u256 const nonce = static_cast<uint64_t>(rawNonce);
            if (nonce < next)
            {
                continue;
            }
            if (!gapped && nonce == next)
            {
                ++counts.first;
                ++next;
            }
            else
            {
                gapped = true;
                ++counts.second;
            }
        }
        return counts;
    };
    auto const before = shape(beforeNonces);
    auto const after = shape(afterNonces);
    return (m_config.maxPendingTxsPerSender != 0 && after.first > m_config.maxPendingTxsPerSender &&
               after.first > before.first) ||
           (m_config.maxQueuedTxsPerSender != 0 && after.second > m_config.maxQueuedTxsPerSender &&
               after.second > before.second);
}

bcos::u512 bcos::txpool::MemPoolImpl::pendingCostLocked(std::string_view sender,
    std::string_view excludeNonce, protocol::CostBasis basis, std::optional<u256> const& fromNonce)
{
    if (fromNonce && *fromNonce > std::numeric_limits<int64_t>::max())
    {
        // Every nonce representable by this pool is below the caller's nonce.
        return 0;
    }
    auto const minNonce =
        fromNonce ? fromNonce->convert_to<int64_t>() : std::numeric_limits<int64_t>::min();
    // An unparsable exclusion excludes nothing: the caller's transaction is then refused by
    // the same nonce parse at insert, so over-counting here changes no admission verdict.
    auto const excluded = parseNonce(excludeNonce);
    if (!fromNonce)
    {
        auto const costs = m_senderCosts.find(std::string(sender));
        if (costs == m_senderCosts.end())
        {
            return 0;
        }
        auto total =
            basis == protocol::CostBasis::MaxCost ? costs->second.maxCost : costs->second.value;
        if (excluded)
        {
            auto const& nonceIndex = m_transactions.get<0>();
            auto const old = nonceIndex.find(std::make_tuple(sender, *excluded));
            if (old != nonceIndex.end())
            {
                total -= protocol::costAt(*old->m_transaction, basis);
            }
        }
        return total;
    }
    u512 total = 0;
    auto const& senderIndex = m_transactions.get<2>();
    auto [it, end] = senderIndex.equal_range(sender);
    for (; it != end; ++it)
    {
        auto const nonce = it->nonce();
        if (nonce < minNonce || (excluded && nonce == *excluded))
        {
            continue;
        }
        total += protocol::costAt(*it->m_transaction, basis);
    }
    return total;
}

bcos::u512 bcos::txpool::MemPoolImpl::pendingCost(std::string_view sender,
    std::string_view excludeNonce, protocol::CostBasis basis, std::optional<u256> const& fromNonce)
{
    std::unique_lock lock(m_mutex);
    evictExpiredLocked();
    return pendingCostLocked(sender, excludeNonce, basis, fromNonce);
}

bcos::protocol::TransactionStatus bcos::txpool::MemPoolImpl::tryAdd(
    protocol::Transaction::Ptr transaction, std::optional<engine::BlobTxSidecar> sidecar,
    AdmissionBudget const* budget)
{
    if (!transaction) [[unlikely]]
    {
        bcos::throwTrace(NullTransaction{});
    }
    std::unique_lock lock(m_mutex);
    return insertLocked(std::move(transaction), OnTakenNonce::Refuse, std::move(sidecar), budget);
}

uint64_t bcos::txpool::MemPoolImpl::pendingAdmissionCursor()
{
    std::scoped_lock lock(m_mutex);
    if (m_pendingAdmissions.empty())
    {
        m_pendingAdmissions.resize(PENDING_ADMISSION_HISTORY_CAPACITY);
    }
    return m_nextPendingAdmission;
}

std::optional<std::vector<bcos::crypto::HashType>> bcos::txpool::MemPoolImpl::pendingAdmissions(
    uint64_t cursor) const
{
    std::scoped_lock lock(m_mutex);
    if (cursor > m_nextPendingAdmission ||
        m_nextPendingAdmission - cursor > m_pendingAdmissions.size())
    {
        return std::nullopt;
    }
    std::vector<crypto::HashType> hashes;
    hashes.reserve(m_nextPendingAdmission - cursor);
    for (; cursor < m_nextPendingAdmission; ++cursor)
    {
        hashes.push_back(m_pendingAdmissions[cursor % PENDING_ADMISSION_HISTORY_CAPACITY]);
    }
    return hashes;
}

std::vector<std::optional<bcos::engine::BlobItem>>
bcos::txpool::MemPoolImpl::blobsByVersionedHashes(
    std::span<const crypto::HashType> versionedHashes) const
{
    std::vector<std::optional<engine::BlobItem>> out(versionedHashes.size());
    std::unique_lock lock(m_mutex);
    std::size_t missing = versionedHashes.size();
    for (auto const& [txHash, sidecar] : m_blobSidecars)
    {
        (void)txHash;
        for (std::size_t i = 0; i < sidecar.commitments.size(); ++i)
        {
            auto const versionedHash =
                crypto::kzg::versionedHashFromCommitment(bcos::ref(sidecar.commitments[i]));
            for (std::size_t j = 0; j < versionedHashes.size(); ++j)
            {
                if (!out[j].has_value() && versionedHashes[j] == versionedHash)
                {
                    out[j] = engine::BlobItem{.commitment = sidecar.commitments[i],
                        .proof = sidecar.proofs[i],
                        .blob = sidecar.blobs[i]};
                    if (--missing == 0)
                    {
                        return out;
                    }
                }
            }
        }
    }
    return out;
}

bcos::txpool::MemPoolImpl::~MemPoolImpl()
{
    stopCleanup();
}

void bcos::txpool::MemPoolImpl::startCleanup()
{
    std::lock_guard lock(m_cleanupMutex);
    if (m_config.txLifetimeMs <= 0 || m_cleanupThread.joinable())
    {
        return;
    }
    m_cleanupStopped = false;
    m_cleanupThread = std::thread([this] {
        auto lastStats = std::chrono::steady_clock::now();
        std::unique_lock lock(m_cleanupMutex);
        while (!m_cleanupCv.wait_for(lock,
            std::chrono::milliseconds{std::max<int64_t>(1, m_config.cleanupIntervalMs)},
            [this] { return m_cleanupStopped; }))
        {
            {
                std::unique_lock poolLock(m_mutex);
                evictExpiredLocked();
            }
            auto stats = this->stats();
            auto const now = std::chrono::steady_clock::now();
            if (m_config.statsIntervalMs > 0 &&
                now - lastStats >= std::chrono::milliseconds{m_config.statsIntervalMs})
            {
                MEMPOOL_LOG(INFO) << LOG_DESC("MemPoolImpl: stats")
                                  << LOG_KV("transactions", stats.transactions)
                                  << LOG_KV("transactionBytes", stats.transactionBytes)
                                  << LOG_KV("blobBytes", stats.blobBytes)
                                  << LOG_KV("expired", stats.expiredTransactions)
                                  << LOG_KV("capacityEvicted", stats.capacityEvictedTransactions);
                lastStats = now;
            }
        }
    });
}

void bcos::txpool::MemPoolImpl::stopCleanup()
{
    {
        std::lock_guard lock(m_cleanupMutex);
        m_cleanupStopped = true;
    }
    m_cleanupCv.notify_all();
    if (m_cleanupThread.joinable())
    {
        m_cleanupThread.join();
    }
}

void bcos::txpool::MemPoolImpl::add(protocol::Transaction::Ptr transaction)
{
    if (!transaction) [[unlikely]]
    {
        return;
    }
    // The status is what tryAdd() exists to report; this entry drops it, which is the whole of
    // the difference between them once the taken-nonce policy is a parameter.
    (void)insertLocked(std::move(transaction), OnTakenNonce::Replace, std::nullopt, nullptr);
}
