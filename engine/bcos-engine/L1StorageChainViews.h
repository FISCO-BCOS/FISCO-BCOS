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

#include "OpCanonicalReaderImpl.h"
#include <bcos-framework/dispatcher/SchedulerInterface.h>
#include <bcos-framework/protocol/BlockFactory.h>
#include <bcos-ledger/LedgerMethods.h>
#include <optional>
#include <utility>

namespace bcos::engine
{
/// Adapter exposing an L1 MultiLayerStorage through the delegate interface consumed by
/// OpCanonicalReaderImpl. Forkchoice remains with the engine; this class only resolves views
/// and ledger rows on the selected chain.
template <class GlobalStateStorage>
class L1StorageChainViews
{
public:
    using ViewType = typename GlobalStateStorage::ViewType;

    struct WindowBlockView
    {
        protocol::BlockNumber number;
        ViewType view;

        ViewType& ledgerAt(protocol::BlockNumber) { return view; }
    };

    struct HeadView
    {
        protocol::BlockNumber number;
        bcos::crypto::HashType hash;
        ViewType view;
        protocol::BlockNumber finalizedNumber;
    };

    L1StorageChainViews(GlobalStateStorage& storage, protocol::BlockFactory::Ptr blockFactory)
      : m_storage(storage), m_blockFactory(std::move(blockFactory))
    {}

    task::Task<std::pair<protocol::BlockNumber, bcos::crypto::HashType>> finalizedTip()
    {
        auto const hash = m_storage.finalizedTip();
        auto view = m_storage.finalizedView();
        auto const current = co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
        if (hash != bcos::crypto::HashType{})
        {
            auto const number = co_await ledger::getBlockNumber(view, hash, ledger::fromStorage);
            if (number)
            {
                co_return std::pair{*number, hash};
            }
        }
        co_return std::pair{current, hash};
    }

    std::optional<scheduler::SchedulerInterface::UnfinalizedBlock> unfinalizedBlock(
        bcos::crypto::HashType const& blockHash) const
    {
        if (!m_storage.contains(blockHash) || m_storage.finalizedTip() == blockHash)
        {
            return std::nullopt;
        }
        auto view = m_storage.viewAt(blockHash);
        if (!view)
        {
            return std::nullopt;
        }
        auto number = task::syncWait(ledger::getBlockNumber(*view, blockHash, ledger::fromStorage));
        if (!number)
        {
            return std::nullopt;
        }
        auto block =
            task::syncWait(ledger::getBlockData(*view, *number, ledger::HEADER, *m_blockFactory));
        return scheduler::SchedulerInterface::UnfinalizedBlock{.number = *number,
            .hash = blockHash,
            .parentHash = block->blockHeader()->parentInfo().blockHash,
            .header = block->blockHeader()};
    }

    task::Task<std::optional<WindowBlockView>> windowBlockView(bcos::crypto::HashType blockHash)
    {
        auto view = m_storage.viewAt(blockHash);
        if (!view)
        {
            co_return std::nullopt;
        }
        auto const number = co_await ledger::getBlockNumber(*view, blockHash, ledger::fromStorage);
        if (!number)
        {
            co_return std::nullopt;
        }
        co_return WindowBlockView{*number, std::move(*view)};
    }

    task::Task<
        std::optional<std::pair<protocol::BlockNumber, typename GlobalStateStorage::LayerPtr>>>
    windowBlockLedger(bcos::crypto::HashType blockHash)
    {
        auto view = m_storage.viewAt(blockHash);
        if (!view)
        {
            co_return std::nullopt;
        }
        auto const number = co_await ledger::getBlockNumber(*view, blockHash, ledger::fromStorage);
        if (!number)
        {
            co_return std::nullopt;
        }
        auto layers = m_storage.layersAt(blockHash);
        if (!layers || layers->empty() || !layers->back())
        {
            co_return std::nullopt;
        }
        co_return std::pair{*number, std::move(layers->back())};
    }

    task::Task<HeadView> headViewWithRef(
        std::optional<bcos::crypto::HashType> tracked = std::nullopt)
    {
        auto finalizedView = m_storage.finalizedView();
        auto const finalizedNumber =
            co_await ledger::getCurrentBlockNumber(finalizedView, ledger::fromStorage);
        if (tracked)
        {
            if (auto view = m_storage.viewAt(*tracked))
            {
                auto const number =
                    co_await ledger::getBlockNumber(*view, *tracked, ledger::fromStorage);
                if (number)
                {
                    co_return HeadView{*number, *tracked, std::move(*view), finalizedNumber};
                }
            }
        }
        co_return HeadView{
            finalizedNumber, m_storage.finalizedTip(), m_storage.finalizedView(), finalizedNumber};
    }

    task::Task<std::optional<bcos::crypto::HashType>> hashAtHeightOnChain(
        bcos::crypto::HashType tipHash, protocol::BlockNumber number)
    {
        auto view = m_storage.viewAt(tipHash);
        if (!view)
        {
            co_return std::nullopt;
        }
        auto const tipNumber = co_await ledger::getBlockNumber(*view, tipHash, ledger::fromStorage);
        if (!tipNumber || number > *tipNumber)
        {
            co_return std::nullopt;
        }
        co_return co_await ledger::getBlockHash(*view, number, ledger::fromStorage);
    }

    task::Task<std::optional<ViewType>> mptViewAt(bcos::crypto::HashType blockHash)
    {
        if (auto view = m_storage.viewAt(blockHash))
        {
            co_return view;
        }
        auto committed = m_storage.finalizedView();
        auto const number =
            co_await ledger::getBlockNumber(committed, blockHash, ledger::fromStorage);
        if (!number)
        {
            co_return std::nullopt;
        }
        auto canonical = co_await ledger::getBlockHash(committed, *number, ledger::fromStorage);
        co_return (canonical && *canonical == blockHash) ? std::optional(std::move(committed)) :
                                                           std::nullopt;
    }

    task::Task<std::optional<ViewType>> viewAt(bcos::crypto::HashType const& blockHash)
    {
        co_return m_storage.viewAt(blockHash);
    }

private:
    GlobalStateStorage& m_storage;
    protocol::BlockFactory::Ptr m_blockFactory;
};

template <class EngineServiceT, class GlobalStateStorage>
using L1CanonicalReaderImpl =
    OpCanonicalReaderImpl<EngineServiceT, L1StorageChainViews<GlobalStateStorage>>;
}  // namespace bcos::engine
