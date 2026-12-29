/**
 *  Copyright (C) 2026 FISCO BCOS.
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
 */
#pragma once

#include "bcos-ledger/LedgerMethods.h"
#include "bcos-task/TBBWait.h"
#include <evmc/evmc.h>
#include <algorithm>
#include <cstddef>
#include <evmc/evmc.hpp>
#include <stdexcept>

namespace bcos::executor_v1::eth
{
/// Resolve a BLOCKHASH for the EthereumExecutor (executor_version=2) through @p backend, which
/// may be a committed backend or a candidate-chain view so block hashes follow account state on
/// the selected branch. Bounded to the last 256 ancestors below @p currentHeight (Yellow Paper
/// H.4); out-of-window heights return zero hash even in strict mode. With @p strictMissingHash
/// false (initializer default) a missing or contradictory hash row also fails closed to zero
/// or the stored value. With strict true (block verification) a missing in-window ancestor hash
/// row, or a hash whose reverse hash->number mapping on the same view does not return to
/// blockNumber, throws instead so callers report a storage error rather than feed a wrong hash
/// into a contract and misjudge stateRoot. Throws
/// on storage failure; EthereumHost::get_block_hash is the noexcept boundary that catches.
template <class Backend>
evmc::bytes32 ethBlockHashLookupFromStorage(
    Backend& backend, int64_t blockNumber, int64_t currentHeight, bool strictMissingHash = false)
{
    constexpr int64_t kMaxBlockHashLookback = 256;
    if (blockNumber < 0)
    {
        return {};
    }
    if (currentHeight < 0 || blockNumber >= currentHeight ||
        currentHeight - blockNumber > kMaxBlockHashLookback)
    {
        return {};
    }

    auto hashOpt = task::tbb::syncWait(
        bcos::ledger::getBlockHash(backend, blockNumber, bcos::ledger::fromStorage));
    if (strictMissingHash)
    {
        if (!hashOpt)
        {
            throw std::runtime_error("Missing canonical block hash row for in-window ancestor");
        }
        auto const reverseNumber = task::tbb::syncWait(
            bcos::ledger::getBlockNumber(backend, *hashOpt, bcos::ledger::fromStorage));
        if (!reverseNumber || *reverseNumber != blockNumber)
        {
            throw std::runtime_error("Inconsistent block hash reverse mapping for ancestor");
        }
    }
    evmc::bytes32 result{};
    if (hashOpt.has_value())
    {
        auto const& hash = *hashOpt;
        std::copy_n(hash.data(), std::min<size_t>(hash.size(), sizeof(evmc_bytes32)), result.bytes);
    }
    return result;
}
}  // namespace bcos::executor_v1::eth
