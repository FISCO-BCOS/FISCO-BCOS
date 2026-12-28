/*
 *  Copyright (C) 2021 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 * @brief host context
 * @file EVMHostInterface.h
 * @author: xingqiangbai
 * @date: 2021-05-24
 */

#pragma once

#include "evmc/evmc.h"
#include <boost/optional.hpp>

namespace bcos
{
namespace executor
{
const evmc_host_interface* getHostInterface();

// EVMC ABI 19 returns the entire state-gas budget on any failure, including REVERT.
// Apply this after the host has mapped the child's final status.
inline evmc_result makeHostCallResult(const evmc_message& message, evmc_result result) noexcept
{
    if (result.status_code != EVMC_SUCCESS)
    {
        result.state_gas = {.left = message.state_gas, .spilled = 0};
    }
    return result;
}

inline evmc_result makeHostCallResult(const evmc_message& message, evmc_status_code status) noexcept
{
    evmc_result result{};
    result.status_code = status;
    return makeHostCallResult(message, result);
}
}  // namespace executor
}  // namespace bcos
