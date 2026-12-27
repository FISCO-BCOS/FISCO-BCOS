#pragma once
#include "Filter.h"
#include "bcos-framework/protocol/Protocol.h"

namespace bcos::gateway
{

struct ReadOnlyFilter
{
    bool filter(std::string_view /*groupID*/, std::integral auto moduleID,
        bcos::bytesConstRef /*message*/) const
    {
        // ModuleID whitelist only allow BlockSync
        return moduleID == static_cast<decltype(moduleID)>(protocol::BlockSync);
    }
};

}  // namespace bcos::gateway
