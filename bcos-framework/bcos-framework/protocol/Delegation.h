#pragma once

#include <cstddef>

namespace bcos::protocol
{
inline constexpr std::size_t DELEGATION_DESIGNATION_SIZE = 23;

template <class View>
bool isDelegationDesignator(View const& code) noexcept
{
    return code.size() == DELEGATION_DESIGNATION_SIZE && code[0] == 0xef && code[1] == 0x01 &&
           code[2] == 0x00;
}
}  // namespace bcos::protocol
