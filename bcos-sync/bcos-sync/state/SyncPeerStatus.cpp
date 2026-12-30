/**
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
 * @brief matain the sync status
 * @file SyncPeerStatus.cpp
 * @author: jimmyshi
 * @date 2021-05-24
 */
#include "SyncPeerStatus.h"

using namespace bcos;
using namespace bcos::sync;
using namespace bcos::crypto;
using namespace bcos::protocol;

PeerStatus::PeerStatus(BlockSyncConfig::Ptr _config, PublicPtr _nodeId, BlockNumber _number,
    HashType const& _hash, HashType const& _genesisHash)
  : m_nodeId(std::move(_nodeId)),
    m_number(_number),
    m_hash(_hash),
    m_genesisHash(_genesisHash),
    m_downloadRequests(std::make_shared<DownloadRequestQueue>(_config, m_nodeId))
{}

PeerStatus::PeerStatus(BlockSyncConfig::Ptr _config, PublicPtr _nodeId)
  : PeerStatus(std::move(_config), std::move(_nodeId), 0, HashType(), HashType())
{}

PeerStatus::PeerStatus(
    BlockSyncConfig::Ptr _config, PublicPtr _nodeId, BlockSyncStatusInterface::ConstPtr _status)
  : PeerStatus(std::move(_config), std::move(_nodeId), _status->number(), _status->hash(),
        _status->genesisHash())
{}

bool PeerStatus::update(BlockSyncStatusInterface::ConstPtr _status)
{
    std::lock_guard<std::mutex> lock(x_mutex);
    // Allow block number decrease within a reasonable reorg window to handle
    // legitimate reorganizations, but reject large backward jumps
    constexpr bcos::protocol::BlockNumber c_reorgWindow = 10;
    if (m_number > _status->number() + c_reorgWindow)
    {
        return false;
    }
    if (m_hash == _status->hash() && _status->number() == m_number &&
        m_archivedNumber == _status->archivedBlockNumber())
    {
        return false;
    }
    if (m_genesisHash != HashType() && _status->genesisHash() != m_genesisHash)
    {
        BLKSYNC_LOG(WARNING) << LOG_BADGE("Status")
                             << LOG_DESC(
                                    "Receive invalid status packet with different genesis hash")
                             << LOG_KV("peer", m_nodeId->shortHex())
                             << LOG_KV("genesisHash", _status->genesisHash().abridged())
                             << LOG_KV("storedGenesisHash", m_genesisHash.abridged());
        return false;
    }
    m_number = _status->number();
    m_archivedNumber = _status->archivedBlockNumber();
    m_hash = _status->hash();
    if (m_genesisHash == HashType())
    {
        m_genesisHash = _status->genesisHash();
    }
    BLKSYNC_LOG(DEBUG) << LOG_DESC("updatePeerStatus") << LOG_KV("peer", m_nodeId->shortHex())
                       << LOG_KV("number", _status->number())
                       << LOG_KV("hash", _status->hash().abridged())
                       << LOG_KV("genesisHash", _status->genesisHash().abridged());
    return true;
}

PeerStatus::Ptr SyncPeerStatus::peerStatus(bcos::crypto::PublicPtr const& _peer) const
{
    std::shared_lock lock(x_peersStatus);
    if (auto it = m_peersStatus.find(_peer); it != m_peersStatus.end())
    {
        return it->second;
    }
    return nullptr;
}

PeerStatus::Ptr SyncPeerStatus::insertEmptyPeer(PublicPtr _peer)
{
    // create and insert the new peer status
    std::unique_lock lock(x_peersStatus);
    auto peerStatus = std::make_shared<PeerStatus>(m_config, _peer);
    m_peersStatus.emplace(_peer, peerStatus);
    return peerStatus;
}

bool SyncPeerStatus::updatePeerStatus(
    PublicPtr _peer, BlockSyncStatusInterface::ConstPtr _peerStatus)
{
    // check the status
    if (_peerStatus->genesisHash() != m_config->genesisHash())
    {
        BLKSYNC_LOG(WARNING) << LOG_BADGE("updatePeerStatus")
                             << LOG_DESC(
                                    "Receive invalid status packet with different genesis hash")
                             << LOG_KV("peer", _peer->shortHex())
                             << LOG_KV("genesisHash", _peerStatus->genesisHash().abridged())
                             << LOG_KV("expectedGenesisHash", m_config->genesisHash().abridged());
        return false;
    }

    const auto currentHighest = m_config->knownHighestNumber();
    const auto peerNumber = _peerStatus->number();
    if (peerNumber < 0 || peerNumber > currentHighest + PeerStatus::MAX_REASONABLE_BLOCK_NUMBER)
    {
        BLKSYNC_LOG(WARNING) << LOG_DESC("updatePeerStatus: reject unreasonable block number")
                             << LOG_KV("peer", _peer->shortHex())
                             << LOG_KV("peerNumber", peerNumber)
                             << LOG_KV("maxReasonable",
                                    currentHighest + PeerStatus::MAX_REASONABLE_BLOCK_NUMBER);
        return false;
    }

    // Keep membership and target publication in the same critical section so a
    // disconnected peer cannot publish its old height after removal.
    std::unique_lock lock(x_peersStatus);
    auto it = m_peersStatus.find(_peer);
    if (it == m_peersStatus.end())
    {
        m_peersStatus.emplace(_peer, std::make_shared<PeerStatus>(m_config, _peer, _peerStatus));
        BLKSYNC_LOG(DEBUG) << LOG_DESC("updatePeerStatus: new peer")
                           << LOG_KV("peer", _peer->shortHex()) << LOG_KV("number", peerNumber)
                           << LOG_KV("hash", _peerStatus->hash().abridged())
                           << LOG_KV("genesisHash", _peerStatus->genesisHash().abridged())
                           << LOG_KV("node", m_config->nodeID()->shortHex());
    }
    else
    {
        auto const previous = it->second->number();
        if (!it->second->update(_peerStatus))
        {
            return true;
        }
        if (peerNumber < previous && previous == m_config->knownHighestNumber())
        {
            refreshKnownMaxBlockInfoLocked();
            return true;
        }
    }
    updateKnownMaxBlockInfo(_peerStatus);
    return true;
}

void SyncPeerStatus::updateKnownMaxBlockInfo(BlockSyncStatusInterface::ConstPtr const& _peerStatus)
{
    if (_peerStatus->genesisHash() != m_config->genesisHash())
    {
        return;
    }
    const auto currentHighest = m_config->knownHighestNumber();
    const auto peerNumber = _peerStatus->number();
    if (peerNumber < 0 || peerNumber > currentHighest + PeerStatus::MAX_REASONABLE_BLOCK_NUMBER)
    {
        BLKSYNC_LOG(WARNING) << LOG_DESC(
                                    "updateKnownMaxBlockInfo: reject unreasonable block number")
                             << LOG_KV("peerNumber", peerNumber)
                             << LOG_KV("maxReasonable",
                                    currentHighest + PeerStatus::MAX_REASONABLE_BLOCK_NUMBER);
        return;
    }
    m_config->updateKnownHighestBlock(peerNumber, _peerStatus->hash());
}

void SyncPeerStatus::refreshKnownMaxBlockInfoLocked()
{
    BlockNumber number = 0;
    HashType hash;
    for (auto const& [_, peer] : m_peersStatus)
    {
        auto const candidate = peer->number();
        if (candidate > number)
        {
            number = candidate;
            hash = peer->hash();
        }
    }
    m_config->refreshKnownHighestBlock(number, hash);
}

void SyncPeerStatus::deletePeer(PublicPtr _peer)
{
    std::unique_lock lock(x_peersStatus);
    auto const it = m_peersStatus.find(_peer);
    if (it == m_peersStatus.end())
    {
        return;
    }
    auto const number = it->second->number();
    m_peersStatus.erase(it);
    if (number > m_config->blockNumber() && number == m_config->knownHighestNumber())
    {
        refreshKnownMaxBlockInfoLocked();
    }
}

void SyncPeerStatus::foreachPeerRandom(std::function<bool(PeerStatus::Ptr)> const& _f) const
{
    std::vector<PeerStatus::Ptr> peersStatusList{};
    std::shared_lock lock(x_peersStatus);
    if (m_peersStatus.empty())
    {
        return;
    }
    peersStatusList.reserve(m_peersStatus.size());

    // Get nodeid list
    for (const auto& [_, peer] : m_peersStatus)
    {
        peersStatusList.emplace_back(peer);
    }
    lock.unlock();

    if (peersStatusList.empty()) [[unlikely]]
    {
        return;
    }

    // Random nodeid list
    for (size_t i = peersStatusList.size() - 1; i > 0; --i)
    {
        size_t select = rand() % (i + 1);
        std::swap(peersStatusList[i], peersStatusList[select]);
    }
    // access _f() according to the random list
    for (auto const& peerStatus : peersStatusList)
    {
        // check again in case peer status changed during the loop;
        // compare object identity (not just key existence) to detect stale snapshots
        // from peer disconnect+reconnect
        auto current = this->peerStatus(peerStatus->nodeId());
        if (!peerStatus || current.get() != peerStatus.get())
        {
            continue;
        }
        if (!_f(peerStatus))
        {
            break;
        }
    }
}

void SyncPeerStatus::foreachPeer(std::function<bool(PeerStatus::Ptr)> const& _f) const
{
    // FIB-171: do not hold x_peersStatus while invoking the external callback.
    // A slow callback would stall add/delete; a reentrant callback that needs
    // x_peersStatus exclusively (deletePeer / updatePeerStatus) deadlocks
    // because std::shared_mutex is non-reentrant. Snapshot the peer list under
    // the lock, release the lock, then iterate the snapshot lock-free. Same
    // pattern is already used by foreachPeerRandom().
    std::vector<PeerStatus::Ptr> peersStatusList{};
    {
        std::shared_lock lock(x_peersStatus);
        peersStatusList.reserve(m_peersStatus.size());
        for (const auto& [_, peerStatus] : m_peersStatus)
        {
            if (peerStatus)
            {
                peersStatusList.emplace_back(peerStatus);
            }
        }
    }
    for (auto const& peerStatus : peersStatusList)
    {
        auto current = this->peerStatus(peerStatus->nodeId());
        if (!current || current.get() != peerStatus.get())
            continue;
        if (!_f(peerStatus))
        {
            break;
        }
    }
}

std::shared_ptr<NodeIDs> SyncPeerStatus::peers()
{
    auto nodeIds = std::make_shared<NodeIDs>();

    std::shared_lock lock(x_peersStatus);
    nodeIds->reserve(m_peersStatus.size());
    for (auto& peer : m_peersStatus)
    {
        nodeIds->emplace_back(peer.first);
    }
    return nodeIds;
}