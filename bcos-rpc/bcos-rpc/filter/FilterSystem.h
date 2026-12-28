#pragma once
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-rpc/filter/Filter.h"
#include "bcos-rpc/filter/LogMatcher.h"
#include "bcos-rpc/groupmgr/GroupManager.h"
#include "bcos-rpc/groupmgr/NodeService.h"
#include "bcos-rpc/web3jsonrpc/utils/CanonicalReads.h"
#include "bcos-task/Task.h"
#include "bcos-task/Wait.h"
#include "bcos-utilities/BucketMap.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/Timer.h"
#include <boost/functional/hash.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace bcos::rpc::filter
{
struct KeyType
{
    std::string group;
    u256 id;

    KeyType(std::string_view g, u256 i) : group(g), id(i) {}

    friend bool operator==(const KeyType& l, const KeyType& r)
    {
        return l.group == r.group && l.id == r.id;
    }

    friend bool operator!=(const KeyType& l, const KeyType& r) { return !operator==(l, r); }

    template <typename Stream>
    friend Stream& operator<<(Stream& stream, const KeyType& key)
    {
        stream << key.group << "-" << key.id;
        return stream;
    }
};
}  // namespace bcos::rpc::filter

template <>
struct std::hash<bcos::rpc::filter::KeyType>
{
    size_t operator()(const bcos::rpc::filter::KeyType& key) const noexcept
    {
        size_t seed = std::hash<std::string>{}(key.group);
        boost::hash_combine(seed, std::hash<bcos::u256>{}(key.id));
        return seed;
    }
};

namespace bcos::rpc
{

class FilterSystem : public std::enable_shared_from_this<FilterSystem>
{
public:
    using Ptr = std::shared_ptr<FilterSystem>;
    using ConstPtr = std::shared_ptr<const FilterSystem>;
    using HeadReadView = engine::OpCanonicalReader::HeadReadView;

    FilterSystem(boost::asio::io_context& _ioService, GroupManager::Ptr groupManager,
        std::string groupId, FilterRequestFactory::Ptr factory, int filterTimeout,
        int maxBlockProcessPerReq, int maxBlockRange, bool trackLogReorgs = false,
        size_t maxFilters = DEFAULT_MAX_ACTIVE_FILTERS,
        size_t logHistoryBudgetBytes = LogFilterHistoryBudget::c_defaultCapacity,
        size_t perFilterHistoryBytes = LogFilterHistoryBudget::c_defaultPerFilterCapacity);
    virtual ~FilterSystem() { m_cleanUpTimer->stop(); }

    // jsonrpc
    task::Task<std::string> newBlockFilter(std::string_view groupId);
    task::Task<std::string> newPendingTxFilter(std::string_view groupId);
    task::Task<std::string> newFilter(std::string_view groupId, FilterRequest::Ptr params);
    task::Task<bool> uninstallFilter(std::string_view groupId, u256 filterID)
    {
        co_return uninstallFilterImpl(groupId, filterID);
    }
    task::Task<Json::Value> getFilterChanges(std::string_view groupId, u256 filterID)
    {
        co_return co_await getFilterChangeImpl(groupId, filterID);
    }
    task::Task<Json::Value> getFilterLogs(std::string_view groupId, u256 filterID)
    {
        co_return co_await getFilterLogsImpl(groupId, filterID);
    }
    task::Task<Json::Value> getLogs(std::string_view groupId, FilterRequest::Ptr params)
    {
        co_return co_await getLogsImpl(groupId, params, true);
    }

    // web3jsonrpc
    task::Task<std::string> newBlockFilter() { co_return co_await newBlockFilter(m_group); }
    task::Task<std::string> newPendingTxFilter()
    {
        return newPendingTxFilter(m_group, /*web3=*/true);
    }
    task::Task<std::string> newFilter(FilterRequest::Ptr params)
    {
        co_return co_await newFilter(m_group, params);
    }
    task::Task<bool> uninstallFilter(u256 filterID)
    {
        co_return co_await uninstallFilter(m_group, filterID);
    }
    task::Task<Json::Value> getFilterChanges(u256 filterID)
    {
        co_return co_await getFilterChanges(m_group, filterID);
    }
    task::Task<Json::Value> getFilterLogs(u256 filterID)
    {
        co_return co_await getFilterLogs(m_group, filterID);
    }
    task::Task<Json::Value> getLogs(
        FilterRequest::Ptr params, std::optional<HeadReadView> view = std::nullopt)
    {
        return getLogsImpl(m_group, std::move(params), /*needCheckRange=*/true, std::move(view));
    }

public:
    int64_t getLatestBlockNumber(std::string_view groupId)
    {
        return getLatestBlockNumber(*getNodeService(groupId, "getCurrentBlockNumber"));
    }
    int64_t getLatestBlockNumber() { return getLatestBlockNumber(m_group); }

    FilterRequestFactory::Ptr requestFactory() const { return m_factory; }
    LogMatcher::Ptr matcher() const { return m_matcher; }
    NodeService::Ptr getNodeService(std::string_view _groupID, std::string_view _command) const;
    void cleanUpExpiredFilters();

protected:
    task::Task<std::string> newPendingTxFilter(std::string_view groupId, bool web3);

    bool uninstallFilterImpl(std::string_view groupId, u256 filterID)
    {
        if (decltype(m_filters)::WriteAccessor accessor;
            m_filters.find(accessor, filter::KeyType(groupId, std::move(filterID))))
        {
            m_filters.remove(accessor);
            return true;
        }
        return false;
    }
    task::Task<Json::Value> getFilterChangeImpl(std::string_view groupId, u256 filterID);
    task::Task<Json::Value> getBlockChangeImpl(std::string_view groupId, Filter::Ptr filter);
    task::Task<Json::Value> getPendingTxChangeImpl(std::string_view groupId, Filter::Ptr filter);
    task::Task<Json::Value> getLogChangeImpl(std::string_view groupId, Filter::Ptr filter);
    task::Task<Json::Value> collectLogChanges(
        NodeService& nodeService, FilterRequest::ConstPtr params, LogFilterCursor& cursor);
    task::Task<Json::Value> getFilterLogsImpl(std::string_view groupId, u256 filterID);
    task::Task<Json::Value> getLogsImpl(std::string_view groupId, FilterRequest::Ptr params,
        bool needCheckRange, std::optional<HeadReadView> view = std::nullopt);
    task::Task<Json::Value> getLogsInternal(
        NodeService& nodeService, FilterRequest::Ptr params, HeadReadView const* view = nullptr);

    /// Throw when a one-shot match stopped on the response ceiling. Shared by the blockHash and
    /// the range branches so the ceiling cannot depend on the request selector.
    void requireWithinLogBudget(
        LogMatcher::BlockMatchOutcome const& outcome, int64_t fromBlock, int64_t toBlock);

    virtual int32_t InvalidParamsCode() = 0;
    size_t removeExpiredFilters();
    void ensureFilterSlotAvailable(std::string_view caller);
    uint64_t insertFilter(Filter::Ptr filter);

    Filter::Ptr getFilterByID(std::string_view groupId, u256 id)
    {
        FilterMap::ReadAccessor accessor;
        if (!m_filters.find<FilterMap::ReadAccessor>(accessor, filter::KeyType(groupId, id)))
        {
            return nullptr;
        }
        return accessor.value();
    }
    /// `latest` as the endpoints see it: the ledger's current number, or on the OP Engine lane
    /// the tracker head (rpc::canonicalLatestNumber) — every block read below routes the same
    /// way, so a filter never names a height it cannot then read.
    static int64_t getLatestBlockNumber(NodeService& _nodeService)
    {
        int64_t latest = 0;
        task::wait([](NodeService& nodeService, int64_t& ret) -> task::Task<void> {
            ret = co_await canonicalLatestNumber(nodeService);
        }(_nodeService, latest));
        return latest;
    }

    using FilterMap = BucketMap<filter::KeyType, Filter::Ptr, std::hash<filter::KeyType>>;

    uint64_t m_filterTimeout = FILTER_DEFAULT_EXPIRATION_TIME;
    // Paging step for filters that scan blocks. Each poll advances by up to this many blocks.
    int64_t m_maxBlockProcessPerReq = 10;
    // Range cap for the one-shot paths (eth_getLogs / eth_getFilterLogs / legacy getLogs), which
    // have no cursor and therefore reject a wider request instead of paging it. Kept modest on
    // purpose: the cost of a one-shot query is the sum of the receipts of every block in the
    // range, and block size is gas-limited only (the 1000-transaction cap is gone), so the range
    // length has to carry the budget rather than assume a small number of transactions per block.
    int64_t m_maxBlockRange = 1000;
    bool m_trackLogReorgs;
    size_t m_maxFilters = DEFAULT_MAX_ACTIVE_FILTERS;
    GroupManager::Ptr m_groupManager;
    std::string m_group;
    LogMatcher::Ptr m_matcher;
    FilterRequestFactory::Ptr m_factory;
    std::shared_ptr<LogFilterHistoryBudget> m_logHistoryBudget;
    FilterMap m_filters;
    // timer to clear up the expired filter in-period
    std::shared_ptr<Timer> m_cleanUpTimer;
};

}  // namespace bcos::rpc
