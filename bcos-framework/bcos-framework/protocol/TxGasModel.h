/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *  http://www.apache.org/licenses/LICENSE-2.0
 */

#pragma once

#include <evmc/evmc.h>
#include <algorithm>
#include <cstdint>
#include <span>

namespace bcos::protocol::gas
{
inline constexpr unsigned CODE_DEPOSIT_GAS = 200;

// 3.17 charges the fields both EVM executors consume: creation and calldata.
inline int64_t compute_tx_intrinsic_cost(
    evmc_revision revision, bool create, std::span<const uint8_t> data)
{
    const auto zeroBytes = std::ranges::count(data, uint8_t{0});
    const auto nonzeroBytes = static_cast<int64_t>(data.size()) - zeroBytes;
    const auto dataCost = 4 * zeroBytes + (revision >= EVMC_ISTANBUL ? 16 : 68) * nonzeroBytes;
    const auto createCost = create && revision >= EVMC_HOMESTEAD ? 32000 : 0;
    const auto words = (static_cast<int64_t>(data.size()) + 31) / 32;
    const auto initCodeCost = create && revision >= EVMC_SHANGHAI ? 2 * words : 0;
    return 21000 + createCost + dataCost + initCodeCost;
}
}  // namespace bcos::protocol::gas
