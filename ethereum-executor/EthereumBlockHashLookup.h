#pragma once

#include "bcos-ledger/LedgerMethods.h"
#include "bcos-task/TBBWait.h"
#include <evmc/evmc.h>
#include <algorithm>
#include <cstddef>
#include <evmc/evmc.hpp>

namespace bcos::executor_v1::eth
{
/// Resolve a block hash visible to the executing view. The view may be a committed backend or
/// a candidate-chain view; binding the provider to the selected parent keeps BLOCKHASH on the
/// same branch as account-state reads.
template <class Backend>
evmc::bytes32 ethBlockHashLookupFromStorage(
    Backend& backend, int64_t blockNumber, int64_t currentHeight)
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
    evmc::bytes32 result{};
    if (hashOpt.has_value())
    {
        auto const& hash = *hashOpt;
        std::copy_n(hash.data(), std::min<size_t>(hash.size(), sizeof(evmc_bytes32)), result.bytes);
    }
    return result;
}
}  // namespace bcos::executor_v1::eth
