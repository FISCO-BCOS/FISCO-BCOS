#pragma once

#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-rpc/filter/Common.h"
#include "bcos-rpc/filter/FilterRequest.h"
#include "bcos-utilities/Common.h"
#include <boost/asio.hpp>
#include <memory>
#include <optional>

namespace bcos
{
namespace rpc
{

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
    bool advanceStartBlockNumber(int64_t expected, int64_t next)
    {
        return m_startBlockNumber.compare_exchange_strong(expected, next);
    }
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
};

}  // namespace rpc
}  // namespace bcos
