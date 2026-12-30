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
 * @brief config for the block sync
 * @file BlockSyncConfig.cpp
 * @author: yujiechen
 * @date 2021-05-25
 */
#include "BlockSyncConfig.h"
#include "bcos-sync/utilities/Common.h"
#include <bcos-task/Wait.h>

using namespace bcos;
using namespace bcos::sync;
using namespace bcos::crypto;
using namespace bcos::protocol;
using namespace bcos::ledger;

void BlockSyncConfig::resetConfig(LedgerConfig::Ptr _ledgerConfig)
{
    if (_ledgerConfig->blockNumber() <= m_blockNumber && m_blockNumber > 0)
    {
        return;
    }
    // must resetConfig for the consensus module firstly for the following block check depends on
    // the consensus config
    m_consensus->asyncNotifyNewBlock(_ledgerConfig, [_ledgerConfig](Error::Ptr _error) {
        if (!_error)
        {
            return;
        }
        BLKSYNC_LOG(WARNING) << LOG_DESC("asyncNotifyNewBlock to consensus failed")
                             << LOG_KV("number", _ledgerConfig->blockNumber())
                             << LOG_KV("hash", _ledgerConfig->hash().abridged())
                             << LOG_KV("message", _error->errorCode())
                             << LOG_KV("msg", _error->errorMessage());
    });

    // Note: can't add lock before asyncNotifyNewBlock in case of deadlock
    Guard lock(m_mutex);
    if (_ledgerConfig->blockNumber() <= m_blockNumber && m_blockNumber > 0)
    {
        return;
    }
    resetBlockInfo(_ledgerConfig->blockNumber(), _ledgerConfig->hash());
    setConsensusNodeList(_ledgerConfig->consensusNodeList());
    setObserverList(_ledgerConfig->observerNodeList() + _ledgerConfig->candidateSealerNodeList());
    auto type = determineNodeType();
    if (type != m_nodeType)
    {
        m_nodeType = type;
    }
    if (m_nodeTypeChanged && m_masterNode && (m_notifiedNodeType != m_nodeType))
    {
        m_nodeTypeChanged(type);
        m_notifiedNodeType = m_nodeType;
    }
    BLKSYNC_LOG(INFO) << LOG_DESC("#### BlockSyncConfig resetConfig")
                      << LOG_KV("number", m_blockNumber)
                      << LOG_KV("consNodeSize", consensusNodeList().size())
                      << LOG_KV("observerNodeSize", observerNodeList().size())
                      << LOG_KV("type", m_nodeType);
}

void BlockSyncConfig::setGenesisHash(HashType const& _hash)
{
    m_genesisHash = _hash;
    WriteGuard lock(x_knownLatestStatus);
    if (m_knownLatestHash == HashType())
    {
        m_knownLatestHash = m_genesisHash;
    }
}

void BlockSyncConfig::setApplyingBlock(bcos::protocol::BlockNumber _number)
{
    auto desired = std::max(_number, m_executedBlock.load());
    auto current = m_applyingBlock.load();
    while (desired > current && !m_applyingBlock.compare_exchange_weak(current, desired))
    {
    }
}

void BlockSyncConfig::resetBlockInfo(BlockNumber _blockNumber, bcos::crypto::HashType const& _hash)
{
    {
        WriteGuard lock(x_hash);
        m_blockNumber = _blockNumber;
        m_hash = _hash;
    }
    m_nextBlock = m_blockNumber + 1;
    updateKnownHighestBlock(_blockNumber, _hash);
    if (_blockNumber > m_executedBlock)
    {
        m_executedBlock = _blockNumber;
    }
}

HashType BlockSyncConfig::hash() const
{
    ReadGuard lock(x_hash);
    return m_hash;
}

BlockNumber BlockSyncConfig::knownHighestNumber()
{
    ReadGuard lock(x_knownLatestStatus);
    return m_knownHighestNumber;
}

HashType BlockSyncConfig::knownLatestHash()
{
    ReadGuard lock(x_knownLatestStatus);
    return m_knownLatestHash;
}

std::pair<BlockNumber, HashType> BlockSyncConfig::knownHighestBlock() const
{
    ReadGuard lock(x_knownLatestStatus);
    return {m_knownHighestNumber, m_knownLatestHash};
}

void BlockSyncConfig::refreshKnownHighestBlock(BlockNumber _peerNumber, HashType const& _peerHash)
{
    ReadGuard localLock(x_hash);
    WriteGuard lock(x_knownLatestStatus);
    auto const localNumber = m_blockNumber.load();
    if (_peerNumber > localNumber)
    {
        m_knownHighestNumber = _peerNumber;
        m_knownLatestHash = _peerHash;
    }
    else
    {
        m_knownHighestNumber = localNumber;
        m_knownLatestHash = (localNumber == 0 && m_hash == HashType()) ? m_genesisHash : m_hash;
    }
}

void BlockSyncConfig::updateKnownHighestBlock(BlockNumber _number, HashType const& _hash)
{
    WriteGuard lock(x_knownLatestStatus);
    if (_number > m_knownHighestNumber)
    {
        m_knownHighestNumber = _number;
        m_knownLatestHash = _hash;
    }
}

void BlockSyncConfig::setMaxDownloadingBlockQueueSize(size_t _maxDownloadingBlockQueueSize)
{
    m_maxDownloadingBlockQueueSize = _maxDownloadingBlockQueueSize;
}

void BlockSyncConfig::setMaxDownloadRequestQueueSize(size_t _maxDownloadRequestQueueSize)
{
    m_maxDownloadRequestQueueSize = _maxDownloadRequestQueueSize;
}

void BlockSyncConfig::setExecutedBlock(BlockNumber _executedBlock)
{
    if (m_blockNumber <= _executedBlock)
    {
        m_executedBlock = _executedBlock;
        m_applyingBlock = _executedBlock;
        return;
    }
    m_executedBlock.store(m_blockNumber);
    m_applyingBlock.store(m_blockNumber);
}

bcos::protocol::NodeType BlockSyncConfig::determineNodeType()
{
    if (existNode(m_consensusNodeList, x_consensusNodeList, m_nodeId))
    {
        return bcos::protocol::NodeType::CONSENSUS_NODE;
    }
    if (existNode(m_observerNodeList, x_observerNodeList, m_nodeId))
    {
        return bcos::protocol::NodeType::OBSERVER_NODE;
    }
    return bcos::protocol::NodeType::FREE_NODE;
}

bool BlockSyncConfig::existNode(bcos::consensus::ConsensusNodeList const& _nodeList,
    SharedMutex& _lock, bcos::crypto::NodeIDPtr _nodeID)
{
    ReadGuard lock(_lock);
    for (auto const& it : _nodeList)
    {
        if (it.nodeID->data() == _nodeID->data())
        {
            return true;
        }
    }
    return false;
}

bcos::protocol::BlockNumber BlockSyncConfig::archiveBlockNumber() const
{
    protocol::BlockNumber archivedBlockNumber = 0;
    std::optional<bcos::storage::Entry> entry;
    try
    {
        entry = task::syncWait(m_ledger->getCurrentStateByKey(ledger::SYS_KEY_ARCHIVED_NUMBER));
    }
    catch (bcos::Error const&)
    {
        return archivedBlockNumber;
    }
    if (entry)
    {
        try
        {
            archivedBlockNumber = boost::lexical_cast<int64_t>(entry->get());
        }
        catch (boost::bad_lexical_cast& e)
        {
            BLKSYNC_LOG(DEBUG) << "Lexical cast transaction count failed, entry value: "
                               << entry->get();
        }
    }
    return archivedBlockNumber;
}
