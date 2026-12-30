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
#include <evmc/evmc.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <evmc/evmc.hpp>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace bcos::scheduler_v1
{
template <class Backend>
class BranchBlockHashLookup
{
public:
    BranchBlockHashLookup(Backend& backend, protocol::BlockFactory& blockFactory,
        crypto::HashType parentHash, protocol::EthBlockHeaderData const& parentHeader)
      : m_backend(backend),
        m_blockFactory(blockFactory),
        m_parentHash(parentHash),
        m_parentHeader(parentHeader)
    {}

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
        if (auto it = m_cache.find(blockNumber); it != m_cache.end())
        {
            return toEvmcHash(it->second);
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
        m_cache.emplace(blockNumber, hash);
        return toEvmcHash(hash);
    }

private:
    crypto::HashType resolve(int64_t blockNumber)
    {
        if (blockNumber == m_parentHeader.number)
        {
            return m_parentHash;
        }

        auto cursorNumber = m_parentHeader.number;
        auto cursorHash = m_parentHash;
        while (blockNumber < cursorNumber)
        {
            if (blockNumber == cursorNumber - 1)
            {
                if (cursorNumber == m_parentHeader.number)
                {
                    return m_parentHeader.parentInfo.blockHash;
                }
                return readHeader(cursorNumber, cursorHash)->parentInfo().blockHash;
            }
            auto header = readHeader(cursorNumber, cursorHash);
            cursorHash = header->parentInfo().blockHash;
            --cursorNumber;
        }
        throw std::runtime_error("Requested ancestor is outside the executing header chain");
    }

    protocol::BlockHeader::Ptr readHeader(
        protocol::BlockNumber number, crypto::HashType const& expectedHash)
    {
        auto entry = task::tbb::syncWait(storage2::readOne(m_backend,
            executor_v1::StateKeyView{ledger::SYS_NUMBER_2_BLOCK_HEADER, std::to_string(number)}));
        if (!entry)
        {
            throw std::runtime_error("Missing header for in-window ancestor");
        }
        auto field = entry->get();
        auto header = m_blockFactory.blockHeaderFactory()->createBlockHeader(
            bcos::bytesConstRef(reinterpret_cast<bcos::byte const*>(field.data()), field.size()));
        if (header->number() != number ||
            protocol::EthBlockHeader::computeHash(*header) != expectedHash)
        {
            throw std::runtime_error("Stored header contradicts the executing header chain");
        }
        return header;
    }

    static evmc::bytes32 toEvmcHash(crypto::HashType const& hash)
    {
        evmc::bytes32 result{};
        std::copy_n(hash.data(), std::min<size_t>(hash.size(), sizeof(evmc_bytes32)), result.bytes);
        return result;
    }

    Backend& m_backend;
    protocol::BlockFactory& m_blockFactory;
    crypto::HashType m_parentHash;
    protocol::EthBlockHeaderData const& m_parentHeader;
    std::unordered_map<int64_t, crypto::HashType> m_cache;
};
}  // namespace bcos::scheduler_v1
