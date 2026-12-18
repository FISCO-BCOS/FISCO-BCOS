#include "bcos-rpc/filter/FilterSystem.h"
#include "bcos-rpc/jsonrpc/Common.h"
#include "bcos-rpc/web3jsonrpc/utils/util.h"
#include <bcos-framework/ledger/LedgerTypeDef.h>
#include <bcos-framework/protocol/ReceiptBlockPosition.h>
#include <bcos-framework/storage2/Storage.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-mempool/MemPoolImpl.h>
#include <bcos-rlp-protocol/BlockHeaderHash.h>
#include <algorithm>
#include <gsl/util>
#include <iterator>
#include <numeric>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <utility>

#define CPU_CORES (std::thread::hardware_concurrency() + 1)

using namespace bcos;
using namespace bcos::rpc;
using namespace bcos::rpc::filter;

bool LogFilterHistoryBudget::replace(size_t before, size_t after, size_t maxTotalBytes) noexcept
{
    auto const limit = std::min(maxTotalBytes, m_capacity);
    auto used = m_bytes.load(std::memory_order_relaxed);
    do
    {
        if (used < before)
        {
            FILTER_LOG(WARNING) << LOG_DESC("history budget underflow prevented")
                                << LOG_KV("usedBytes", used) << LOG_KV("before", before)
                                << LOG_KV("after", after);
            return false;
        }
        auto const base = used - before;
        if (base > limit || after > limit - base)
        {
            return false;
        }
    } while (
        !m_bytes.compare_exchange_weak(used, used - before + after, std::memory_order_relaxed));
    return true;
}

void LogFilterHistoryBudget::release(size_t bytes) noexcept
{
    if (bytes == 0)
    {
        return;
    }
    auto used = m_bytes.load(std::memory_order_relaxed);
    bool underflow = false;
    size_t next = 0;
    do
    {
        underflow = used < bytes;
        next = underflow ? size_t{0} : used - bytes;
    } while (!m_bytes.compare_exchange_weak(used, next, std::memory_order_relaxed));
    if (underflow)
    {
        FILTER_LOG(WARNING) << LOG_DESC("history budget over-release saturated to zero")
                            << LOG_KV("usedBytes", used) << LOG_KV("releaseBytes", bytes);
    }
}

FilterSystem::FilterSystem(boost::asio::io_context& _ioService, GroupManager::Ptr groupManager,
    std::string groupId, FilterRequestFactory::Ptr factory, int filterTimeout,
    int maxBlockProcessPerReq, int maxBlockRange, bool trackLogReorgs, size_t maxFilters,
    size_t logHistoryBudgetBytes, size_t perFilterHistoryBytes)
  : m_filterTimeout(filterTimeout),
    m_maxBlockProcessPerReq(maxBlockProcessPerReq),
    m_maxBlockRange(maxBlockRange),
    m_trackLogReorgs(trackLogReorgs),
    m_maxFilters(maxFilters),
    m_groupManager(std::move(groupManager)),
    m_group(std::move(groupId)),
    m_matcher(std::make_shared<LogMatcher>()),
    m_factory(std::move(factory)),
    m_logHistoryBudget(
        std::make_shared<LogFilterHistoryBudget>(logHistoryBudgetBytes, perFilterHistoryBytes)),
    m_filters(CPU_CORES)
{
    // Trigger a filter cleanup operation every 3s
    m_cleanUpTimer =
        std::make_shared<Timer>(_ioService, CLEANUP_FILTER_TIME, "filter_system_timer");
    m_cleanUpTimer->registerTimeoutHandler([this] { cleanUpExpiredFilters(); });
    m_cleanUpTimer->start();
}

uint64_t FilterSystem::insertFilter(Filter::Ptr filter)
{
    static std::mt19937_64 generator(std::random_device{}());
    uint64_t id = 0;
    while (true)
    {
        id = generator();
        filter->setId(id);
        filter->updateLastAccessTime();
        FilterMap::WriteAccessor accessor;
        if (m_filters.insert(accessor, {KeyType(filter->group(), id), filter}))
        {
            break;
        }
    }
    if (m_filters.size() > m_maxFilters)
    {
        if (FilterMap::WriteAccessor accessor;
            m_filters.find(accessor, KeyType(filter->group(), id)))
        {
            m_filters.remove(accessor);
        }
        FILTER_LOG(WARNING) << LOG_BADGE("insertFilter") << LOG_DESC("too many active filters")
                            << LOG_KV("activeFilters", m_filters.size())
                            << LOG_KV("maxFilters", m_maxFilters)
                            << LOG_KV("historyBudgetBytes", m_logHistoryBudget->usedBytes())
                            << LOG_KV("historyBudgetCapacity", m_logHistoryBudget->capacity());
        BOOST_THROW_EXCEPTION(
            JsonRpcException(InvalidParamsCode(), "too many active filters; retry later"));
    }
    return id;
}

size_t FilterSystem::removeExpiredFilters()
{
    if (m_filters.empty())
    {
        return 0;
    }
    size_t traversedFiltersNum = 0;
    uint64_t currentTime = utcTime();
    std::vector<KeyType> expiredFilters;
    for (auto& accessor : m_filters.range<FilterMap::ReadAccessor>())
    {
        const auto& filter = accessor.value();
        if (currentTime > (filter->lastAccessTime() + m_filterTimeout))
        {
            expiredFilters.emplace_back(filter->group(), filter->id());
        }
        if (++traversedFiltersNum > MAX_TRAVERSE_FILTERS_COUNT)
        {
            break;
        }
    }
    m_filters.batchRemove(expiredFilters);
    if (expiredFilters.empty())
    {
        FILTER_LOG(DEBUG) << LOG_DESC("cleanUpExpiredFilters")
                          << LOG_KV("filters", m_filters.size())
                          << LOG_KV("erasedFilters", expiredFilters.size())
                          << LOG_KV("traversedFiltersNum", traversedFiltersNum)
                          << LOG_KV("historyBudgetBytes", m_logHistoryBudget->usedBytes())
                          << LOG_KV("historyBudgetCapacity", m_logHistoryBudget->capacity());
    }
    else
    {
        FILTER_LOG(INFO) << LOG_DESC("cleanUpExpiredFilters") << LOG_KV("filters", m_filters.size())
                         << LOG_KV("erasedFilters", expiredFilters.size())
                         << LOG_KV("traversedFiltersNum", traversedFiltersNum)
                         << LOG_KV("historyBudgetBytes", m_logHistoryBudget->usedBytes())
                         << LOG_KV("historyBudgetCapacity", m_logHistoryBudget->capacity());
    }
    return expiredFilters.size();
}

void FilterSystem::cleanUpExpiredFilters()
{
    m_cleanUpTimer->restart();
    removeExpiredFilters();
}

void FilterSystem::ensureFilterSlotAvailable(std::string_view caller)
{
    if (m_filters.size() >= m_maxFilters)
    {
        removeExpiredFilters();
    }
    if (m_filters.size() >= m_maxFilters)
    {
        FILTER_LOG(WARNING) << LOG_BADGE(caller) << LOG_DESC("too many active filters")
                            << LOG_KV("activeFilters", m_filters.size())
                            << LOG_KV("maxFilters", m_maxFilters)
                            << LOG_KV("historyBudgetBytes", m_logHistoryBudget->usedBytes())
                            << LOG_KV("historyBudgetCapacity", m_logHistoryBudget->capacity());
        BOOST_THROW_EXCEPTION(
            JsonRpcException(InvalidParamsCode(), "too many active filters; retry later"));
    }
}

NodeService::Ptr FilterSystem::getNodeService(
    std::string_view _groupID, std::string_view _command) const
{
    auto nodeService = m_groupManager->getNodeService(_groupID, "");
    if (!nodeService)
    {
        std::stringstream errorMsg;
        errorMsg << LOG_DESC("group not exist") << LOG_KV("chain", m_groupManager->chainID())
                 << LOG_KV("group", _groupID) << LOG_KV("commond", _command);
        FILTER_LOG(WARNING) << errorMsg.str();
        BOOST_THROW_EXCEPTION(JsonRpcException(JsonRpcError::GroupNotExist, errorMsg.str()));
    }
    return nodeService;
}

namespace
{
// Block and pending-transaction filters only have a height cursor. Keep them on the
// finalized OP chain so a replacement cannot disappear behind the cursor.
task::Task<protocol::BlockNumber> pollingTip(NodeService& nodeService)
{
    if (auto const& reader = nodeService.opCanonicalReader())
    {
        co_return (co_await reader->finalized()).number;
    }
    co_return co_await ledger::getCurrentBlockNumber(*nodeService.ledger());
}

// Ledger reads use StateKeyView; the type-erased batch read owns its keys.
struct LogSnapshotStorage
{
    using Value = executor_v1::StateValue;
    NodeService::StateStorage& storage;

    auto readOne(executor_v1::StateKeyView key) { return storage2::readOne(storage, key); }

    auto readSome(std::ranges::input_range auto keys)
    {
        return storage2::readSome(storage, std::move(keys) | std::views::transform([](auto key) {
            return executor_v1::StateKey(key);
        }));
    }
};

struct LogPollView
{
    NodeService& node;
    std::optional<FilterSystem::HeadReadView> op;
    std::shared_ptr<NodeService::StateStorage> snapshot;
    protocol::BlockNumber head = 0;
    protocol::BlockNumber stableThrough = 0;

    task::Task<protocol::Block::Ptr> block(protocol::BlockNumber number, int32_t flags) const
    {
        if (op)
        {
            co_return co_await blockInView(*op, number, flags);
        }
        if (snapshot)
        {
            LogSnapshotStorage storage{*snapshot};
            co_return co_await ledger::getBlockData(storage, number, flags, *node.blockFactory());
        }
        co_return co_await ledger::getBlockData(*node.ledger(), number, flags);
    }

    task::Task<std::optional<crypto::HashType>> hashAt(protocol::BlockNumber number) const
    {
        if (op)
        {
            co_return co_await op->window->blockHash(number);
        }
        if (snapshot)
        {
            co_return co_await ledger::getBlockHash(*snapshot, number, ledger::fromStorage);
        }
        co_return co_await ledger::getBlockHash(*node.ledger(), number);
    }

    task::Task<std::vector<std::optional<crypto::HashType>>> hashesInRange(
        protocol::BlockNumber from, protocol::BlockNumber to) const
    {
        std::vector<std::optional<crypto::HashType>> hashes;
        if (to < from)
        {
            co_return hashes;
        }
        auto const count = static_cast<size_t>(to - from + 1);
        hashes.reserve(count);
        if (snapshot)
        {
            std::vector<executor_v1::StateKey> keys;
            keys.reserve(count);
            for (auto number = from; number <= to; ++number)
            {
                keys.emplace_back(ledger::SYS_NUMBER_2_HASH, std::to_string(number));
            }
            auto entries = co_await storage2::readSome(*snapshot, std::move(keys));
            for (auto const& entry : entries)
            {
                if (!entry)
                {
                    hashes.emplace_back(std::nullopt);
                    continue;
                }
                auto const value = entry->get();
                if (value.size() != crypto::HashType::SIZE)
                {
                    hashes.emplace_back(std::nullopt);
                    continue;
                }
                hashes.emplace_back(crypto::HashType(value, crypto::HashType::FromBinary));
            }
            co_return hashes;
        }
        for (auto number = from; number <= to; ++number)
        {
            hashes.push_back(co_await hashAt(number));
        }
        co_return hashes;
    }

    task::Task<std::optional<protocol::BlockNumber>> pinnedBlockNumber(
        crypto::HashType const& hash) const
    {
        if (op)
        {
            co_return co_await op->window->blockNumber(hash);
        }
        if (snapshot)
        {
            co_return co_await ledger::getBlockNumber(*snapshot, hash, ledger::fromStorage);
        }
        co_return std::nullopt;
    }
};

task::Task<LogPollView> captureLogPollView(NodeService& node, bool trackLogReorgs)
{
    LogPollView view{.node = node, .op = std::nullopt, .snapshot = {}};
    if (auto const& reader = node.opCanonicalReader())
    {
        view.op = co_await reader->captureHeadView();
        view.head = trackLogReorgs ? view.op->head : view.op->finalized;
        view.stableThrough = view.op->finalized;
    }
    else if (trackLogReorgs && node.ethLogReorgDepth() > 0)
    {
        auto const& snapshot = node.ethLogSnapshot();
        if (!snapshot || !(view.snapshot = snapshot()))
        {
            BOOST_THROW_EXCEPTION(BCOS_ERROR(
                ledger::LedgerError::GetStorageError, "Eth log read snapshot unavailable"));
        }
        view.head = co_await ledger::getCurrentBlockNumber(*view.snapshot, ledger::fromStorage);
        view.stableThrough =
            std::max(protocol::BlockNumber{0}, view.head - node.ethLogReorgDepth());
    }
    else
    {
        view.head = co_await ledger::getCurrentBlockNumber(*node.ledger());
        view.stableThrough = view.head;
    }
    co_return view;
}

task::Task<LogFilterCursor::Blocks::iterator> firstReplacedBlock(
    LogPollView const& view, LogFilterCursor::Blocks& observed)
{
    if (observed.empty())
    {
        co_return observed.end();
    }
    auto const tip = std::prev(observed.end());
    if (tip->first <= view.head && (co_await view.hashAt(tip->first)) == tip->second.hash)
    {
        co_return observed.end();
    }
    // The retained history is a contiguous suffix. Equal hashes imply equal parents,
    // so all the matches precede all the replacements in the captured canonical chain.
    auto first = observed.begin()->first;
    auto last = tip->first;
    while (first < last)
    {
        auto const middle = std::midpoint(first, last);
        if (middle <= view.head && (co_await view.hashAt(middle)) == observed.at(middle).hash)
        {
            first = middle + 1;
        }
        else
        {
            last = middle;
        }
    }
    co_return observed.find(first);
}

class LogFilterHistoryFull : public std::runtime_error
{
public:
    LogFilterHistoryFull() : std::runtime_error("log filter history capacity exhausted") {}
};

void appendRemovedLogs(Json::Value& changes, std::string const& encoded)
{
    Json::Value logs;
    if (!Json::Reader().parse(encoded, logs) || !logs.isArray())
    {
        throw std::logic_error("invalid retained log filter history");
    }
    for (auto& log : logs)
    {
        log["removed"] = true;
        changes.append(std::move(log));
    }
}

LogFilterCursor::Blocks::iterator appendRemovalPage(Json::Value& changes,
    LogFilterCursor::Blocks::iterator next, LogFilterCursor::Blocks::iterator end,
    int64_t& remaining, size_t& released)
{
    for (; next != end; ++next)
    {
        auto const& block = next->second;
        if (!block.logs.empty())
        {
            if (remaining == 0)
            {
                break;
            }
            appendRemovedLogs(changes, block.logs);
            --remaining;
        }
        released += block.historyBytes();
    }
    return next;
}

void requireCompleteLogBlock(protocol::Block::Ptr const& block)
{
    if (!block || !block->blockHeader() ||
        block->receiptsSize() !=
            std::max(block->transactionsMetaDataSize(), block->transactionsSize()))
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InternalError, "incomplete log block read"));
    }
}
}  // namespace

task::Task<std::string> FilterSystem::newBlockFilter(std::string_view groupId)
{
    ensureFilterSlotAvailable("newBlockFilter");
    auto nodeService = getNodeService(groupId, "newBlockFilter");
    auto latestBlockNumber = co_await pollingTip(*nodeService);
    auto filter = std::make_shared<Filter>(
        BlocksSubscription, 0, nullptr, false, latestBlockNumber + 1, groupId);
    auto id = insertFilter(filter);
    FILTER_LOG(TRACE) << LOG_BADGE("newBlockFilter") << LOG_KV("id", id)
                      << LOG_KV("startBlockNumber", latestBlockNumber);
    co_return toQuantity(id);
}

task::Task<std::string> FilterSystem::newPendingTxFilter(std::string_view groupId)
{
    return newPendingTxFilter(groupId, /*web3=*/false);
}

task::Task<std::string> FilterSystem::newPendingTxFilter(std::string_view groupId, bool web3)
{
    ensureFilterSlotAvailable("newPendingTxFilter");
    auto nodeService = getNodeService(groupId, "newPendingTxFilter");
    if (web3 && nodeService->executorVersion() >= ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        auto filter = std::make_shared<Filter>(
            PendingTransactionsSubscription, 0, nullptr, false, 0, groupId);
        auto* pool = nodeService->memPool();
        filter->setPendingAdmissionCursor(pool ? pool->pendingAdmissionCursor() : 0);
        co_return toQuantity(insertFilter(filter));
    }
    auto latestBlockNumber = co_await pollingTip(*nodeService);
    auto filter = std::make_shared<Filter>(
        PendingTransactionsSubscription, 0, nullptr, false, latestBlockNumber + 1, groupId);
    auto id = insertFilter(filter);
    FILTER_LOG(TRACE) << LOG_BADGE("newPendingTxFilter") << LOG_KV("id", id)
                      << LOG_KV("startBlockNumber", latestBlockNumber);
    co_return toQuantity(id);
}

task::Task<std::string> FilterSystem::newFilter(std::string_view groupId, FilterRequest::Ptr params)
{
    if (!params->checkBlockRange())
    {
        FILTER_LOG(WARNING) << LOG_BADGE("newFilter") << LOG_DESC("invalid block range params")
                            << LOG_KV("fromBlock", params->fromBlock())
                            << LOG_KV("toBlock", params->toBlock());
        BOOST_THROW_EXCEPTION(
            JsonRpcException(params->InvalidParamsCode(), "invalid block range params"));
    }
    ensureFilterSlotAvailable("newFilter");
    auto nodeService = getNodeService(groupId, "newFilter");
    if (!params->blockHash().empty())
    {
        auto filter = std::make_shared<Filter>(LogsSubscription, 0, params, false, 0, groupId);
        filter->logCursor().budget = m_logHistoryBudget;
        auto id = insertFilter(filter);
        FILTER_LOG(TRACE) << LOG_BADGE("newFilter") << LOG_KV("id", id)
                          << LOG_KV("blockHash", params->blockHash());
        co_return toQuantity(id);
    }
    auto view = co_await captureLogPollView(*nodeService, m_trackLogReorgs);
    auto filter =
        std::make_shared<Filter>(LogsSubscription, 0, params, false, view.head + 1, groupId);
    auto& cursor = filter->logCursor();
    cursor.budget = m_logHistoryBudget;
    if (params->fromIsLatest() && view.head > view.stableThrough)
    {
        // Old unfinalized blocks were never delivered, but any sibling selected after
        // installation is new. Retain their hashes without logs so even a deeper
        // replacement starts at the first changed height without retracting unseen logs.
        auto const count = static_cast<size_t>(view.head - view.stableThrough);
        auto const bytes = count * LogFilterCursor::Block{}.historyBytes();
        if (!cursor.budget->reserveForNewFilter(bytes))
        {
            FILTER_LOG(WARNING) << LOG_BADGE("newFilter")
                                << LOG_DESC("log filter history capacity exhausted")
                                << LOG_KV("requestedBytes", bytes)
                                << LOG_KV("usedBytes", cursor.budget->usedBytes())
                                << LOG_KV("capacity", cursor.budget->capacity())
                                << LOG_KV("perFilterCapacity", cursor.budget->perFilterCapacity())
                                << LOG_KV(
                                       "admissionLimit", cursor.budget->newFilterAdmissionLimit())
                                << LOG_KV("windowBlocks", count);
            BOOST_THROW_EXCEPTION(JsonRpcException(
                InvalidParamsCode(), "log filter history capacity exhausted; retry later"));
        }
        cursor.historyBytes = bytes;
        auto hashes = co_await view.hashesInRange(view.stableThrough + 1, view.head);
        if (hashes.size() != count)
        {
            BOOST_THROW_EXCEPTION(
                JsonRpcException(InvalidParamsCode(), "filter installation block not found"));
        }
        for (size_t i = 0; i < count; ++i)
        {
            if (!hashes[i])
            {
                BOOST_THROW_EXCEPTION(
                    JsonRpcException(InvalidParamsCode(), "filter installation block not found"));
            }
            auto const number = view.stableThrough + 1 + static_cast<protocol::BlockNumber>(i);
            cursor.observed.emplace_hint(
                cursor.observed.end(), number, LogFilterCursor::Block{*hashes[i], {}});
        }
    }
    auto id = insertFilter(filter);
    FILTER_LOG(TRACE) << LOG_BADGE("newFilter") << LOG_KV("id", id)
                      << LOG_KV("startBlockNumber", cursor.next);
    co_return toQuantity(id);
}

task::Task<Json::Value> FilterSystem::getFilterChangeImpl(std::string_view groupId, u256 filterID)
{
    auto filter = getFilterByID(groupId, filterID);
    if (filter == nullptr)
    {
        FILTER_LOG(WARNING) << LOG_BADGE("getFilterChangeImpl") << LOG_DESC("filter not found")
                            << LOG_KV("id", filterID);
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(), "filter not found"));
    }
    filter->updateLastAccessTime();
    FILTER_LOG(TRACE) << LOG_BADGE("getFilterChangeImpl") << LOG_KV("id", filterID)
                      << LOG_KV("subType", filter->type());

    Json::Value jValue(Json::arrayValue);
    switch (filter->type())
    {
    case PendingTransactionsSubscription:
    {
        jValue = co_await getPendingTxChangeImpl(groupId, filter);
        break;
    }
    case LogsSubscription:
    {
        jValue = co_await getLogChangeImpl(groupId, filter);
        break;
    }
    case BlocksSubscription:
    {
        jValue = co_await getBlockChangeImpl(groupId, filter);
        break;
    }
    default:
        break;
    }
    co_return jValue;
}

task::Task<Json::Value> FilterSystem::getBlockChangeImpl(
    std::string_view groupId, Filter::Ptr filter)
{
    auto nodeService = getNodeService(groupId, "getBlockChangeImpl");
    auto latestBlockNumber = co_await pollingTip(*nodeService);
    auto startBlockNumber = filter->startBlockNumber();

    if (latestBlockNumber < startBlockNumber)
    {  // Since the last query, no new blocks have been generated
        co_return Json::Value(Json::arrayValue);
    }
    // limit the number of blocks processed
    auto processBlockNum =
        std::min(latestBlockNumber - startBlockNumber + 1, m_maxBlockProcessPerReq);
    filter->setStartBlockNumber(startBlockNumber + processBlockNum);

    FILTER_LOG(DEBUG) << LOG_BADGE("getBlockChangeImpl") << LOG_KV("id", filter->id())
                      << LOG_KV("latestBlockNumber", latestBlockNumber)
                      << LOG_KV("startBlockNumber", startBlockNumber)
                      << LOG_KV("processBlockNum", processBlockNum)
                      << LOG_KV("nextStartBlockNumber", startBlockNumber + processBlockNum);
    Json::Value jResult(Json::arrayValue);
    for (auto i = 0; i < processBlockNum; ++i)
    {
        auto hash = co_await ledger::getBlockHash(*nodeService->ledger(), startBlockNumber + i);
        jResult.append(hash.hexPrefixed());
    }
    co_return jResult;
}

task::Task<Json::Value> FilterSystem::getPendingTxChangeImpl(
    std::string_view groupId, Filter::Ptr filter)
{
    auto nodeService = getNodeService(groupId, "getPendingTxChangeImpl");
    if (auto const cursor = filter->pendingAdmissionCursor())
    {
        auto* pool = nodeService->memPool();
        Json::Value changes(Json::arrayValue);
        if (!pool)
        {
            co_return changes;
        }
        auto const hashes = pool->pendingAdmissions(*cursor);
        if (!hashes)
        {
            if (filter->pendingAdmissionCursor() != cursor)
            {
                co_return changes;
            }
            BOOST_THROW_EXCEPTION(JsonRpcException(
                InvalidParamsCode(), "pending transaction filter history expired"));
        }
        for (auto const& hash : *hashes)
        {
            changes.append(hash.hexPrefixed());
        }
        // Concurrent polls of one filter may read the same page. Only the poll that advances
        // this cursor publishes the hashes, independently of other filters' cursors.
        if (!filter->advancePendingAdmissionCursor(*cursor, *cursor + hashes->size()))
        {
            co_return Json::Value(Json::arrayValue);
        }
        co_return changes;
    }
    auto latestBlockNumber = co_await pollingTip(*nodeService);
    auto startBlockNumber = filter->startBlockNumber();
    if (latestBlockNumber < startBlockNumber)
    {  // Since the last query, no new blocks have been generated
        co_return Json::Value(Json::arrayValue);
    }
    // limit the number of blocks processed
    auto processBlockNum =
        std::min(latestBlockNumber - startBlockNumber + 1, m_maxBlockProcessPerReq);
    filter->setStartBlockNumber(startBlockNumber + processBlockNum);

    FILTER_LOG(DEBUG) << LOG_BADGE("getPendingTxChangeImpl") << LOG_KV("id", filter->id())
                      << LOG_KV("latestBlockNumber", latestBlockNumber)
                      << LOG_KV("startBlockNumber", startBlockNumber)
                      << LOG_KV("processBlockNum", processBlockNum)
                      << LOG_KV("nextStartBlockNumber", startBlockNumber + processBlockNum);

    Json::Value jRes(Json::arrayValue);
    for (auto i = 0; i < processBlockNum; ++i)
    {
        auto block = co_await ledger::getBlockData(
            *nodeService->ledger(), i + startBlockNumber, bcos::ledger::TRANSACTIONS_HASH);
        for (std::size_t index = 0; index < block->transactionsMetaDataSize(); ++index)
        {
            jRes.append(block->transactionHash(index).hexPrefixed());
        }
    }
    co_return jRes;
}

task::Task<Json::Value> FilterSystem::getLogChangeImpl(std::string_view groupId, Filter::Ptr filter)
{
    auto nodeService = getNodeService(groupId, "getLogChangeImpl");
    try
    {
        co_return co_await collectLogChanges(*nodeService, filter->params(), filter->logCursor());
    }
    catch (LogFilterHistoryFull const&)
    {
        uninstallFilterImpl(groupId, filter->id());
        FILTER_LOG(WARNING) << LOG_BADGE("getLogChangeImpl")
                            << LOG_DESC("log filter expired at history capacity")
                            << LOG_KV("id", filter->id())
                            << LOG_KV("historyBudgetBytes", m_logHistoryBudget->usedBytes())
                            << LOG_KV("historyBudgetCapacity", m_logHistoryBudget->capacity())
                            << LOG_KV("perFilterHistoryCapacity",
                                   m_logHistoryBudget->perFilterCapacity());
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(),
            "log filter history exhausted; reinstall the filter and backfill with eth_getLogs"));
    }
}

task::Task<Json::Value> FilterSystem::collectLogChanges(
    NodeService& node, FilterRequest::ConstPtr params, LogFilterCursor& cursor)
{
    Json::Value changes(Json::arrayValue);
    if (!params->blockHash().empty())
    {
        co_return changes;
    }
    // Only one poll may read and update a cursor at a time. A coroutine can resume on a
    // different thread, so use a guard that does not depend on thread ownership.
    if (cursor.polling.exchange(true, std::memory_order_acquire))
    {
        co_return changes;
    }
    auto guard =
        gsl::finally([&cursor] { cursor.polling.store(false, std::memory_order_release); });

    if (cursor.expired)
    {
        throw LogFilterHistoryFull{};
    }
    auto remaining = m_maxBlockProcessPerReq;
    size_t released = 0;
    if (!cursor.removals.empty())
    {
        auto nextRemoval = appendRemovalPage(
            changes, cursor.removals.begin(), cursor.removals.end(), remaining, released);
        cursor.removals.erase(cursor.removals.begin(), nextRemoval);
        cursor.historyBytes -= released;
        cursor.budget->release(released);
        co_return changes;
    }

    auto view = co_await captureLogPollView(node, m_trackLogReorgs);
    auto rewind = co_await firstReplacedBlock(view, cursor.observed);
    auto next = rewind == cursor.observed.end() ? cursor.next : rewind->first;
    auto const stableEnd = rewind != cursor.observed.end() && rewind->first <= view.stableThrough ?
                               rewind :
                               cursor.observed.upper_bound(view.stableThrough);
    for (auto it = cursor.observed.begin(); it != stableEnd; ++it)
    {
        released += it->second.historyBytes();
    }
    // Compare the old branch before dropping entries now at or below finality: an OP
    // replacement may already have finalized and pruned its sibling between two polls.
    auto nextRemoval =
        appendRemovalPage(changes, rewind, cursor.observed.end(), remaining, released);

    auto const end = params->toIsLatest() ? view.head : std::min(params->toBlock(), view.head);
    auto const count = std::clamp(end - next + 1, int64_t{0}, remaining);
    LogFilterCursor::Blocks added;
    size_t retained = cursor.historyBytes - released;
    constexpr auto flags = ledger::HEADER | ledger::RECEIPTS | ledger::TRANSACTIONS_HASH;
    for (auto limit = next + count; next < limit; ++next)
    {
        auto block = co_await view.block(next, flags);
        requireCompleteLogBlock(block);
        auto const hash = protocol::canonicalBlockHash(*block->blockHeader());
        protocol::stampReceiptBlockPositions(*block);
        Json::Value logs(Json::arrayValue);
        m_matcher->matches(params, block, logs);
        auto const reversible = next > view.stableThrough;
        if (reversible)
        {
            auto const it = added
                                .emplace(next, LogFilterCursor::Block{hash,
                                                   logs.empty() ? std::string{} : printJson(logs)})
                                .first;
            retained += it->second.historyBytes();
        }
        for (auto& log : logs)
        {
            changes.append(std::move(log));
        }
    }
    if (retained != cursor.historyBytes &&
        (retained > cursor.budget->perFilterCapacity() ||
            !cursor.budget->replace(cursor.historyBytes, retained)))
    {
        cursor.expired = true;
        throw LogFilterHistoryFull{};
    }

    // Commit only after every read succeeded. Transferring the staged map entries avoids
    // allocations after the old entries have been erased.
    cursor.observed.erase(cursor.observed.begin(), stableEnd);
    cursor.observed.erase(rewind, nextRemoval);
    while (nextRemoval != cursor.observed.end())
    {
        cursor.removals.insert(cursor.observed.extract(nextRemoval++));
    }
    cursor.observed.merge(added);
    cursor.historyBytes = retained;
    cursor.next = next;
    co_return changes;
}

task::Task<Json::Value> FilterSystem::getFilterLogsImpl(std::string_view groupId, u256 filterID)
{
    auto filter = getFilterByID(groupId, filterID);
    if (filter == nullptr || filter->type() != LogsSubscription)
    {
        FILTER_LOG(ERROR) << LOG_BADGE("getFilterLogsImpl") << LOG_DESC("filter not found")
                          << LOG_KV("id", filterID);
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(), "filter not found"));
    }
    auto params = m_factory->create(*(filter->params()));
    co_return co_await getLogsImpl(groupId, params, false);
}

task::Task<Json::Value> FilterSystem::getLogsImpl(std::string_view groupId,
    FilterRequest::Ptr params, bool needCheckRange, std::optional<HeadReadView> view)
{
    // getLatestBlockNumber and getLogsInternal use the same node service
    auto nodeService = getNodeService(groupId, "getLogsImpl");
    if (!params->blockHash().empty())
    {  // when blockHash is not empty, match logs within the specified block
        auto matcher = m_matcher;
        auto const requestedHash =
            bcos::crypto::HashType(params->blockHash(), bcos::crypto::HashType::FromHex);
        // EIP-234 pins the identity, not just the height. Read the hash index, header, ordered
        // transactions and receipts through the same retained Op branch or committed view.
        // The legacy non-reorg path keeps the existing retry and hash check.
        auto const& opReader = nodeService->opCanonicalReader();
        auto const usePinnedRead =
            m_trackLogReorgs && (opReader || nodeService->ethLogReorgDepth() > 0);
        auto const attempts = usePinnedRead ? 1 : 2;
        protocol::Block::Ptr block;
        for (int attempt = 0; attempt < attempts; ++attempt)
        {
            constexpr auto flags = ledger::HEADER | ledger::RECEIPTS | ledger::TRANSACTIONS_HASH;
            if (opReader)
            {
                block = co_await opReader->unfinalizedBlock(requestedHash, flags);
            }
            if (!block && usePinnedRead)
            {
                auto pinned = co_await captureLogPollView(*nodeService, m_trackLogReorgs);
                if (auto number = co_await pinned.pinnedBlockNumber(requestedHash);
                    number && *number >= 0 && *number <= pinned.head)
                {
                    block = co_await pinned.block(*number, flags);
                }
            }
            else if (!block)
            {
                auto const ledger = nodeService->ledger();
                protocol::BlockNumber blockNumber;
                try
                {
                    blockNumber = co_await ledger::getBlockNumber(*ledger, requestedHash);
                }
                catch (std::exception const&)
                {
                    BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(), "unknown block"));
                }
                block = co_await ledger::getBlockData(*ledger, blockNumber, flags);
            }
            if (block && block->blockHeader() &&
                protocol::canonicalBlockHash(*block->blockHeader()) == requestedHash)
            {
                break;
            }
            if (block)
            {
                FILTER_LOG(WARNING)
                    << LOG_BADGE("getLogsImpl") << LOG_DESC("block hash changed")
                    << LOG_KV("requestedHash", requestedHash.hex()) << LOG_KV("attempt", attempt);
            }
            block = nullptr;
        }
        if (block == nullptr)
        {
            // Do not answer with whatever currently sits at the height the hash used to map to.
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(), "unknown block"));
        }
        requireCompleteLogBlock(block);
        Json::Value jArray(Json::arrayValue);
        // Derive the block position before matching: the matcher reads logIndex off the receipts,
        // and a stored value is not authoritative (historical rows may predate the field).
        protocol::stampReceiptBlockPositions(*block);
        // Same response ceiling as the range branch. Selecting a dense block by hash would
        // otherwise bypass the cap that rejects it when selected by height, making the advertised
        // one-shot bound depend on which selector the caller happened to use.
        auto const blockNumber = block->blockHeader()->number();
        requireWithinLogBudget(matcher->matches(params, block, jArray, MAX_RETURNED_LOGS_PER_QUERY),
            blockNumber, blockNumber);
        co_return jArray;
    }
    else
    {
        if (auto const& reader = nodeService->opCanonicalReader(); reader && !view)
        {
            view = co_await reader->captureHeadView();
        }
        auto latestBlockNumber = view ? view->head : getLatestBlockNumber(*nodeService);
        auto fromBlock = params->fromBlock();
        auto toBlock = params->toBlock();
        if (needCheckRange && !params->checkBlockRange())
        {
            FILTER_LOG(WARNING) << LOG_BADGE("getLogsImpl")
                                << LOG_DESC("invalid block range params")
                                << LOG_KV("fromBlock", fromBlock) << LOG_KV("toBlock", toBlock);
            BOOST_THROW_EXCEPTION(
                JsonRpcException(params->InvalidParamsCode(), "invalid block range params"));
        }
        fromBlock = params->fromIsLatest() ? latestBlockNumber : fromBlock;
        toBlock = params->toIsLatest() ? latestBlockNumber : std::min(toBlock, latestBlockNumber);
        if (fromBlock > latestBlockNumber)
        {  // the block of interest has not been generated yet
            co_return Json::Value(Json::arrayValue);
        }
        if (toBlock < fromBlock)
        {
            co_return Json::Value(Json::arrayValue);
        }
        // This function has three entry points, and all three now fail closed on a range wider
        // than m_maxBlockRange:
        //   * eth_getLogs                     (FilterSystem::getLogs)
        //   * eth_getFilterLogs               (FilterSystem::getFilterLogsImpl)
        //   * getLogs on the legacy JSON-RPC   (JsonRpcImpl_2_0::getLogs)
        // None of them has a cursor, so truncating would answer a *smaller, plausible-looking*
        // log set instead of the requested one and silently hide events. Only the paginating
        // path -- getLogChangeImpl / eth_getFilterChanges -- keeps its silent clamp, because it
        // advances startBlockNumber and the caller resumes from there.
        //
        // m_maxBlockRange is deliberately NOT the same knob as m_maxBlockProcessPerReq: the
        // latter is the paging step those streaming paths spend on every poll, so raising it to
        // a query-sized window would multiply the work of each eth_getFilterChanges call. The
        // range cap is web3_rpc.filter_max_block_range (rpc.filter_max_block_range on the
        // legacy listener); raise it to widen the one-shot window.
        auto const blockRange = toBlock - fromBlock + 1;
        if (blockRange > m_maxBlockRange)
        {
            FILTER_LOG(WARNING) << LOG_BADGE("getLogsImpl") << LOG_DESC("block range exceeds limit")
                                << LOG_KV("fromBlock", fromBlock) << LOG_KV("toBlock", toBlock)
                                << LOG_KV("blockRange", blockRange)
                                << LOG_KV("maxBlockRange", m_maxBlockRange);
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(),
                "block range too large: requested " + std::to_string(blockRange) +
                    " blocks, limit is " + std::to_string(m_maxBlockRange) +
                    " (filter_max_block_range); retry in chunks of " +
                    std::to_string(m_maxBlockRange) + " blocks"));
        }
        params->setFromBlock(fromBlock);
        params->setToBlock(toBlock);
        // One-shot caller: a result larger than MAX_RETURNED_LOGS_PER_QUERY is refused rather
        // than returned, because there is no cursor to resume from (see getLogsInternal).
        co_return co_await getLogsInternal(
            *nodeService, std::move(params), view ? &*view : nullptr);
    }
}

task::Task<Json::Value> FilterSystem::getLogsInternal(
    NodeService& nodeService, FilterRequest::Ptr params, HeadReadView const* view)
{
    auto fromBlock = params->fromBlock();
    auto toBlock = params->toBlock();
    Json::Value jArray(Json::arrayValue);
    auto matcher = m_matcher;
    constexpr auto flags = ledger::HEADER | ledger::RECEIPTS | ledger::TRANSACTIONS_HASH;
    for (auto number = fromBlock; number <= toBlock; ++number)
    {
        auto block = co_await (view ? blockInView(*view, number, flags) :
                                      ledger::getBlockData(*nodeService.ledger(), number, flags));
        requireCompleteLogBlock(block);
        // Derive the block position before matching: the matcher reads logIndex off the receipts,
        // and a stored value is not authoritative (historical rows may predate the field).
        protocol::stampReceiptBlockPositions(*block);
        // The budget is the query's, not the block's: _result accumulates across the loop, so
        // LogMatcher compares against its TOTAL size and stops before appending the entry that
        // would cross the cap. Checking after matches() returned would have let one dense block
        // materialise all of its matches before the guard fired.
        requireWithinLogBudget(matcher->matches(params, block, jArray, MAX_RETURNED_LOGS_PER_QUERY),
            fromBlock, toBlock);
    }
    co_return jArray;
}

void FilterSystem::requireWithinLogBudget(
    LogMatcher::BlockMatchOutcome const& outcome, int64_t fromBlock, int64_t toBlock)
{
    if (!outcome.budgetExceeded)
    {
        return;
    }
    FILTER_LOG(WARNING) << LOG_BADGE("getLogsImpl") << LOG_DESC("too many logs matched")
                        << LOG_KV("fromBlock", fromBlock) << LOG_KV("toBlock", toBlock)
                        << LOG_KV("matchedLogs", outcome.matched)
                        << LOG_KV("maxLogs", MAX_RETURNED_LOGS_PER_QUERY);
    BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(),
        "too many logs matched: over " + std::to_string(MAX_RETURNED_LOGS_PER_QUERY) +
            " logs in the requested range; narrow the range or add an address/topic filter"));
}
