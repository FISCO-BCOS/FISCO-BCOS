#pragma once

#include "bcos-rpc/filter/FilterSystem.h"
#include "bcos-rpc/web3jsonrpc/model/Web3FilterRequest.h"
#include "bcos-rpc/web3jsonrpc/utils/Common.h"

namespace bcos
{
namespace rpc
{

class Web3FilterSystem : public FilterSystem
{
public:
    Web3FilterSystem(boost::asio::io_context& _ioService, GroupManager::Ptr groupManager,
        const std::string& groupId, int filterTimeout, int maxBlockProcessPerReq, int maxBlockRange,
        size_t maxFilters = DEFAULT_MAX_ACTIVE_FILTERS,
        size_t logHistoryBudgetBytes = LogFilterHistoryBudget::c_defaultCapacity,
        size_t perFilterHistoryBytes = LogFilterHistoryBudget::c_defaultPerFilterCapacity)
      : FilterSystem(_ioService, groupManager, groupId,
            std::make_shared<Web3FilterRequestFactory>(), filterTimeout, maxBlockProcessPerReq,
            maxBlockRange, /*trackLogReorgs=*/true, maxFilters, logHistoryBudgetBytes,
            perFilterHistoryBytes)
    {}

    virtual int32_t InvalidParamsCode() override { return Web3JsonRpcError::Web3DefaultError; }
};

}  // namespace rpc
}  // namespace bcos
