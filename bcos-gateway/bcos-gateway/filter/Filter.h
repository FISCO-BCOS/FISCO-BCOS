#pragma once
#include "bcos-utilities/Common.h"
#include <concepts>

namespace bcos::gateway
{

struct Filter
{
    bool operator()(auto& filterObj, std::string_view groupID, std::integral auto moduleID,
        bcos::bytesConstRef message) const
        requires requires {
            { filterObj.filter(groupID, moduleID, message) } -> std::same_as<bool>;
        }
    {
        return filterObj.filter(groupID, moduleID, message);
    }
};
inline constexpr Filter filter{};

}  // namespace bcos::gateway
