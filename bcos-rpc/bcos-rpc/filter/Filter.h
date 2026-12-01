#pragma once

#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-rpc/filter/Common.h"
#include "bcos-rpc/filter/FilterRequest.h"
#include "bcos-utilities/Common.h"
#include <boost/asio.hpp>
#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <optional>

namespace bcos
{
namespace rpc
{

class LogFilterHistoryBudget
{
public:
    // Shared by all filters served by one listener; covers encoded logs and per-block metadata.
    static constexpr size_t c_defaultCapacity = 64 * 1024 * 1024;
    static constexpr size_t c_defaultPerFilterCapacity = 4 * 1024 * 1024;

    explicit LogFilterHistoryBudget(size_t capacity = c_defaultCapacity,
        size_t perFilterCapacity = c_defaultPerFilterCapacity) noexcept
      : m_capacity(capacity), m_perFilterCapacity(std::min(perFilterCapacity, capacity))
    {}

    bool replace(size_t before, size_t after, size_t maxTotalBytes) noexcept;
    bool replace(size_t before, size_t after) noexcept
    {
        return replace(before, after, m_capacity);
    }
    bool reserveForNewFilter(size_t bytes) noexcept
    {
        return bytes <= m_perFilterCapacity && replace(0, bytes, newFilterAdmissionLimit());
    }
    void release(size_t bytes) noexcept;

    size_t usedBytes() const noexcept { return m_bytes.load(std::memory_order_relaxed); }
    size_t capacity() const noexcept { return m_capacity; }
    size_t perFilterCapacity() const noexcept { return m_perFilterCapacity; }
    // Keeps half of the shared pool reserved for active pollers so idle eth_newFilter({}) calls
    // cannot exhaust the budget and evict established filters.
    size_t newFilterAdmissionLimit() const noexcept { return m_capacity / 2; }

private:
    size_t m_capacity;
    size_t m_perFilterCapacity;
    std::atomic_size_t m_bytes{0};
};

struct LogFilterCursor
{
    struct Block
    {
        crypto::HashType hash;
        std::string logs;

        size_t historyBytes() const noexcept
        {
            return sizeof(Block) + sizeof(protocol::BlockNumber) + 4 * sizeof(void*) +
                   logs.capacity();
        }
    };

    using Blocks = std::map<protocol::BlockNumber, Block>;

    ~LogFilterCursor()
    {
        if (budget)
        {
            budget->release(historyBytes);
        }
    }

    protocol::BlockNumber next = 0;
    // Blocks consumed by this filter while they could still be replaced. Keep the hash even
    // for empty matches: the replacement at that height may contain logs.
    Blocks observed;
    // Removed pages always drain before new canonical events are emitted.
    Blocks removals;
    std::shared_ptr<LogFilterHistoryBudget> budget;
    size_t historyBytes = 0;
    bool expired = false;
    std::atomic_bool polling{false};
};

class Filter
{
public:
    using Ptr = std::shared_ptr<Filter>;

    Filter(SubscriptionType type, u256 id, FilterRequest::Ptr params, bool fullTx,
        bcos::protocol::BlockNumber startBlockNumber, std::string_view group)
      : m_fullTx(fullTx),
        m_type(type),
        m_id(id),
        m_params(params),
        m_startBlockNumber(startBlockNumber),
        m_lastAccessTime(utcTime()),
        m_group(group)
    {
        if (params && !params->fromIsLatest() && params->fromBlock() >= 0)
        {
            m_startBlockNumber = params->fromBlock();
        }
        m_logCursor.next = m_startBlockNumber.load();
    }

    virtual ~Filter() {}

    SubscriptionType type() const { return m_type; }
    u256 id() const { return m_id; }
    int64_t startBlockNumber() const { return m_startBlockNumber.load(); }
    FilterRequest::Ptr params() const { return m_params; }
    bool fullTx() const { return m_fullTx; }
    uint64_t lastAccessTime() { return m_lastAccessTime.load(); }
    std::string_view group() const { return m_group; }

    void updateLastAccessTime() { m_lastAccessTime.store(utcTime()); }
    void setStartBlockNumber(int64_t number) { m_startBlockNumber.store(number); }
    LogFilterCursor& logCursor() noexcept { return m_logCursor; }
    void setId(u256 id) { m_id = id; }

    void setPendingAdmissionCursor(uint64_t cursor) { m_pendingAdmissionCursor.emplace(cursor); }
    std::optional<uint64_t> pendingAdmissionCursor() const
    {
        if (m_pendingAdmissionCursor)
        {
            return m_pendingAdmissionCursor->load();
        }
        return std::nullopt;
    }
    bool advancePendingAdmissionCursor(uint64_t expected, uint64_t next)
    {
        return m_pendingAdmissionCursor &&
               m_pendingAdmissionCursor->compare_exchange_strong(expected, next);
    }

private:
    bool m_fullTx;
    SubscriptionType m_type;
    u256 m_id;
    FilterRequest::Ptr m_params;
    std::atomic<int64_t> m_startBlockNumber;
    std::optional<std::atomic<uint64_t>> m_pendingAdmissionCursor;
    std::atomic<uint64_t> m_lastAccessTime;
    std::string m_group;
    LogFilterCursor m_logCursor;
};

}  // namespace rpc
}  // namespace bcos
