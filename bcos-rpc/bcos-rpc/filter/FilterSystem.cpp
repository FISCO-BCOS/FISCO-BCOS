#include "bcos-rpc/filter/FilterSystem.h"
#include "bcos-rpc/jsonrpc/Common.h"
#include <bcos-framework/protocol/ReceiptBlockPosition.h>
#include <bcos-mempool/MemPoolImpl.h>
#include <bcos-rlp-protocol/BlockHeaderHash.h>
#include <optional>
#include <utility>

#define CPU_CORES (std::thread::hardware_concurrency() + 1)

using namespace bcos;
using namespace bcos::rpc;
using namespace bcos::rpc::filter;

FilterSystem::FilterSystem(boost::asio::io_context& _ioService, GroupManager::Ptr groupManager,
    std::string groupId, FilterRequestFactory::Ptr factory, int filterTimeout,
    int maxBlockProcessPerReq, int maxBlockRange)
  : m_filterTimeout(filterTimeout),
    m_maxBlockProcessPerReq(maxBlockProcessPerReq),
    m_maxBlockRange(maxBlockRange),
    m_groupManager(std::move(groupManager)),
    m_group(std::move(groupId)),
    m_matcher(std::make_shared<LogMatcher>()),
    m_factory(std::move(factory)),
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
        FilterMap::WriteAccessor accessor;
        if (m_filters.insert(accessor, {KeyType(filter->group(), id), filter}))
        {
            break;
        }
    }
    filter->setId(id);
    filter->updateLastAccessTime();
    return id;
}

void FilterSystem::cleanUpExpiredFilters()
{
    m_cleanUpTimer->restart();
    if (m_filters.empty())
    {
        return;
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
    FILTER_LOG(INFO) << LOG_DESC("cleanUpExpiredFilters") << LOG_KV("filters", m_filters.size())
                     << LOG_KV("erasedFilters", expiredFilters.size())
                     << LOG_KV("traversedFiltersNum", traversedFiltersNum);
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
// Polling filters have a height cursor. Use finalized blocks on OP so a replacement
// at a previously observed height cannot disappear behind the cursor.
task::Task<protocol::BlockNumber> pollingTip(NodeService& nodeService)
{
    if (auto const& reader = nodeService.opCanonicalReader())
    {
        co_return (co_await reader->finalized()).number;
    }
    co_return co_await ledger::getCurrentBlockNumber(*nodeService.ledger());
}
}  // namespace

task::Task<std::string> FilterSystem::newBlockFilter(std::string_view groupId)
{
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
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(), "invalid block range params"));
    }
    auto nodeService = getNodeService(groupId, "newFilter");
    auto latestBlockNumber = co_await pollingTip(*nodeService);
    auto filter = std::make_shared<Filter>(
        LogsSubscription, 0, params, false, latestBlockNumber + 1, groupId);
    auto id = insertFilter(filter);
    FILTER_LOG(TRACE) << LOG_BADGE("newFilter") << LOG_KV("id", id)
                      << LOG_KV("startBlockNumber", latestBlockNumber);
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
    auto nodeService = getNodeService(groupId, "getLogsImpl");
    std::optional<HeadReadView> view;
    if (auto const& reader = nodeService->opCanonicalReader())
    {
        view = co_await reader->captureHeadView();
    }
    auto const latestBlockNumber =
        view ? view->finalized : co_await ledger::getCurrentBlockNumber(*nodeService->ledger());
    auto fromBlock = filter->params()->fromBlock();
    auto toBlock = filter->params()->toBlock();
    auto fromIsLatest = filter->params()->fromIsLatest();
    auto toIsLatest = filter->params()->toIsLatest();

    /* clang-format off */   
    //   -------------------------------------------------------------------------------------------
    //   The values of (fromBlock, toBlock) may be:
    //   1. (latest, latest)
    //   2. [from, latest)
    //   3. [from, to]
    //   -------------------------------------------------------------------------------------------
    //   "end < begin" is equivalent to the following conditions:
    //   1. (fromBlock, toBlock) => [from, latest)
    //     - from > latestBlockNumber (the block of interest has not been generated yet)
    //     - Since the last query, no new blocks have been generated
    //   2. (fromBlock, toBlock) => [from, to] 
    //     - from > latestBlockNumber (the block of interest has not been generated yet)
    //     - to < latestBlockNumber (the blocks of interest are those that have already been stored)
    //     - Since the last query, no new blocks have been generated
    //     - All blocks within the interval [from, to] have been processed
    //   3. (fromBlock, toBlock) => (latest, latest)
    //     - Since the last query, no new blocks have been generated
    //   -------------------------------------------------------------------------------------------
    /* clang-format on */
    auto const end = toIsLatest ? latestBlockNumber : std::min(toBlock, latestBlockNumber);
    auto const startBlockNumber = filter->startBlockNumber();
    auto const begin = fromIsLatest ? startBlockNumber : std::max(fromBlock, startBlockNumber);
    if (end < begin)
    {
        co_return Json::Value(Json::arrayValue);
    }

    auto params = m_factory->create(*(filter->params()));
    auto const processBlockNum = std::min(end - begin + 1, m_maxBlockProcessPerReq);
    auto const nextBlockNumber = begin + processBlockNum;
    params->setFromBlock(begin);
    params->setToBlock(nextBlockNumber - 1);
    if (!view)
    {
        filter->setStartBlockNumber(nextBlockNumber);
    }
    auto logs = co_await getLogsInternal(
        *nodeService, std::move(params), /*enforceLogCountCap=*/false, view ? &*view : nullptr);
    // Publish the cursor after a successful read and cap each request at one page of work.
    if (view && !filter->advanceStartBlockNumber(startBlockNumber, nextBlockNumber))
    {
        // The poll that advanced the cursor owns this page.
        co_return Json::Value(Json::arrayValue);
    }
    FILTER_LOG(DEBUG) << LOG_BADGE("getLogChangeImpl") << LOG_KV("id", filter->id())
                      << LOG_KV("latestBlockNumber", latestBlockNumber)
                      << LOG_KV("startBlockNumber", startBlockNumber)
                      << LOG_KV("processBlockNum", processBlockNum)
                      << LOG_KV("nextStartBlockNumber", nextBlockNumber) << LOG_KV("begin", begin)
                      << LOG_KV("end", end) << LOG_KV("from", begin)
                      << LOG_KV("to", nextBlockNumber - 1);
    co_return logs;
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
        // EIP-234: a successful result must belong to the requested hash. The ledger resolves a
        // hash to a height and reads the block at that height in two independent reads with no
        // request-wide snapshot, so a legitimate reorg between them can make the second read
        // return a different block (or none) for the same height. Answering it would report
        // another block's logs under the hash the caller asked for. Re-resolve once with a fresh
        // mapping and fail closed if the header still does not match: this closes the interleaving
        // that returns another block's logs. It checks the header only; assembling the header,
        // transaction list and receipts from one read snapshot is the complete fix and is tracked
        // separately, because it needs a ledger/storage API this layer does not have.
        protocol::Block::Ptr block;
        for (int attempt = 0; attempt < 2; ++attempt)
        {
            constexpr auto flags = ledger::HEADER | ledger::RECEIPTS | ledger::TRANSACTIONS_HASH;
            if (auto const& reader = nodeService->opCanonicalReader())
            {
                block = co_await reader->unfinalizedBlock(requestedHash, flags);
            }
            if (!block)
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
            if (block && protocol::canonicalBlockHash(*block->blockHeader()) == requestedHash)
            {
                break;
            }
            FILTER_LOG(WARNING) << LOG_BADGE("getLogsImpl") << LOG_DESC("block hash changed")
                                << LOG_KV("requestedHash", requestedHash.hex())
                                << LOG_KV("attempt", attempt);
            block = nullptr;
        }
        if (block == nullptr)
        {
            // Do not answer with whatever currently sits at the height the hash used to map to.
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParamsCode(), "unknown block"));
        }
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
                JsonRpcException(InvalidParamsCode(), "invalid block range params"));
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
            *nodeService, std::move(params), /*enforceLogCountCap=*/true, view ? &*view : nullptr);
    }
}

task::Task<Json::Value> FilterSystem::getLogsInternal(NodeService& nodeService,
    FilterRequest::Ptr params, bool enforceLogCountCap, HeadReadView const* view)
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
        // Derive the block position before matching: the matcher reads logIndex off the receipts,
        // and a stored value is not authoritative (historical rows may predate the field).
        protocol::stampReceiptBlockPositions(*block);
        // The budget is the query's, not the block's: _result accumulates across the loop, so
        // LogMatcher compares against its TOTAL size and stops before appending the entry that
        // would cross the cap. Checking after matches() returned would have let one dense block
        // materialise all of its matches before the guard fired.
        requireWithinLogBudget(
            matcher->matches(params, block, jArray,
                enforceLogCountCap ? MAX_RETURNED_LOGS_PER_QUERY : /*unlimited=*/0),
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
