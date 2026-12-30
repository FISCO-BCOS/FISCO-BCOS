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

#include "bcos-framework/protocol/BlockFactory.h"
#include "bcos-framework/storage2/Storage.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-rlp-protocol/EthBlockHeader.h"
#include "bcos-task/TBBWait.h"
#include "bcos-transaction-scheduler/StorageChainViews.h"
#include <evmc/evmc.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <evmc/evmc.hpp>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace bcos::scheduler_v1
{
template <class Backend>
class BranchBlockHashLookup
{
public:
    BranchBlockHashLookup(Backend& backend, protocol::BlockFactory& blockFactory,
        crypto::HashType parentHash, protocol::EthBlockHeaderData const& parentHeader)
      : m_backend(backend), m_blockFactory(blockFactory), m_parentHeader(parentHeader)
    {
        m_ancestors.emplace(parentHeader.number, parentHash);
        m_oldest = {parentHeader.number, parentHash};
        if (parentHeader.number > 0)
        {
            m_oldest = {parentHeader.number - 1, parentHeader.parentInfo.blockHash};
            m_ancestors.emplace(m_oldest.number, m_oldest.hash);
        }
    }

    evmc::bytes32 operator()(int64_t blockNumber, int64_t currentHeight)
    {
        constexpr int64_t kMaxBlockHashLookback = 256;
        if (blockNumber < 0 || currentHeight < 0 || blockNumber >= currentHeight ||
            currentHeight - blockNumber > kMaxBlockHashLookback)
        {
            return {};
        }
        if (currentHeight - 1 != m_parentHeader.number)
        {
            throw std::runtime_error("BLOCKHASH anchor does not match the executing block");
        }
        if (m_indexValidated.contains(blockNumber))
        {
            return toEvmcHash(m_ancestors.at(blockNumber));
        }

        auto hash = resolve(blockNumber);
        auto canonical =
            task::tbb::syncWait(ledger::getBlockHash(m_backend, blockNumber, ledger::fromStorage));
        if (!canonical || *canonical != hash)
        {
            throw std::runtime_error("Ancestor hash contradicts the executing header chain");
        }
        auto reverse =
            task::tbb::syncWait(ledger::getBlockNumber(m_backend, hash, ledger::fromStorage));
        if (!reverse || *reverse != blockNumber)
        {
            throw std::runtime_error("Ancestor reverse mapping contradicts the header chain");
        }
        m_indexValidated.insert(blockNumber);
        return toEvmcHash(hash);
    }

private:
    crypto::HashType resolve(int64_t blockNumber)
    {
        if (auto it = m_ancestors.find(blockNumber); it != m_ancestors.end())
        {
            return it->second;
        }

        while (blockNumber < m_oldest.number)
        {
            auto header = task::tbb::syncWait(
                readCanonicalHeader(m_backend, m_blockFactory, m_oldest.number, m_oldest.hash));
            if (!header)
            {
                throw std::runtime_error("Stored header contradicts the executing header chain");
            }
            m_oldest = {m_oldest.number - 1, header->parentInfo().blockHash};
            m_ancestors.emplace(m_oldest.number, m_oldest.hash);
        }
        if (auto it = m_ancestors.find(blockNumber); it != m_ancestors.end())
        {
            return it->second;
        }
        throw std::runtime_error("Requested ancestor is outside the executing header chain");
    }

    static evmc::bytes32 toEvmcHash(crypto::HashType const& hash)
    {
        evmc::bytes32 result{};
        std::copy_n(hash.data(), std::min<size_t>(hash.size(), sizeof(evmc_bytes32)), result.bytes);
        return result;
    }

    struct AncestorLink
    {
        protocol::BlockNumber number;
        crypto::HashType hash;
    };

    Backend& m_backend;
    protocol::BlockFactory& m_blockFactory;
    protocol::EthBlockHeaderData const& m_parentHeader;
    std::unordered_map<int64_t, crypto::HashType> m_ancestors;
    std::unordered_set<int64_t> m_indexValidated;
    AncestorLink m_oldest;
};
}  // namespace bcos::scheduler_v1
