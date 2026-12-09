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
 * @file PeersRouterTable.cpp
 * @author: octopus
 * @date 2021-12-29
 */
#include "PeersRouterTable.h"
#include "bcos-utilities/BoostLog.h"
#include <boost/exception/diagnostic_information.hpp>
#include <exception>

using namespace bcos;
using namespace bcos::protocol;
using namespace bcos::gateway;
using namespace bcos::crypto;

void PeersRouterTable::getGroupNodeInfoList(
    GroupNodeInfo::Ptr _groupInfo, const std::string& _groupID) const
{
    ReadGuard lock(x_groupNodeList);
    if (auto groupNodeIt = m_groupNodeList.find(_groupID); groupNodeIt != m_groupNodeList.end())
    {
        for (auto const& it : groupNodeIt->second)
        {
            auto nodeID = it.first;
            _groupInfo->appendNodeID(nodeID);
            if (auto nodeIt = m_nodeProtocolInfo.find(nodeID); nodeIt != m_nodeProtocolInfo.end())
            {
                _groupInfo->appendProtocol(nodeIt->second);
            }
        }
    }
}

std::set<P2pID> PeersRouterTable::queryP2pIDs(
    const std::string& _groupID, const std::string& _nodeID) const
{
    ReadGuard l(x_groupNodeList);
    auto it = m_groupNodeList.find(_groupID);
    if (it == m_groupNodeList.end())
    {
        return {};
    }
    auto it2 = it->second.find(_nodeID);
    if (it2 == it->second.end())
    {
        return {};
    }
    return it2->second;
}

std::set<P2pID> PeersRouterTable::queryP2pIDsByGroupID(const std::string& _groupID) const
{
    std::set<P2pID> p2pNodeIDList;
    ReadGuard l(x_groupNodeList);
    if (!m_groupNodeList.count(_groupID))
    {
        return p2pNodeIDList;
    }
    for (const auto& it : m_groupNodeList.at(_groupID))
    {
        p2pNodeIDList.insert(it.second.begin(), it.second.end());
    }
    return p2pNodeIDList;
}

void PeersRouterTable::updatePeerStatus(
    P2pID const& _p2pID, GatewayNodeStatus::Ptr _gatewayNodeStatus)
{
    auto const& nodeList = _gatewayNodeStatus->groupNodeInfos();
    ROUTER_LOG(INFO) << LOG_DESC("updatePeerStatus")
                     << LOG_KV("gatewayUUID", _gatewayNodeStatus->uuid())
                     << LOG_KV("nodeList", nodeList.size());
    WriteGuard lock(x_peersStatus);

    const auto& uuid = _gatewayNodeStatus->uuid();
    auto previous = m_peersStatus.find(_p2pID);
    const bool sameGateway = previous != m_peersStatus.end() && previous->second->uuid() == uuid;

    auto gateway = m_gatewayInfos.find(uuid);
    if (gateway == m_gatewayInfos.end())
    {
        auto status = m_gatewayStatusFactory->createGatewayInfo(uuid);
        gateway = m_gatewayInfos.emplace(uuid, GatewayInfo{std::move(status)}).first;
    }
    if (sameGateway)
    {
        // A new snapshot also withdraws groups that the peer no longer advertises.
        gateway->second.status->removeP2PNode(_p2pID);
    }
    try
    {
        gateway->second.status->update(_p2pID, _gatewayNodeStatus);
        removeP2PIDFromGroupNodeList(_p2pID);
        batchInsertNodeList(_p2pID, nodeList);
        if (previous == m_peersStatus.end())
        {
            m_peersStatus.emplace(_p2pID, std::move(_gatewayNodeStatus));
        }
    }
    catch (...)
    {
        if (!sameGateway)
        {
            gateway->second.status->removeP2PNode(_p2pID);
            if (gateway->second.peerCount == 0)
            {
                m_gatewayInfos.erase(gateway);
            }
        }
        throw;
    }
    if (previous != m_peersStatus.end())
    {
        if (!sameGateway)
        {
            removePeerFromGateway(_p2pID, previous->second->uuid());
        }
        previous->second = std::move(_gatewayNodeStatus);
    }
    if (!sameGateway)
    {
        ++gateway->second.peerCount;
    }
}

void PeersRouterTable::batchInsertNodeList(
    P2pID const& _p2pNodeID, std::vector<GroupNodeInfo::Ptr> const& _nodeList)
{
    WriteGuard l(x_groupNodeList);
    for (auto const& it : _nodeList)
    {
        auto groupID = it->groupID();
        auto const& nodeIDList = it->nodeIDList();
        int64_t i = 0;
        for (auto const& nodeID : nodeIDList)
        {
            // Capture the map iterators so the reverse index can alias the stable key strings owned
            // by these nodes (try_emplace leaves an existing entry untouched, inserts otherwise).
            auto groupIt = m_groupNodeList.try_emplace(groupID).first;
            auto nodeIt = groupIt->second.try_emplace(nodeID).first;
            nodeIt->second.insert(_p2pNodeID);
            // FIB-186 (vector D): mirror the insert into the reverse index so the matching removal
            // is O(K) instead of a full-map scan. Store pointers to the key strings (not copies);
            // see the lifetime invariant on m_p2pID2GroupNodes. std::set dedups repeated pairs.
            m_p2pID2GroupNodes[_p2pNodeID].emplace(&groupIt->first, &nodeIt->first);
            if (it->protocol(i))
            {
                m_nodeProtocolInfo[nodeID] = it->protocol(i);
            }
            i++;
        }
        ROUTER_LOG(INFO) << LOG_DESC("batchInsertNodeList") << LOG_KV("group", it->groupID())
                         << LOG_KV("nodeIDs", it->nodeIDList().size())
                         << LOG_KV("protocols", it->nodeProtocolList().size());
    }
}

void PeersRouterTable::removeP2PID(const P2pID& _p2pID)
{
    ROUTER_LOG(INFO) << LOG_DESC("PeersRouterTable: removeP2PID")
                     << LOG_KV("p2pID", printShortP2pID(_p2pID));
    WriteGuard lock(x_peersStatus);
    removeP2PIDFromGroupNodeList(_p2pID);
    if (auto peer = m_peersStatus.find(_p2pID); peer != m_peersStatus.end())
    {
        removePeerFromGateway(_p2pID, peer->second->uuid());
        m_peersStatus.erase(peer);
    }
}

void PeersRouterTable::removeP2PIDFromGroupNodeList(const P2pID& _p2pID)
{
    WriteGuard l(x_groupNodeList);
    // FIB-186 (vector D): remove only the entries this p2pID actually holds, looked up via the
    // reverse index, instead of scanning the whole forward map. This bounds the WriteLock hold time
    // to O(K) (K = entries the peer holds), so a persistent bulk-disconnect on the teardown thread
    // cannot stall queryP2pIDs (the ReadLock on the unicast routing hot path). Pruning of emptied
    // node/group entries stays identical to the old full scan: only a set that contained _p2pID can
    // shrink, so a set the peer never joined is never visited and never pruned.
    auto revIt = m_p2pID2GroupNodes.find(_p2pID);
    if (revIt == m_p2pID2GroupNodes.end())
    {
        return;
    }
    for (auto const& [groupIDPtr, nodeIDPtr] : revIt->second)
    {
        auto groupIt = m_groupNodeList.find(*groupIDPtr);
        if (groupIt == m_groupNodeList.end())
        {
            continue;
        }
        auto nodeIt = groupIt->second.find(*nodeIDPtr);
        if (nodeIt == groupIt->second.end())
        {
            continue;
        }
        nodeIt->second.erase(_p2pID);
        if (nodeIt->second.empty())
        {
            groupIt->second.erase(nodeIt);
            if (groupIt->second.empty())
            {
                m_groupNodeList.erase(groupIt);
            }
        }
    }
    m_p2pID2GroupNodes.erase(revIt);
}

PeersRouterTable::Group2NodeIDListType PeersRouterTable::peersNodeIDList(
    P2pID const& _p2pNodeID) const
{
    PeersRouterTable::Group2NodeIDListType nodeIDList;
    ReadGuard l(x_peersStatus);

    auto it = m_peersStatus.find(_p2pNodeID);
    if (it == m_peersStatus.end())
    {
        return nodeIDList;
    }
    auto const& groupNodeInfos = it->second->groupNodeInfos();
    for (auto const& it : groupNodeInfos)
    {
        auto const& groupNodeIDList = it->nodeIDList();
        auto const& nodeTypeList = it->nodeTypeList();
        for (size_t i = 0; i < groupNodeIDList.size(); ++i)
        {
            auto nodeID = groupNodeIDList[i];
            nodeIDList[it->groupID()][nodeID] = bcos::protocol::NodeType::NONE;
            if (nodeTypeList.size() > i)
            {
                auto nodeType = nodeTypeList[i];
                nodeIDList[it->groupID()][nodeID] = nodeType;
            }
        }
    }
    return nodeIDList;
}

std::set<P2pID> PeersRouterTable::getAllPeers() const
{
    std::set<P2pID> peers;
    ReadGuard l(x_peersStatus);
    for (auto const& peerInfo : m_peersStatus)
    {
        peers.insert(peerInfo.first);
    }
    return peers;
}

GatewayStatus::Ptr PeersRouterTable::gatewayInfo(std::string const& _uuid)
{
    ReadGuard lock(x_peersStatus);
    if (auto it = m_gatewayInfos.find(_uuid); it != m_gatewayInfos.end())
    {
        return it->second.status;
    }
    return nullptr;
}

void PeersRouterTable::removePeerFromGateway(P2pID const& _p2pID, std::string const& _uuid)
{
    auto gateway = m_gatewayInfos.find(_uuid);
    if (gateway != m_gatewayInfos.end())
    {
        gateway->second.status->removeP2PNode(_p2pID);
        if (--gateway->second.peerCount == 0)
        {
            m_gatewayInfos.erase(gateway);
        }
    }
}

std::vector<P2pID> PeersRouterTable::selectBroadcastPeers(
    uint16_t type, std::string_view group) const
{
    std::vector<P2pID> selectedPeers;
    ReadGuard lock(x_peersStatus);
    selectedPeers.reserve(m_gatewayInfos.size());
    for (const auto& [uuid, info] : m_gatewayInfos)
    {
        if (std::string peer; uuid != m_uuid && info.status->randomChooseP2PNode(peer, type, group))
        {
            selectedPeers.emplace_back(std::move(peer));
        }
    }
    return selectedPeers;
}

void PeersRouterTable::asyncBroadcastMsg(
    uint16_t type, std::string const& group, uint16_t moduleID, P2PMessage::Ptr message)
{
    auto peers = selectBroadcastPeers(type, group);
    for (const auto& peer : peers)
    {
        ROUTER_LOG(TRACE) << LOG_BADGE("PeersRouterTable") << LOG_DESC("asyncBroadcastMsg")
                          << LOG_KV("nodeType", type) << LOG_KV("moduleID", moduleID)
                          << LOG_KV("dst", printShortP2pID(peer));
        m_p2pInterface->asyncSendMessageByNodeID(peer, message, {});
    }
    ROUTER_LOG(TRACE) << LOG_BADGE("PeersRouterTable")
                      << LOG_DESC("asyncBroadcastMsg: randomChooseP2PNode")
                      << LOG_KV("nodeType", type) << LOG_KV("payloadSize", message->payload().size())
                      << LOG_KV("peersSize", peers.size());
}

bcos::task::Task<void> bcos::gateway::PeersRouterTable::broadcastMessage(uint16_t type,
    std::string_view group, uint16_t moduleID, const P2PMessage& message,
    ::ranges::any_view<bytesConstRef> payloads)
{
    auto selectedPeers = selectBroadcastPeers(type, group);

    ROUTER_LOG(TRACE) << LOG_BADGE("PeersRouterTable")
                      << LOG_DESC("broadcastMsg: randomChooseP2PNode") << LOG_KV("nodeType", type)
                      << LOG_KV("moduleID", moduleID) << LOG_KV("peersSize", selectedPeers.size());
    for (auto const& peer : selectedPeers)
    {
        if (c_fileLogLevel <= TRACE) [[unlikely]]
        {
            ROUTER_LOG(TRACE) << LOG_BADGE("PeersRouterTable") << LOG_DESC("asyncBroadcastMsg")
                              << LOG_KV("nodeType", type) << LOG_KV("moduleID", moduleID)
                              << LOG_KV("dst", printShortP2pID(peer));
        }
        auto forkMessage = message;
        try
        {
            co_await m_p2pInterface->sendMessageByNodeID(peer, forkMessage, payloads);
        }
        catch (const std::exception& e)
        {
            ROUTER_LOG(WARNING) << "send message to nodeid: " << peer << " failed, "
                                << boost::diagnostic_information(e);
        }
    }
}
