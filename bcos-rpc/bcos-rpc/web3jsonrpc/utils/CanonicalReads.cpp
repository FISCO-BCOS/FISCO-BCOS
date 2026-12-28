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
 *
 * @file CanonicalReads.cpp
 */
#include "CanonicalReads.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-ledger/LedgerMethods.h"
#include <bcos-utilities/Error.h>
#include <boost/throw_exception.hpp>

using namespace bcos;
using namespace bcos::rpc;

namespace
{
// Ledger reads use StateKeyView. The type-erased batch read owns its keys.
struct BlockSnapshotStorage
{
    using Value = executor_v1::StateValue;
    NodeService::StateStorage& storage;

    auto readOne(executor_v1::StateKeyView key) { return storage2::readOne(storage, key); }

    auto readSome(std::ranges::input_range auto keys)
    {
        return storage2::readSome(storage, std::move(keys) | std::views::transform([](auto key) {
            return executor_v1::StateKey(key);
        }));
    }
};

[[noreturn]] void throwNotOnCanonicalChain(protocol::BlockNumber blockNumber)
{
    BOOST_THROW_EXCEPTION(BCOS_ERROR(bcos::ledger::LedgerError::GetStorageError,
        "block " + std::to_string(blockNumber) + " is not on the canonical chain"));
}
}  // namespace

task::Task<protocol::BlockNumber> bcos::rpc::canonicalLatestNumber(NodeService& nodeService)
{
    if (auto const& reader = nodeService.opCanonicalReader())
    {
        co_return (co_await reader->head()).number;
    }
    co_return co_await ledger::getCurrentBlockNumber(*nodeService.ledger());
}

task::Task<protocol::Block::Ptr> bcos::rpc::blockInView(
    engine::OpCanonicalReader::HeadReadView const& view, protocol::BlockNumber blockNumber,
    int32_t blockFlag)
{
    if (blockNumber > view.head)
    {
        throwNotOnCanonicalChain(blockNumber);
    }
    return view.window->block(blockNumber, blockFlag);
}

task::Task<protocol::Block::Ptr> bcos::rpc::blockInView(NodeService::StateStorage& snapshot,
    protocol::BlockNumber blockNumber, int32_t blockFlag, protocol::BlockFactory& blockFactory)
{
    BlockSnapshotStorage storage{snapshot};
    co_return co_await ledger::getBlockData(storage, blockNumber, blockFlag, blockFactory);
}

task::Task<protocol::Block::Ptr> bcos::rpc::canonicalBlockByNumber(
    NodeService& nodeService, protocol::BlockNumber blockNumber, int32_t blockFlag)
{
    if (auto const& reader = nodeService.opCanonicalReader())
    {
        auto view = co_await reader->captureHeadView();
        co_return co_await blockInView(view, blockNumber, blockFlag);
    }
    co_return co_await ledger::getBlockData(*nodeService.ledger(), blockNumber, blockFlag);
}

task::Task<protocol::Block::Ptr> bcos::rpc::canonicalBlockByHash(
    NodeService& nodeService, crypto::HashType const& blockHash, int32_t blockFlag)
{
    if (auto const& reader = nodeService.opCanonicalReader())
    {
        if (reader->unfinalizedNumberOf(blockHash))
        {
            if (auto block = co_await reader->unfinalizedBlock(blockHash, blockFlag))
            {
                co_return block;
            }
            // Finalized (or pruned) between the two lookups: fall through to the ledger.
        }
    }
    auto const number = co_await ledger::getBlockNumber(*nodeService.ledger(), blockHash);
    if (number < 0)
    {
        BOOST_THROW_EXCEPTION(BCOS_ERROR(bcos::ledger::LedgerError::GetStorageError,
            "Invalid block number for hash " + blockHash.hexPrefixed()));
    }
    co_return co_await ledger::getBlockData(*nodeService.ledger(), number, blockFlag);
}
