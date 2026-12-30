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
 * @brief implementation for PBFTEngine
 * @file PBFTEngine.cpp
 * @author: yujiechen
 * @date 2021-04-20
 */
#include "PBFTEngine.h"
#include "../cache/PBFTCacheFactory.h"
#include "../cache/PBFTCacheProcessor.h"
#include "bcos-framework/front/FrontServiceInterface.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-pbft/pbft/utilities/SealStall.h"
#include "bcos-task/Wait.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/LogStream.h"
#include <bcos-framework/dispatcher/SchedulerTypeDef.h>
#include <bcos-framework/executor/PrecompiledTypeDef.h>
#include <bcos-framework/ledger/LedgerConfig.h>
#include <bcos-framework/protocol/Protocol.h>
#include <bcos-utilities/ITTAPI.h>
#include <algorithm>
#include <limits>
#include <unordered_set>
#include <utility>

using namespace bcos;
using namespace bcos::consensus;
using namespace bcos::ledger;
using namespace bcos::front;
using namespace bcos::crypto;
using namespace bcos::protocol;

PBFTEngine::PBFTEngine(PBFTConfig::Ptr _config, boost::asio::io_context& _ioContext,
    bcos::IOServicePool::Ptr _ioServicePool)
  : ConsensusEngine(_ioContext, "pbft", 20),
    m_config(_config),
    m_ledgerConfig(std::make_shared<LedgerConfig>())
{
    auto cacheFactory = std::make_shared<PBFTCacheFactory>();
    m_cacheProcessor = std::make_shared<PBFTCacheProcessor>(cacheFactory, _config);
    m_logSync =
        std::make_shared<PBFTLogSync>(m_config, m_cacheProcessor, std::move(_ioServicePool));
    // register the timeout function
    m_config->timer()->registerTimeoutHandler([this]() { onTimeout(); });
    m_config->storage()->registerFinalizeHandler(
        [this](std::shared_ptr<bcos::ledger::LedgerConfig> _ledgerConfig, bool _syncedBlock) {
            finalizeConsensus(std::move(_ledgerConfig), _syncedBlock);
        });

    m_config->storage()->registerOnStableCheckPointCommitFailed(
        [this](Error::Ptr&& _error, PBFTProposalInterface::Ptr _stableProposal) {
            onStableCheckPointCommitFailed(std::move(_error), std::move(_stableProposal));
        });

    m_config->registerFastViewChangeHandler(
        [this](ViewChangeReason _reason) { triggerTimeout(false, _reason); });
    m_cacheProcessor->registerProposalAppliedHandler(
        [this](int64_t _errorCode, PBFTProposalInterface::Ptr _proposal,
            PBFTProposalInterface::Ptr _executedProposal) {
            onProposalApplied(_errorCode, std::move(_proposal), std::move(_executedProposal));
        });

    m_cacheProcessor->registerOnLoadAndVerifyProposalFinish(
        [this](bool _verifyResult, Error::Ptr _error, PBFTProposalInterface::Ptr _proposal) {
            onLoadAndVerifyProposalFinish(_verifyResult, _error, _proposal);
        });
    initSendResponseHandler();
    // when the node first setup, set timeout to be true for view recovery
    // set timeout to be true to in case of notify-seal before the PBFTEngine
    // started
    m_config->setTimeoutState(true);

    // Timer is used to manage checkpoint timeout
    m_timer = std::make_shared<PBFTTimer>(
        m_config->ioService(), m_config->checkPointTimeoutInterval(), "checkPointResendTimer");

    // Configure the admission pipeline from PBFTConfig (originally from node.ini).
    // Safe to call here because the worker thread has not yet been started.
    PBFTPipeline::Config pipelineCfg;
    pipelineCfg.enabled = m_config->pipelineAdmissionEnabled();
    pipelineCfg.perPeerCapacity = m_config->pipelinePerPeerCapacity();
    pipelineCfg.lruCapacity = m_config->pipelineLruCapacity();
    pipelineCfg.maxPeers = m_config->pipelineMaxPeers();
    m_pipeline.configure(pipelineCfg);
}

void PBFTEngine::initSendResponseHandler()
{
    // set the sendResponse callback
    std::weak_ptr<FrontServiceInterface> weakFrontService = m_config->frontService();
    m_sendResponseHandler = [weakFrontService](std::string const& _id, int _moduleID,
                                NodeIDPtr _dstNode, bytesConstRef _data) {
        try
        {
            auto frontService = weakFrontService.lock();
            if (!frontService)
            {
                return;
            }
            // fire-and-forget: the coroutine parameters own the payload copy so nothing
            // dangles after task::wait detaches
            task::wait([](FrontServiceInterface::Ptr _frontService, std::string _id, int _moduleID,
                           NodeIDPtr _dstNode, bcos::bytes _payload) -> task::Task<void> {
                auto error = co_await _frontService->sendResponse(
                    _id, _moduleID, _dstNode, bcos::ref(_payload));
                if (error)
                {
                    PBFT_LOG(TRACE)
                        << LOG_DESC("sendResponse failed") << LOG_KV("uuid", _id)
                        << LOG_KV("module", std::to_string(_moduleID))
                        << LOG_KV("dst", _dstNode->shortHex()) << LOG_KV("code", error->errorCode())
                        << LOG_KV("msg", error->errorMessage());
                }
            }(frontService, _id, _moduleID, _dstNode, _data.toBytes()));
        }
        catch (std::exception const& e)
        {
            PBFT_LOG(WARNING) << LOG_DESC("sendResponse exception")
                              << LOG_KV("message", boost::diagnostic_information(e))
                              << LOG_KV("uuid", _id) << LOG_KV("moduleID", _moduleID)
                              << LOG_KV("peer", _dstNode->shortHex());
        }
    };
}

void PBFTEngine::start()
{
    ConsensusEngine::start();
    // when the node setup, start the timer for view recovery
    m_config->timer()->start();
    // register timeout handler
    auto self = weak_from_this();
    m_timer->registerTimeoutHandler([self]() {
        try
        {
            auto engine = self.lock();
            if (!engine)
            {
                return;
            }
            engine->tryToResendCheckPoint();
        }
        catch (std::exception const& e)
        {
            PBFT_LOG(WARNING) << LOG_DESC("tryToResendCheckPoint error")
                              << LOG_KV("message", boost::diagnostic_information(e));
        }
    });
    m_timer->start();
    // trigger fast viewchange to reachNewView
    if (!m_config->startRecovered())
    {
        triggerTimeout(false, ViewChangeReason::StartupRecovery);
    }
}

void PBFTEngine::tryToResendCheckPoint()
{
    {
        RecursiveGuard l(m_mutex);
        m_cacheProcessor->tryToResendCheckPoint();
    }
    // FIB-185: run the consensus-timer watchdog on this periodic path.
    checkConsensusTimerWatchdog();
    m_timer->restart();
}

void PBFTEngine::checkConsensusTimerWatchdog()
{
    // FIB-185: under adversarial consensus input concurrent with session-teardown churn, a node
    // can commit its last block, emit a single view-change, and then never re-arm its consensus
    // timer (an inferred race between session-teardown callbacks and the consensus worker/timer).
    // The wedge signature is: consensus node, in timeout state (a view-change is pending), but the
    // view-change timer is not running. Detect that and re-arm the timer. restart() only re-arms
    // the timer; onTimeout (which actually drives the view-change) fires later, so this watchdog
    // cannot itself emit a view-change or perturb the view-change cache.
    if (m_stopped.load())
    {
        return;
    }
    if (!m_config->isConsensusNode())
    {
        return;
    }
    auto consensusTimer = m_config->timer();
    if (!consensusTimer)
    {
        return;
    }
    if (m_config->timeout() && !consensusTimer->running())
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "checkConsensusTimerWatchdog: consensus timer stalled while in "
                                 "timeout state, re-arm the timer")
                          << m_config->printCurrentState();
        consensusTimer->restart();
    }
}

void PBFTEngine::restart()
{
    PBFT_LOG(INFO) << LOG_DESC("restart the consensus module");
    // FIB-138: only re-affirm the master flag when we are ALREADY in master state
    // (steady-state recovery-in-place). When this restart() is invoked from
    // PBFTImpl::enableAsMasterNode(true)'s promotion sequence, the flag is still
    // false and PBFTImpl owns the final flip after init/recover/restart all succeed.
    // Pre-empting the flag here would re-open the consensus-state race that FIB-138
    // is meant to close.
    if (m_config->asMasterNode())
    {
        m_config->enableAsMasterNode(true);
    }
    else
    {
        PBFT_LOG(INFO) << LOG_DESC(
            "restart: skip master-flag flip during promotion transition (FIB-138)");
    }
    triggerTimeout(false, ViewChangeReason::Restart);
}

void PBFTEngine::stop()
{
    if (m_stopped.load())
    {
        PBFT_LOG(WARNING) << LOG_DESC("The PBFTEngine already been stopped!");
        return;
    }
    m_stopped.store(true);
    ConsensusEngine::stop();
    if (m_logSync)
    {
        m_logSync->stop();
    }
    if (m_config)
    {
        m_config->stop();
    }
    if (m_timer)
    {
        m_timer->stop();
        m_timer->destroy();
    }
    PBFT_LOG(INFO) << LOG_DESC("stop the PBFTEngine");
}

void PBFTEngine::onLoadAndVerifyProposalFinish(
    bool _verifyResult, Error::Ptr const& _error, PBFTProposalInterface::Ptr const& _proposal)
{
    // loadAndVerify proposal failed
    if (_error || !_verifyResult)
    {
        RecursiveGuard lock(m_mutex);
        m_cacheProcessor->clearCacheAfterRecoverStateFailed();
        return;
    }
    // must add lock here to ensure thread-safe
    RecursiveGuard lock(m_mutex);
    m_cacheProcessor->updateCommitQueue(_proposal);
    // Note:  The node that obtains the consensus proposal by request
    //        proposal from other nodes  will also broadcast the checkPoint message packet,
    //        Therefore, the node may also be requested by other nodes.
    //        Therefore, it must be ensured that the obtained proposal is updated to the
    //        preCommitCache.
    m_cacheProcessor->updatePrecommit(_proposal);
    m_config->timer()->restart();
}

void PBFTEngine::onProposalApplyFailed(int64_t _errorCode, PBFTProposalInterface::Ptr _proposal)
{
    if (!m_config->asMasterNode())
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "onProposalApplyFailed: proposal execute failed, but do nothing "
                                 "for the node-self is not "
                                 "the master node")
                          << printPBFTProposal(_proposal) << m_config->printCurrentState();
        return;
    }
    // Note: must add lock here to ensure thread-safe
    RecursiveGuard l(m_mutex);
    if (_errorCode == bcos::scheduler::SchedulerError::InvalidBlocks)
    {
        PBFT_LOG(INFO) << LOG_DESC("fetchAndUpdateLedgerConfig for InvalidBlocks");
        fetchAndUpdateLedgerConfig();
    }
    // re-push the proposal into the queue
    if (_proposal->index() > m_config->committedProposal()->index() ||
        _proposal->index() > m_config->syncingHighestNumber())
    {
        m_config->timer()->restart();
        // restart checkPoint timer to advoid timeout
        if (m_timer->running())
        {
            m_timer->restart();
        }
        PBFT_LOG(INFO) << LOG_DESC(
                              "proposal execute failed and re-push the proposal "
                              "into the cache")
                       << printPBFTProposal(_proposal);
        // Note: must erase the proposal firstly for updateCommitQueue will not
        // receive the duplicated executing proposal
        m_cacheProcessor->eraseExecutedProposal(_proposal->hash());
        // Re-push for retry; Worker timer provides natural backoff.
        m_cacheProcessor->updateCommitQueue(_proposal);
        return;
    }
    m_config->setExpectedCheckPoint(m_config->committedProposal()->index() + 1);
    m_cacheProcessor->eraseExecutedProposal(_proposal->hash());
}

void PBFTEngine::onProposalApplySuccess(
    PBFTProposalInterface::Ptr _proposal, PBFTProposalInterface::Ptr _executedProposal)
{
    // commit the proposal when execute success
    m_config->storage()->asyncCommitProposal(_proposal);

    // broadcast checkpoint message
    auto checkPointMsg = m_config->pbftMessageFactory()->populateFrom(PacketType::CheckPoint,
        m_config->pbftMsgDefaultVersion(), m_config->view(), utcTime(), m_config->nodeIndex(),
        _executedProposal, m_config->cryptoSuite(), m_config->keyPair(), true);

    auto encodedData = m_config->codec()->encode(checkPointMsg);
    // only broadcast message to the consensus nodes
    // FIB-185: hand the owned payload to the front's serial send queue (off this thread); no copy.
    m_config->frontService()->broadcastMessageByOwnedPayload(
        bcos::protocol::NodeType::CONSENSUS_NODE, ModuleID::PBFT, std::move(encodedData));
    PBFT_LOG(INFO) << LOG_DESC("CheckpointSent") << LOG_KV("index", checkPointMsg->index())
                   << LOG_KV("hash", checkPointMsg->hash().abridged());
    // Note: must lock here to ensure thread safe
    RecursiveGuard l(m_mutex);
    // restart the timer when proposal execute finished to in case of timeout
    if (m_config->timer()->running())
    {
        m_config->timer()->restart();
    }
    // restart checkPoint timer to advoid timeout
    if (m_timer->running())
    {
        m_timer->restart();
    }
    m_cacheProcessor->addCheckPointMsg(checkPointMsg);
    m_cacheProcessor->setCheckPointProposal(_executedProposal);
    auto currentExpectedCheckPoint = m_config->expectedCheckPoint();
    if (currentExpectedCheckPoint < _executedProposal->index())
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "onProposalApplySuccess: maybe the consensus state has been "
                                 "changed, not reset the expectedCheckPoint")
                          << LOG_KV("expectedCheckPoint", currentExpectedCheckPoint)
                          << LOG_KV("index", checkPointMsg->index())
                          << LOG_KV("hash", checkPointMsg->hash().abridged());
    }
    else
    {
        m_config->setExpectedCheckPoint(_executedProposal->index() + 1);
    }
    m_cacheProcessor->checkAndCommitStableCheckPoint();
    m_cacheProcessor->tryToApplyCommitQueue();
    m_cacheProcessor->eraseExecutedProposal(_proposal->hash());
}

// called after proposal executed successfully
void PBFTEngine::onProposalApplied(int64_t _errorCode, PBFTProposalInterface::Ptr _proposal,
    PBFTProposalInterface::Ptr _executedProposal)
{
    try
    {
        if (_errorCode != 0)
        {
            onProposalApplyFailed(_errorCode, _proposal);
            return;
        }
        onProposalApplySuccess(_proposal, _executedProposal);
    }
    catch (std::exception const& e)
    {
        PBFT_LOG(WARNING) << LOG_DESC("onProposalApplied exception")
                          << printPBFTProposal(_executedProposal)
                          << LOG_KV("message", boost::diagnostic_information(e));
    }
}

void PBFTEngine::asyncSubmitProposal(bool _containSysTxs, const protocol::Block& proposal,
    BlockNumber _proposalIndex, HashType const& _proposalHash,
    std::function<void(Error::Ptr)> _onProposalSubmitted)
{
    if (_onProposalSubmitted)
    {
        _onProposalSubmitted(nullptr);
    }
    onRecvProposal(_containSysTxs, proposal, _proposalIndex, _proposalHash);
}

void PBFTEngine::onRecvProposal(bool _containSysTxs, const protocol::Block& proposal,
    BlockNumber _proposalIndex, HashType const& _proposalHash)
{
    if (!m_config->isConsensusNode())
    {
        return;
    }
    // expired proposal
    auto consProposalIndex = m_config->committedProposal()->index() + 1;
    if (_proposalIndex <= m_config->syncingHighestNumber())
    {
        PBFT_LOG(WARNING) << LOG_DESC("asyncSubmitProposal failed for expired index")
                          << LOG_KV("index", _proposalIndex)
                          << LOG_KV("hash", _proposalHash.abridged())
                          << m_config->printCurrentState()
                          << LOG_KV("syncingHighestNumber", m_config->syncingHighestNumber());
        m_config->notifyResetSealing(consProposalIndex);
        m_config->validator()->asyncResetTxsFlag(proposal, false, true);
        return;
    }
    if (_proposalIndex <= m_config->committedProposal()->index() ||
        _proposalIndex < m_config->expectedCheckPoint() ||
        _proposalIndex < m_config->lowWaterMark())
    {
        PBFT_LOG(WARNING) << LOG_DESC("asyncSubmitProposal failed for invalid index")
                          << LOG_KV("index", _proposalIndex)
                          << LOG_KV("hash", _proposalHash.abridged())
                          << m_config->printCurrentState()
                          << LOG_KV("lowWaterMark", m_config->lowWaterMark());
        return;
    }
    auto leaderIndex = m_config->leaderIndex(_proposalIndex);
    if (leaderIndex != m_config->nodeIndex())
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "asyncSubmitProposal failed for the node-self is not the leader")
                          << LOG_KV("expectedLeader", leaderIndex)
                          << LOG_KV("index", _proposalIndex)
                          << LOG_KV("hash", _proposalHash.abridged())
                          << m_config->printCurrentState();
        m_config->notifyResetSealing(consProposalIndex);
        m_config->validator()->asyncResetTxsFlag(proposal, false, true);
        return;
    }
    PBFT_LOG(INFO) << LOG_DESC("asyncSubmitProposal") << LOG_KV("index", _proposalIndex)
                   << LOG_KV("hash", _proposalHash.abridged()) << m_config->printCurrentState();
    // generate the pre-prepare packet
    auto pbftProposal = m_config->pbftMessageFactory()->createPBFTProposal();

    bytes blockData;
    proposal.encode(blockData);

    pbftProposal->setData(blockData);
    pbftProposal->setIndex(_proposalIndex);
    pbftProposal->setHash(_proposalHash);
    pbftProposal->setSealerId(m_config->nodeIndex());
    pbftProposal->setSystemProposal(_containSysTxs);

    auto pbftMessage =
        m_config->pbftMessageFactory()->populateFrom(PacketType::PrePreparePacket, pbftProposal,
            m_config->pbftMsgDefaultVersion(), m_config->view(), utcTime(), m_config->nodeIndex());
    // NOTE: must ensure thread safe, should not write any filed while
    // encoding broadcast the pre-prepare packet
    auto encodeStart = utcTime();
    auto encodedData = m_config->codec()->encode(pbftMessage);
    auto encodeEnd = utcTime();

    // only broadcast pbft message to the consensus nodes
    PBFT_LOG(INFO) << LOG_DESC("++++++++++++++++ PrePrepareSent")
                   << LOG_KV("index", pbftMessage->index())
                   << LOG_KV("hash", pbftMessage->hash().abridged())
                   << LOG_KV("view", pbftMessage->view()) << LOG_KV("Idx", m_config->nodeIndex())
                   << LOG_KV("txsSize", proposal.transactionsHashSize())
                   << LOG_KV("sysProposal", pbftProposal->systemProposal())
                   << LOG_KV("packetSize", encodedData->size())
                   << LOG_KV("encodeMs", encodeEnd - encodeStart);
    // FIB-185: hand the owned payload to the front's serial send queue (off this thread); no copy.
    m_config->frontService()->broadcastMessageByOwnedPayload(
        bcos::protocol::NodeType::CONSENSUS_NODE, ModuleID::PBFT, std::move(encodedData));

    // handle the pre-prepare packet
    RecursiveGuard lock(m_mutex);
    auto beginHandleT = utcSteadyTime();
    auto ret = handlePrePrepareMsg(pbftMessage, false, false, false);
    // only broadcast the prePrepareMsg when local handlePrePrepareMsg success
    if (ret) [[likely]]
    {
        PBFT_LOG(DEBUG) << LOG_DESC("handlePrePrepareMsg success")
                        << LOG_KV("index", pbftMessage->index())
                        << LOG_KV("costT(ms)", utcSteadyTime() - beginHandleT);
    }
    else
    {
        PBFT_LOG(INFO) << LOG_DESC("handlePrePrepareMsg failed") << printPBFTProposal(pbftMessage)
                       << LOG_KV("costT(ms)", utcSteadyTime() - beginHandleT);
        resetSealedTxs(pbftMessage, proposal);
    }
}

void PBFTEngine::resetSealedTxs(
    std::shared_ptr<PBFTMessageInterface> const& _prePrepareMsg, const protocol::Block& block)
{
    if (_prePrepareMsg->generatedFrom() != m_config->nodeIndex()) [[unlikely]]
    {
        return;
    }
    m_config->notifyResetSealing();
    m_config->validator()->asyncResetTxsFlag(block, false);
}

// receive the new block notification from the sync module
void PBFTEngine::asyncNotifyNewBlock(
    LedgerConfig::Ptr _ledgerConfig, std::function<void(Error::Ptr)> _onRecv)
{
    if (_onRecv)
    {
        _onRecv(nullptr);
    }
    if (m_config->shouldResetConfig(_ledgerConfig->blockNumber()))
    {
        PBFT_LOG(DEBUG) << LOG_DESC("The sync module notify the latestBlock")
                        << LOG_KV("index", _ledgerConfig->blockNumber())
                        << LOG_KV("hash", _ledgerConfig->hash().abridged());
        finalizeConsensus(_ledgerConfig, true);
    }
}

void PBFTEngine::onReceivePBFTMessage(
    bcos::Error::Ptr _error, std::string const& _id, NodeIDPtr _nodeID, bytesConstRef _data)
{
    auto self = weak_from_this();
    onReceivePBFTMessage(
        std::move(_error), _nodeID, _data, [_id, _nodeID, self](bytesConstRef _respData) {
            try
            {
                auto engine = self.lock();
                if (!engine)
                {
                    return;
                }
                engine->m_sendResponseHandler(_id, ModuleID::PBFT, _nodeID, _respData);
            }
            catch (std::exception const& e)
            {
                PBFT_LOG(WARNING) << LOG_DESC("onReceivePBFTMessage exception")
                                  << LOG_KV("fromNode", _nodeID->hex()) << LOG_KV("uuid", _id)
                                  << LOG_KV("message", boost::diagnostic_information(e));
            }
        });
}

void PBFTEngine::onReceivePBFTMessage(Error::Ptr _error, NodeIDPtr _fromNode, bytesConstRef _data,
    SendResponseCallback _sendResponseCallback)
{
    try
    {
        if (_error != nullptr)
        {
            return;
        }
        // the node is not the consensusNode
        if (!m_config->isConsensusNode())
        {
            PBFT_LOG(TRACE) << LOG_DESC(
                "onReceivePBFTMessage: reject the message "
                "for the node is not the consensus "
                "node");
            return;
        }
        // decode the message and push the message into the queue
        auto pbftMsg = m_config->codec()->decode(_data);
        pbftMsg->setFrom(_fromNode);
        countReceivedPacket(pbftMsg->packetType(), _data.size());
        // the committed proposal request message
        if (pbftMsg->packetType() == PacketType::CommittedProposalRequest)
        {
            try
            {
                onReceiveCommittedProposalRequest(pbftMsg, _sendResponseCallback);
            }
            catch (std::exception const& e)
            {
                PBFT_LOG(WARNING) << LOG_DESC("onReceiveCommittedProposalRequest exception")
                                  << LOG_KV("message", boost::diagnostic_information(e));
            }
            return;
        }
        // the precommitted proposals request message
        if (pbftMsg->packetType() == PacketType::PreparedProposalRequest)
        {
            try
            {
                onReceivePrecommitRequest(pbftMsg, _sendResponseCallback);
            }
            catch (std::exception const& e)
            {
                PBFT_LOG(WARNING) << LOG_DESC("onReceivePrecommitRequest exception")
                                  << LOG_KV("message", boost::diagnostic_information(e));
            }
            return;
        }
        // FIB-145 / FIB-146: 3-stage admission pipeline.
        // Stage 1 drops stale-height messages; Stage 1b drops far-future (>2×
        // pipeline width past committed) so they cannot trigger the executeWorker
        // re-queue CPU busy-spin; Stage 3 enforces per-peer capacity. Commit and
        // CheckPoint bypass Stage 1/1b for consensus liveness.
        auto lastApplied = m_config->committedProposal() ?
                               m_config->committedProposal()->index() :
                               static_cast<bcos::protocol::BlockNumber>(0);
        auto maxFutureIndex = lastApplied + 2 * m_config->waterMarkLimit();
        if (!m_pipeline.admit(pbftMsg, lastApplied, maxFutureIndex))
        {
            m_config->blockStat().add(PBFTStatSlot::Rejected);
            return;
        }
        m_msgQueue.push(pbftMsg);
        notify();
    }
    catch (std::exception const& _e)
    {
        PBFT_LOG(WARNING) << LOG_DESC("onReceivePBFTMessage exception")
                          << LOG_KV("fromNode", _fromNode->hex())
                          << LOG_KV("Idx", m_config->nodeIndex())
                          << LOG_KV("nodeId", m_config->nodeID()->hex())
                          << LOG_KV("message", boost::diagnostic_information(_e));
    }
}

void PBFTEngine::clearAllCache()
{
    RecursiveGuard l(m_mutex);
    m_pendingFutureNewViews.clear();
    m_cacheProcessor->clearAllCache();
}

void PBFTEngine::clearMsgQueue()
{
    // FIB-137: tbb::concurrent_queue has no .clear(); drain via try_pop loop.
    // Discards stale PBFT messages enqueued under a previous role/term so they are
    // not replayed against the freshly-recovered state after a role transition.
    std::shared_ptr<PBFTBaseMessageInterface> msg;
    std::size_t drained = 0;
    while (m_msgQueue.try_pop(msg))
    {
        ++drained;
    }
    if (drained > 0)
    {
        PBFT_LOG(INFO) << LOG_DESC("clearMsgQueue: drained stale PBFT messages")
                       << LOG_KV("drained", drained);
    }
}

void PBFTEngine::executeWorker()
{
    // the node is not the consensusNode
    if (!m_config->isConsensusNode())
    {
        return;
    }
    // when the node is syncing, not handle the PBFT message
    if (isSyncingHigher())
    {
        return;
    }
    // handle the PBFT message(here will wait when the msgQueue is empty)
    std::shared_ptr<PBFTBaseMessageInterface> messageResult;
    if (m_msgQueue.try_pop(messageResult))
    {
        const auto& pbftMsg = messageResult;
        auto packetType = pbftMsg->packetType();
        // can't handle the future consensus messages when handling the system
        // proposal
        if ((c_consensusPacket.contains(packetType)) && !m_config->canHandleNewProposal(pbftMsg))
        {
#if 0
            PBFT_LOG(TRACE) << LOG_DESC(
                                   "receive consensus packet, re-push it to the msgQueue for "
                                   "canHandleNewProposal")
                            << LOG_KV("index", pbftMsg->index()) << LOG_KV("type", packetType)
                            << m_config->printCurrentState();
#endif
            m_msgQueue.push(pbftMsg);
            return;
        }
        // FIB-145: notify pipeline that a message was consumed (decrements per-peer counter)
        m_pipeline.consumed(pbftMsg);
        handleMsg(pbftMsg);
    }
}

void PBFTEngine::handleMsg(std::shared_ptr<PBFTBaseMessageInterface> _msg)
{
    // check the view
    if (_msg->view() > MaxView)
    {
        PBFT_LOG(WARNING) << LOG_DESC("handleMsg: reject msg with invalid view")
                          << printPBFTMsgInfo(_msg);
        return;
    }
    RecursiveGuard lock(m_mutex);
    switch (_msg->packetType())
    {
    case PacketType::PrePreparePacket:
    {
        auto prePrepareMsg = std::dynamic_pointer_cast<PBFTMessageInterface>(_msg);
        handlePrePrepareMsg(prePrepareMsg, true);
        break;
    }
    case PacketType::PreparePacket:
    {
        auto prepareMsg = std::dynamic_pointer_cast<PBFTMessageInterface>(_msg);
        handlePrepareMsg(prepareMsg);
        break;
    }
    case PacketType::CommitPacket:
    {
        auto commitMsg = std::dynamic_pointer_cast<PBFTMessageInterface>(_msg);
        handleCommitMsg(commitMsg);
        break;
    }
    case PacketType::ViewChangePacket:
    {
        auto viewChangeMsg = std::dynamic_pointer_cast<ViewChangeMsgInterface>(_msg);
        handleViewChangeMsg(viewChangeMsg);
        break;
    }
    case PacketType::NewViewPacket:
    {
        auto newViewMsg = std::dynamic_pointer_cast<NewViewMsgInterface>(_msg);
        handleNewViewMsg(newViewMsg);
        break;
    }
    case PacketType::CheckPoint:
    {
        auto checkPointMsg = std::dynamic_pointer_cast<PBFTMessageInterface>(_msg);
        handleCheckPointMsg(checkPointMsg);
        break;
    }
    case PacketType::RecoverRequest:
    {
        auto request = std::dynamic_pointer_cast<PBFTMessageInterface>(_msg);
        handleRecoverRequest(request);
        break;
    }
    case PacketType::RecoverResponse:
    {
        auto recoverResponse = std::dynamic_pointer_cast<PBFTMessageInterface>(_msg);
        handleRecoverResponse(recoverResponse);
        break;
    }
    default:
    {
        PBFT_LOG(WARNING) << LOG_DESC("handleMsg: unknown PBFT message")
                          << LOG_KV("type", std::to_string(_msg->packetType()))
                          << LOG_KV("genIdx", _msg->generatedFrom())
                          << LOG_KV("nodeSelf", m_config->nodeID()->hex());
        return;
    }
    }
    // m_signalled.notify_all();
}

CheckResult PBFTEngine::checkPBFTMsgState(PBFTMessageInterface::Ptr _pbftReq) const
{
    if (!_pbftReq->consensusProposal())
    {
        return CheckResult::INVALID;
    }
    bool proposalCommitted = m_cacheProcessor->proposalCommitted(_pbftReq->index());
    if (_pbftReq->index() < m_config->lowWaterMark() ||
        _pbftReq->index() < m_config->expectedCheckPoint() ||
        _pbftReq->index() <= m_config->syncingHighestNumber() || proposalCommitted)
    {
        PBFT_LOG(DEBUG) << LOG_DESC("checkPBFTMsgState: invalid pbftMsg for invalid index")
                        << LOG_KV("highWaterMark", m_config->highWaterMark())
                        << LOG_KV("lowWaterMark", m_config->lowWaterMark())
                        << printPBFTMsgInfo(_pbftReq) << m_config->printCurrentState()
                        << LOG_KV("syncingNumber", m_config->syncingHighestNumber())
                        << LOG_KV("proposalCommitted", proposalCommitted);
        return CheckResult::INVALID;
    }
    // Note: Accept pbft message with larger view than local view, for other nodes may viewchange
    // to a larger view, and the node-self is not aware of the viewchange.
    // In normal case, it will not happen — node-self will recover the view from the viewchange
    // and soon reach the new view.
    // BUT in the Byzantium case, a malicious node may send a higher-view message to nudge state.
    //
    // FIB-133: the PrePrepare normal path (handlePrePrepareMsg, _generatedFromNewView==false)
    // additionally enforces strict view equality, so cross-view PrePrepare caching is no longer
    // possible.  The Prepare/Commit paths still rely on this broader acceptance window —
    // tightening them would require a separate audit pass.
    if (_pbftReq->view() < m_config->view())
    {
        PBFT_LOG(DEBUG) << LOG_DESC("checkPBFTMsgState: invalid pbftMsg for invalid view")
                        << printPBFTMsgInfo(_pbftReq) << m_config->printCurrentState();
        return CheckResult::INVALID;
    }
    return CheckResult::VALID;
}

CheckResult PBFTEngine::checkPrePrepareMsg(std::shared_ptr<PBFTMessageInterface> _prePrepareMsg)
{
    if (checkPBFTMsgState(_prePrepareMsg) == CheckResult::INVALID)
    {
        return CheckResult::INVALID;
    }
    // check the existence of the msg
    if (m_cacheProcessor->existPrePrepare(_prePrepareMsg))
    {
        PBFT_LOG(DEBUG) << LOG_DESC("handlePrePrepareMsg: duplicated")
                        << LOG_KV("committedIndex", m_config->committedProposal()->index())
                        << LOG_KV("recvIndex", _prePrepareMsg->index())
                        << LOG_KV("hash", _prePrepareMsg->hash().abridged())
                        << m_config->printCurrentState();
        return CheckResult::INVALID;
    }
    // already has prePrepare msg
    if (m_cacheProcessor->conflictWithProcessedReq(_prePrepareMsg))
    {
        PBFT_LOG(DEBUG) << LOG_DESC("handlePrePrepareMsg: already has prePrepare msg")
                        << LOG_KV("committedIndex", m_config->committedProposal()->index())
                        << LOG_KV("recvIndex", _prePrepareMsg->index())
                        << LOG_KV("hash", _prePrepareMsg->hash().abridged())
                        << m_config->printCurrentState();
        return CheckResult::INVALID;
    }
    // check conflict
    if (m_cacheProcessor->conflictWithPrecommitReq(_prePrepareMsg))
    {
        PBFT_LOG(DEBUG) << LOG_DESC("handlePrePrepareMsg: conflictWithPrecommitReq")
                        << LOG_KV("committedIndex", m_config->committedProposal()->index())
                        << LOG_KV("recvIndex", _prePrepareMsg->index())
                        << LOG_KV("hash", _prePrepareMsg->hash().abridged())
                        << m_config->printCurrentState();
        return CheckResult::INVALID;
    }
    // TODO: to check this fix is proper
    // refuse pre-prepare massage from too large view node
    if (m_config->view() + m_config->waterMarkLimit() < _prePrepareMsg->view())
    {
        logPrePrepareRejected(bcos::LogLevel::INFO, "too_large_view", _prePrepareMsg);
        return CheckResult::INVALID;
    }
    return CheckResult::VALID;
}

CheckResult PBFTEngine::checkSignature(PBFTBaseMessageInterface::Ptr _req)
{
    // check the signature
    auto nodeInfo = m_config->getConsensusNodeByIndex(_req->generatedFrom());
    if (!nodeInfo)
    {
        PBFT_LOG(WARNING) << LOG_DESC("checkSignature failed for the node is not a consensus node")
                          << printPBFTMsgInfo(_req);
        return CheckResult::INVALID;
    }
    auto publicKey = nodeInfo->nodeID;
    // FIB-136: the secp256k1 signature backend throws on malformed input (e.g.
    // invalid length or recovery id) instead of returning false. Catch here and
    // treat as INVALID so malformed packets from a Byzantine peer cannot cause
    // exception churn and ERROR log spam in the consensus worker loop.
    try
    {
        if (!_req->verifySignature(m_config->cryptoSuite(), publicKey))
        {
            PBFT_LOG(WARNING) << LOG_DESC("checkSignature failed for invalid signature")
                              << printPBFTMsgInfo(_req);
            return CheckResult::INVALID;
        }
    }
    catch (std::exception const& _e)
    {
        PBFT_LOG(DEBUG) << LOG_DESC("checkSignature: verifySignature threw, treating as invalid")
                        << printPBFTMsgInfo(_req)
                        << LOG_KV("what", boost::diagnostic_information(_e));
        return CheckResult::INVALID;
    }
    return CheckResult::VALID;
}

bool PBFTEngine::checkProposalSignature(
    IndexType _generatedFrom, PBFTProposalInterface::Ptr _proposal)
{
    if (!_proposal || _proposal->signature().size() == 0)
    {
        return false;
    }
    auto nodeInfo = m_config->getConsensusNodeByIndex(_generatedFrom);
    if (!nodeInfo)
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "checkProposalSignature failed for the node "
                                 "is not a consensus node")
                          << printPBFTProposal(_proposal);
        return false;
    }

    return m_config->cryptoSuite()->signatureImpl()->verify(
        *nodeInfo->nodeID, _proposal->hash(), _proposal->signature());
}

bool PBFTEngine::checkRotateTransactionValid(PBFTMessageInterface::Ptr const& _proposal,
    ConsensusNode const& _leaderInfo, bool needCheckSign)
{
    if (m_config->consensusType() == ConsensusType::PBFT_TYPE &&
        m_config->rpbftConfigTools() == nullptr) [[likely]]
    {
        return true;
    }

    // Note: if the block contains rotatingTx when m_shouldRotateSealers is false
    //       the rotatingTx will be reverted by the ordinary node when executing
    if (!shouldRotateSealers(_proposal->index())) [[unlikely]]
    {
        return true;
    }

    auto block = m_config->blockFactory().createBlock(_proposal->consensusProposal()->data());

    PBFT_LOG(INFO) << LOG_DESC("checkRotateTransactionValid")
                   << LOG_KV("reqIndex", _proposal->index())
                   << LOG_KV("reqHash", _proposal->hash().abridged())
                   << LOG_KV("leaderIdx", _proposal->generatedFrom())
                   << LOG_KV("nodeIdx", m_config->nodeIndex())
                   << LOG_KV("txSize", block->transactionsMetaDataSize())
                   << LOG_KV("needCheckSign", needCheckSign);

    auto transactionMeatDatas = block->transactionMetaDatas();
    auto rotatingTx = transactionMeatDatas[0];
    if (rotatingTx->to() != bcos::precompiled::CONSENSUS_ADDRESS &&
        rotatingTx->to() != bcos::precompiled::CONSENSUS_TABLE_NAME) [[unlikely]]
    {
        PBFT_LOG(WARNING) << LOG_DESC("checkRotateTransactionValid failed for wrong tx")
                          << LOG_KV("reqIndex", _proposal->index())
                          << LOG_KV("reqHash", _proposal->hash().abridged())
                          << LOG_KV("fromIdx", _proposal->generatedFrom())
                          << LOG_KV("currentTo", rotatingTx->to());
        return false;
    }

    if (!needCheckSign)
    {
        return true;
    }

    // FIXME: should not use source
    auto leaderAddress = right160(m_config->cryptoSuite()->hash(_leaderInfo.nodeID));
    if (rotatingTx->source() == leaderAddress.hex())
    {
        return true;
    }

    PBFT_LOG(WARNING) << LOG_DESC("checkRotateTransactionValid failed for wrong leader")
                      << LOG_KV("reqIndex", _proposal->index())
                      << LOG_KV("reqHash", _proposal->hash().abridged())
                      << LOG_KV("fromIdx", _proposal->generatedFrom())
                      << LOG_KV("leader", _leaderInfo.nodeID->hex())
                      << LOG_KV("leaderAddress", leaderAddress.hex())
                      << LOG_KV("sender", rotatingTx->source());
    return false;
}

bool PBFTEngine::isSyncingHigher()
{
    auto committedIndex = m_config->committedProposal()->index();
    auto syncNumber = m_config->syncingHighestNumber();
    return syncNumber >= (committedIndex + m_config->waterMarkLimit());
}

// FIB-132: build an in-flight dedup key from (index, hash, view)
std::string PBFTEngine::inFlightKey(std::shared_ptr<PBFTBaseMessageInterface> const& _msg)
{
    return std::to_string(_msg->index()) + ":" + _msg->hash().hex() + ":" +
           std::to_string(_msg->view());
}

// FIB-132: remove proposal from the in-flight set (called on all verify exit paths)
void PBFTEngine::eraseInFlightProposal(std::shared_ptr<PBFTBaseMessageInterface> const& _msg)
{
    RecursiveGuard lock(m_mutex);
    m_inFlightProposals.erase(inFlightKey(_msg));
}

bool PBFTEngine::handlePrePrepareMsg(PBFTMessageInterface::Ptr _prePrepareMsg,
    bool _needVerifyProposal, bool _generatedFromNewView, bool _needCheckSignature)
{
    ittapi::Report report(
        ittapi::ITT_DOMAINS::instance().PBFT, ittapi::ITT_DOMAINS::instance().PRE_PREPARE_MSG);
    if (isSyncingHigher())
    {
        logPrePrepareRejected(bcos::LogLevel::INFO, "syncing", _prePrepareMsg,
            std::string(",syncingNum=") + std::to_string(m_config->syncingHighestNumber()));
        return false;
    }
    if (m_cacheProcessor->executingProposals().contains(_prePrepareMsg->hash()))
    {
        PBFT_LOG(DEBUG) << LOG_DESC(
                               "handlePrePrepareMsg: reject the prePrepareMsg "
                               "for the proposal is executing")
                        << LOG_KV("committedIndex", m_config->committedProposal()->index())
                        << LOG_KV("recvIndex", _prePrepareMsg->index())
                        << LOG_KV("hash", _prePrepareMsg->hash().abridged())
                        << m_config->printCurrentState();
        return false;
    }
    if (_needVerifyProposal)
    {
        // first entry for this message; the post-verify re-entry (_needVerifyProposal=false)
        // and the leader's local handling do not print it again
        PBFT_LOG(INFO) << LOG_DESC("PrePrepareReceived") << LOG_KV("index", _prePrepareMsg->index())
                       << LOG_KV("hash", _prePrepareMsg->hash().abridged())
                       << LOG_KV("view", _prePrepareMsg->view())
                       << LOG_KV("fromIdx", _prePrepareMsg->generatedFrom())
                       << LOG_KV("fromNewView", _generatedFromNewView);
    }

    auto result = checkPrePrepareMsg(_prePrepareMsg);
    if (result == CheckResult::INVALID)
    {
        logPrePrepareRejected(bcos::LogLevel::INFO, "check_failed", _prePrepareMsg);
        return false;
    }
    if (!_generatedFromNewView)
    {
        // FIB-133: reject PrePrepare messages whose view() does not match the local view.
        // checkPBFTMsgState() accepts messages with view() >= local view (up to watermark),
        // so without this check a byzantine leader can send a PrePrepare with a higher view
        // that still passes the leader check (computed from local view) and causes the node
        // to emit a Prepare at m_config->view() while caching a pre-prepare at a different
        // view — breaking liveness and cross-view consistency.
        if (_prePrepareMsg->view() != m_config->view())
        {
            logPrePrepareRejected(bcos::LogLevel::INFO, "non_local_view", _prePrepareMsg);
            return false;
        }
        // packet can be processed in this round of consensus
        // check the proposal is generated from the leader
        auto expectedLeader = m_config->leaderIndex(_prePrepareMsg->index());
        if (expectedLeader != _prePrepareMsg->generatedFrom())
        {
            logPrePrepareRejected(bcos::LogLevel::TRACE, "not_leader", _prePrepareMsg,
                std::string(",expectedLeader=") + std::to_string(expectedLeader));
            return false;
        }
        if (_needCheckSignature)
        {
            // check the signature
            result = checkSignature(_prePrepareMsg);
            if (result == CheckResult::INVALID)
            {
                // FIB-131: rate-limit reseal notifications on consecutive sig failures from the
                // same peer to prevent a Byzantine leader from triggering an unbounded reseal
                // storm via repeated invalid pre-prepares.
                auto peerIdx = _prePrepareMsg->generatedFrom();
                auto& failCount = m_invalidPrePrepareCount[peerIdx];
                failCount++;
                if (failCount <= c_maxInvalidPrePreparePerPeer)
                {
                    m_config->notifySealer(_prePrepareMsg->index(), true);
                }
                // FIB-131: beyond the cap the reseal notification is suppressed; only then is the
                // rejection a WARNING, as before this event existed
                logPrePrepareRejected(failCount > c_maxInvalidPrePreparePerPeer ?
                                          bcos::LogLevel::WARNING :
                                          bcos::LogLevel::DEBUG,
                    "signature", _prePrepareMsg,
                    std::string(",failCount=") + std::to_string(failCount) + ",resealSuppressed=" +
                        (failCount > c_maxInvalidPrePreparePerPeer ? "true" : "false"));
                return false;
            }
        }
    }
    // FIB-131: reset the per-peer failure counter on any successfully-signed pre-prepare.
    m_invalidPrePrepareCount.erase(_prePrepareMsg->generatedFrom());
    // FIB-130: cross-check the outer PBFT envelope index against the inner proposal index BEFORE
    // decoding the block body. The outer index drives leaderIndex(), notifySealer() and cache
    // keys, while the inner index drives verifyProposal() and post-verify routing. A Byzantine
    // leader could craft a pre-prepare with mismatched outer/inner indices to make the pipeline
    // track consensus state for one slot while sealing txs for another.
    if (_prePrepareMsg->index() != _prePrepareMsg->consensusProposal()->index())
    {
        // FIB-130
        logPrePrepareRejected(bcos::LogLevel::WARNING, "index_mismatch", _prePrepareMsg,
            std::string(",innerIndex=") +
                std::to_string(_prePrepareMsg->consensusProposal()->index()));
        return false;
    }
    auto block = m_config->blockFactory().createBlock(
        _prePrepareMsg->consensusProposal()->data(), false, false);
    // Validate the decoded proposal block before it enters the cache.  The structural
    // cross-check (FIB-130) and the timestamp policy (FIB-126) both run here — after
    // createBlock() and before the no-verify fast-path / async verifyProposal path — so a
    // Byzantine leader cannot smuggle an inconsistent proposal through either route.  Fetch
    // the header once and share it across both checks.
    auto blockHeader = block->blockHeader();

    // FIB-130: cross-check the decoded block header against the carried proposal metadata.
    // A Byzantine leader could (a) carry a proposal index whose block-header number differs,
    // or (b) sign hash(A) while broadcasting body(B) under the same proposal hash, decoupling
    // the consensus identity from the executed payload. createBlock(data, false, false) leaves
    // the header hash as whatever bytes were on the wire, so we recompute via calculateHash()
    // before comparing.  Only meaningful when the proposal carries a body.
    if (!_prePrepareMsg->consensusProposal()->data().empty())
    {
        if (!blockHeader)
        {
            // FIB-130
            logPrePrepareRejected(bcos::LogLevel::WARNING, "no_header", _prePrepareMsg);
            return false;
        }
        if (blockHeader->number() != _prePrepareMsg->consensusProposal()->index())
        {
            // FIB-130
            logPrePrepareRejected(bcos::LogLevel::WARNING, "index_mismatch", _prePrepareMsg,
                std::string(",headerNumber=") + std::to_string(blockHeader->number()));
            return false;
        }
        blockHeader->calculateHash(*m_config->cryptoSuite()->hashImpl());
        if (blockHeader->hash() != _prePrepareMsg->consensusProposal()->hash())
        {
            // FIB-130
            logPrePrepareRejected(bcos::LogLevel::WARNING, "hash_mismatch", _prePrepareMsg,
                std::string(",decoded=") + blockHeader->hash().abridged());
            return false;
        }
        // FIB-142 receiver-side (defence-in-depth): FIB-130 above only proves the
        // header is internally consistent (header.hash binds the header fields,
        // incl. txsRoot). It does NOT prove the decoded body matches that txsRoot.
        // Recompute the body's Merkle root and reject any mismatch, so a byzantine
        // leader cannot ship a body whose real root differs from header.txsRoot —
        // otherwise the poisoned (hash, data) pair is cached/forwarded and only
        // fails much later during execution.
        if (auto computedTxsRoot =
                block->calculateTransactionRoot(*m_config->cryptoSuite()->hashImpl());
            computedTxsRoot != blockHeader->txsRoot())
        {
            // FIB-142
            logPrePrepareRejected(bcos::LogLevel::WARNING, "txs_root_mismatch", _prePrepareMsg,
                std::string(",headerTxsRoot=") + blockHeader->txsRoot().abridged() +
                    ",computedTxsRoot=" + computedTxsRoot.abridged());
            return false;
        }
    }

    // FIB-126: validate the proposed block's header timestamp against two invariants:
    //   1. Monotonicity — proposedTs must be strictly greater than the last committed block
    //      timestamp (prevents time-reversal).  Skipped at genesis (parentTs == 0) to avoid
    //      false positives on the first block.
    //   2. Future-drift — proposedTs must not exceed wall-clock by more than
    //      c_maxAllowedFutureTimestampMs (prevents far-future timestamp attacks).
    if (blockHeader)
    {
        int64_t proposedTs = blockHeader->timestamp();
        int64_t parentTs = m_ledgerConfig->timestamp();
        // utcTime() returns uint64_t; make the narrowing to int64_t explicit so -Wconversion
        // stays quiet and the signed arithmetic below is unambiguous.
        int64_t nowTs = static_cast<int64_t>(utcTime());

        if (parentTs > 0 && proposedTs <= parentTs)
        {
            logPrePrepareRejected(bcos::LogLevel::WARNING, "timestamp", _prePrepareMsg,
                std::string(",proposedTs=") + std::to_string(proposedTs) +
                    ",parentTs=" + std::to_string(parentTs));
            return false;
        }
        if (proposedTs > nowTs + c_maxAllowedFutureTimestampMs)
        {
            logPrePrepareRejected(bcos::LogLevel::WARNING, "timestamp", _prePrepareMsg,
                std::string(",proposedTs=") + std::to_string(proposedTs) +
                    ",nowTs=" + std::to_string(nowTs) +
                    ",maxDrift=" + std::to_string(c_maxAllowedFutureTimestampMs));
            return false;
        }
    }

    // add the prePrepareReq to the cache
    if (!_needVerifyProposal)
    {
        // Note: must reset the txs to be sealed no matter verify success or failed
        // because some nodes may verify failed for timeout, while other nodes may
        // verify success
        m_config->validator()->asyncResetTxsFlag(*block, true);
        // add the pre-prepare packet into the cache
        m_cacheProcessor->addPrePrepareCache(_prePrepareMsg);
        m_config->timer()->restart();
        // broadcast PrepareMsg the packet
        broadcastPrepareMsg(_prePrepareMsg);
        m_cacheProcessor->checkAndPreCommit();
        return true;
    }
    // verify the proposal
    auto self = weak_from_this();
    auto leaderNodeInfo = m_config->getConsensusNodeByIndex(_prePrepareMsg->generatedFrom());
    if (!leaderNodeInfo)
    {
        return false;
    }
    // FIB-132: guard against re-entering verifyProposal for a proposal that is
    // already being verified. Without this guard a Byzantine peer can flood the
    // same PrePrepare and trigger redundant verification work for every copy.
    // A hard cap (c_maxInFlightProposals) bounds set size under flood.
    {
        RecursiveGuard lock(m_mutex);
        auto key = inFlightKey(_prePrepareMsg);
        if (m_inFlightProposals.count(key))
        {
            PBFT_LOG(DEBUG) << LOG_DESC(
                                   "handlePrePrepareMsg: proposal already in-flight, skip verify")
                            << printPBFTMsgInfo(_prePrepareMsg);
            return true;
        }
        if (m_inFlightProposals.size() >= c_maxInFlightProposals)
        {
            logPrePrepareRejected(bcos::LogLevel::WARNING, "in_flight_cap", _prePrepareMsg,
                std::string(",cap=") + std::to_string(c_maxInFlightProposals));
            return false;
        }
        m_inFlightProposals.insert(key);
    }
    // leaderNodeInfo is captured by value into the lambda: it is a ConsensusNode copy made
    // while the list lock was held (FIB-125), so it remains valid after setConsensusNodeList().
    m_config->validator()->verifyProposal(leaderNodeInfo->nodeID,
        _prePrepareMsg->consensusProposal()->index(), block,
        [self, _prePrepareMsg, _generatedFromNewView, leaderNodeInfo, _needCheckSignature, block](
            auto&& _error, bool _verifyResult) {
            try
            {
                auto pbftEngine = self.lock();
                if (!pbftEngine)
                {
                    return;
                }
                // FIB-132: always erase the in-flight entry on completion
                pbftEngine->eraseInFlightProposal(_prePrepareMsg);
                auto committedIndex = pbftEngine->m_config->committedProposal()->index();
                if (committedIndex >= _prePrepareMsg->index())
                {
                    return;
                }
                // verify exceptioned
                if (_error != nullptr)
                {
                    PBFT_LOG(WARNING)
                        << LOG_DESC("verify proposal exceptioned")
                        << printPBFTMsgInfo(_prePrepareMsg) << LOG_KV("code", _error->errorCode())
                        << LOG_KV("msg", _error->errorMessage());
                    pbftEngine->m_config->notifySealer(_prePrepareMsg->index(), true);
                    RecursiveGuard lock(pbftEngine->m_mutex);
                    pbftEngine->m_cacheProcessor->addExceptionCache(_prePrepareMsg);
                    return;
                }
                auto rotateResult = pbftEngine->checkRotateTransactionValid(
                    _prePrepareMsg, *leaderNodeInfo, _needCheckSignature);
                // verify failed
                if (!_verifyResult || !rotateResult)
                {
                    PBFT_LOG(WARNING)
                        << LOG_DESC("verify proposal failed") << printPBFTMsgInfo(_prePrepareMsg);
                    pbftEngine->m_config->notifySealer(_prePrepareMsg->index(), true);
                    RecursiveGuard lock(pbftEngine->m_mutex);
                    pbftEngine->m_cacheProcessor->addExceptionCache(_prePrepareMsg);
                    return;
                }
                // FIB-129: reset tx flags only after the proposal has passed both signature
                // verification (checked before entering the verify path) and block content
                // verification (checked above). Moving this call earlier would allow a Byzantine
                // leader to trigger tx-flag resets with forged/invalid proposals.
                pbftEngine->m_config->validator()->asyncResetTxsFlag(*block, true);
                // verify success
                RecursiveGuard lock(pbftEngine->m_mutex);
                auto ret = pbftEngine->handlePrePrepareMsg(
                    _prePrepareMsg, false, _generatedFromNewView, false);
                if (!ret)
                {
                    pbftEngine->m_cacheProcessor->addExceptionCache(_prePrepareMsg);
                }
            }
            catch (std::exception const& _e)
            {
                // FIB-132: ensure in-flight entry is removed even on exception
                if (auto pbftEngine = self.lock())
                {
                    pbftEngine->eraseInFlightProposal(_prePrepareMsg);
                }
                PBFT_LOG(WARNING) << LOG_DESC("exception when calls onVerifyFinishedHandler")
                                  << printPBFTMsgInfo(_prePrepareMsg)
                                  << LOG_KV("message", boost::diagnostic_information(_e));
            }
        });
    return true;
}

void PBFTEngine::broadcastPrepareMsg(PBFTMessageInterface::Ptr const& _prePrepareMsg)
{
    auto prepareMsg = m_config->pbftMessageFactory()->populateFrom(PacketType::PreparePacket,
        m_config->pbftMsgDefaultVersion(), m_config->view(), utcTime(), m_config->nodeIndex(),
        _prePrepareMsg->consensusProposal(), m_config->cryptoSuite(), m_config->keyPair());
    prepareMsg->setIndex(_prePrepareMsg->index());
    // add the message to local cache
    m_cacheProcessor->addPrepareCache(prepareMsg);

    auto encodedData = m_config->codec()->encode(prepareMsg, m_config->pbftMsgDefaultVersion());

    PBFT_LOG(DEBUG) << LOG_DESC("PrepareSent") << LOG_KV("index", _prePrepareMsg->index())
                    << LOG_KV("hash", _prePrepareMsg->hash().abridged())
                    << LOG_KV("packetSize", encodedData->size());
    // only broadcast to the consensus nodes
    // FIB-185: hand the owned payload to the front's serial send queue (off this thread); no copy.
    m_config->frontService()->broadcastMessageByOwnedPayload(
        bcos::protocol::NodeType::CONSENSUS_NODE, ModuleID::PBFT, std::move(encodedData));
    // try to precommit the message
    m_cacheProcessor->checkAndPreCommit();
}

CheckResult PBFTEngine::checkPBFTMsg(PBFTMessageInterface::Ptr const& _prepareMsg)
{
    auto result = checkPBFTMsgState(_prepareMsg);
    if (result == CheckResult::INVALID)
    {
        return result;
    }
    if (_prepareMsg->generatedFrom() == m_config->nodeIndex())
    {
        PBFT_LOG(TRACE) << LOG_DESC("checkPrepareMsg: Recv own req")
                        << printPBFTMsgInfo(_prepareMsg);
        return CheckResult::INVALID;
    }
    // check the existence of Pre-Prepare request
    if (m_cacheProcessor->existPrePrepare(_prepareMsg))
    {
        // compare with the local pre-prepare cache
        if (m_cacheProcessor->conflictWithProcessedReq(_prepareMsg))
        {
            return CheckResult::INVALID;
        }
    }
    return checkSignature(_prepareMsg);
}

bool PBFTEngine::handlePrepareMsg(PBFTMessageInterface::Ptr const& _prepareMsg)
{
    ittapi::Report report(
        ittapi::ITT_DOMAINS::instance().PBFT, ittapi::ITT_DOMAINS::instance().PREPARE_MSG);
    PBFT_LOG(TRACE) << LOG_DESC("handlePrepareMsg") << printPBFTMsgInfo(_prepareMsg)
                    << m_config->printCurrentState();
    auto result = checkPBFTMsg(_prepareMsg);
    if (result == CheckResult::INVALID)
    {
        return false;
    }
    if (!checkProposalSignature(_prepareMsg->generatedFrom(), _prepareMsg->consensusProposal()))
    {
        return false;
    }
    m_cacheProcessor->addPrepareCache(_prepareMsg);
    m_cacheProcessor->checkAndPreCommit();
    return true;
}

bool PBFTEngine::handleCommitMsg(PBFTMessageInterface::Ptr const& _commitMsg)
{
    ittapi::Report report(
        ittapi::ITT_DOMAINS::instance().PBFT, ittapi::ITT_DOMAINS::instance().COMMIT_MSG);
    PBFT_LOG(TRACE) << LOG_DESC("handleCommitMsg") << printPBFTMsgInfo(_commitMsg)
                    << m_config->printCurrentState();
    auto result = checkPBFTMsg(_commitMsg);
    if (result == CheckResult::INVALID)
    {
        return false;
    }
    m_cacheProcessor->addCommitReq(_commitMsg);
    m_cacheProcessor->checkAndCommit();
    return true;
}

void PBFTEngine::onTimeout()
{
    // only restart the timer if the node is not exist in the group
    if (!m_config->isConsensusNode())
    {
        m_config->timer()->restart();
        return;
    }
    RecursiveGuard lock(m_mutex);
    if (m_cacheProcessor->tryToApplyCommitQueue())
    {
        PBFT_LOG(INFO) << LOG_DESC("onTimeout: apply proposal to state-machine, restart the timer")
                       << m_config->printCurrentState();
        m_config->timer()->restart();
        return;
    }
    m_cacheProcessor->clearExpiredExecutingProposal();
    // when some proposals are executing, not trigger timeout
    auto executingProposalSize = m_cacheProcessor->executingProposalSize();
    if (executingProposalSize > 0)
    {
        PBFT_LOG(INFO) << LOG_DESC("onTimeout: Proposal is executing, restart the timer")
                       << LOG_KV("executingProposalSize", executingProposalSize)
                       << m_config->printCurrentState();
        m_config->timer()->restart();
        return;
    }
    // the wait that expired is the adjusted one (base timeout scaled by the change cycle), read
    // before triggerTimeout bumps the cycle
    triggerTimeout(true, ViewChangeReason::ConsensusTimeout,
        static_cast<int64_t>(m_config->timer()->adjustTimeout()));
}

void PBFTEngine::triggerTimeout(bool _incTimeout, ViewChangeReason _reason, int64_t _waitedMs)
{
    m_lastViewChangeReason = _reason;
    m_lastViewChangeWaitedMs = _waitedMs;
    auto waitingIndex = m_config->committedProposal()->index() + 1;
    auto fromView = m_config->view();
    m_config->resetTimeoutState(_incTimeout);
    PBFT_LOG(INFO) << LOG_DESC("ViewChangeTriggered")
                   << LOG_KV("reason", viewChangeReasonName(_reason))
                   << LOG_KV("waitingIndex", waitingIndex) << LOG_KV("waitedMs", _waitedMs)
                   << LOG_KV("view", fromView) << LOG_KV("toView", m_config->toView())
                   << LOG_KV("changeCycle", m_config->timer()->changeCycle())
                   << LOG_KV("leaderIdx", m_config->getLeader());
    // clear the viewchange cache
    m_cacheProcessor->removeInvalidViewChange(
        m_config->view(), m_config->committedProposal()->index());
    // notify the latest proposal index to the sync module when timeout to enable
    // syncing
    m_cacheProcessor->notifyCommittedProposalIndex(m_config->committedProposal()->index());
    // broadcast viewchange and try to the new-view phase
    broadcastViewChangeReq();
}

ViewChangeMsgInterface::Ptr PBFTEngine::generateViewChange()
{
    // broadcast the viewChangeReq
    auto committedProposal = m_config->populateCommittedProposal();
    if (committedProposal == nullptr)
    {
        PBFT_LOG(WARNING) << LOG_DESC(
            "broadcastViewChangeReq failed for the "
            "latest storage state has not been loaded.");
    }
    auto viewChangeReq = m_config->pbftMessageFactory()->createViewChangeMsg();
    viewChangeReq->setHash(m_config->committedProposal()->hash());
    viewChangeReq->setIndex(m_config->committedProposal()->index());
    viewChangeReq->setPacketType(PacketType::ViewChangePacket);
    viewChangeReq->setVersion(m_config->pbftMsgDefaultVersion());
    viewChangeReq->setView(m_config->toView());
    viewChangeReq->setTimestamp(utcTime());
    viewChangeReq->setGeneratedFrom(m_config->nodeIndex());
    // set the committed proposal
    viewChangeReq->setCommittedProposal(committedProposal);
    // set prepared proposals
    viewChangeReq->setPreparedProposals(m_cacheProcessor->preCommitCachesWithoutData());
    return viewChangeReq;
}

void PBFTEngine::sendViewChange(bcos::crypto::NodeIDPtr _dstNode)
{
    auto viewChangeReq = generateViewChange();
    // encode and broadcast the viewchangeReq
    auto encodedData = m_config->codec()->encode(viewChangeReq);
    // FIB-185: send off the m_mutex critical section via the owned-payload point-to-point entry
    // (the gateway session-lock acquire runs on the front's send queue, not on the consensus
    // worker)
    m_config->frontService()->sendMessageByNodeIDByOwnedPayload(
        ModuleID::PBFT, std::move(_dstNode), std::move(encodedData));
    // collect the viewchangeReq
    m_cacheProcessor->addViewChangeReq(viewChangeReq);
    auto newViewMsg = m_cacheProcessor->checkAndTryIntoNewView();
    if (newViewMsg)
    {
        reHandlePrePrepareProposals(newViewMsg);
    }
}

void PBFTEngine::sendRecoverResponse(bcos::crypto::NodeIDPtr _dstNode)
{
    auto response = m_config->pbftMessageFactory()->createPBFTMsg();
    response->setPacketType(PacketType::RecoverResponse);
    response->setGeneratedFrom(m_config->nodeIndex());
    response->setView(m_config->view());
    response->setTimestamp(utcTime());
    response->setIndex(m_config->committedProposal()->index());
    auto encodedData = m_config->codec()->encode(response);
    // FIB-185: send off the m_mutex critical section via the owned-payload point-to-point entry
    // (copy _dstNode; it is logged below). The gateway send runs on the front's send queue.
    m_config->frontService()->sendMessageByNodeIDByOwnedPayload(
        ModuleID::PBFT, _dstNode, std::move(encodedData));
    PBFT_LOG(DEBUG) << LOG_DESC("sendRecoverResponse") << LOG_KV("peer", _dstNode->shortHex())
                    << m_config->printCurrentState();
}

void PBFTEngine::broadcastViewChangeReq()
{
    auto viewChangeReq = generateViewChange();
    // encode and broadcast the viewchangeReq
    auto encodedData = m_config->codec()->encode(viewChangeReq);
    // only broadcast to the consensus nodes
    PBFT_LOG(INFO) << LOG_DESC("ViewChangeSent") << LOG_KV("view", m_config->view())
                   << LOG_KV("toView", viewChangeReq->view())
                   << LOG_KV("index", viewChangeReq->index())
                   << LOG_KV("packetSize", encodedData->size());
    // FIB-185: this runs under m_mutex (onTimeout -> triggerTimeout holds it). Hand the owned
    // payload to FrontService::broadcastMessageByOwnedPayload, which enqueues the gateway send
    // onto its serial send queue and returns immediately -- the gateway-session-lock-acquiring send
    // no longer runs on the consensus worker while m_mutex is held (the coupling that wedged
    // consensus under session-teardown churn is decoupled at the FrontService layer), and the owned
    // payload is forwarded without copying. The view-change cache mutations below stay under the
    // lock, unchanged.
    m_config->frontService()->broadcastMessageByOwnedPayload(
        bcos::protocol::NodeType::CONSENSUS_NODE, ModuleID::PBFT, std::move(encodedData));

    // collect the viewchangeReq
    m_cacheProcessor->addViewChangeReq(viewChangeReq);
    auto newViewMsg = m_cacheProcessor->checkAndTryIntoNewView();
    if (newViewMsg)
    {
        reHandlePrePrepareProposals(newViewMsg);
    }
}

bool PBFTEngine::isValidViewChangeMsg(bcos::crypto::NodeIDPtr _fromNode,
    std::shared_ptr<ViewChangeMsgInterface> _viewChangeMsg, bool _shouldCheckSig)
{
    // check the committed-proposal index
    if (_viewChangeMsg->committedProposal()->index() < m_config->committedProposal()->index())
    {
        logViewChangeRejected(bcos::LogLevel::INFO, "stale_index", _viewChangeMsg);
        return false;
    }
    if (_fromNode && !isTimeout())
    {
        PBFT_LOG(INFO) << LOG_DESC("sendRecoverResponse to the node try to trigger viewchange")
                       << LOG_KV("dst", _fromNode->shortHex()) << printPBFTMsgInfo(_viewChangeMsg)
                       << m_config->printCurrentState();
        sendRecoverResponse(_fromNode);
    }
    // check the view
    if ((_viewChangeMsg->view() < m_config->view()) ||
        (_viewChangeMsg->view() + 1 < m_config->toView()))
    {
        if (_fromNode && isTimeout())
        {
            PBFT_LOG(INFO) << LOG_DESC("send viewchange to the node whose view falling behind")
                           << LOG_KV("dst", _fromNode->shortHex())
                           << printPBFTMsgInfo(_viewChangeMsg) << m_config->printCurrentState();
            sendViewChange(_fromNode);
        }
    }
    if (_viewChangeMsg->view() < m_config->view())
    {
        logViewChangeRejected(bcos::LogLevel::DEBUG, "stale_view", _viewChangeMsg);
        return false;
    }
    // check the committed proposal hash
    if (_viewChangeMsg->committedProposal()->index() == m_config->committedProposal()->index() &&
        _viewChangeMsg->committedProposal()->hash() != m_config->committedProposal()->hash())
    {
        logViewChangeRejected(bcos::LogLevel::WARNING, "committed_conflict", _viewChangeMsg,
            std::string(",receivedHash=") + _viewChangeMsg->committedProposal()->hash().abridged() +
                ",localHash=" + m_config->committedProposal()->hash().abridged());
        return false;
    }
    // check the precommitted proposals
    for (const auto& precommitMsg : _viewChangeMsg->preparedProposals())
    {
        if (precommitMsg->view() > _viewChangeMsg->view())
        {
            logViewChangeRejected(bcos::LogLevel::INFO, "prepared_view_invalid", _viewChangeMsg,
                std::string(",propIndex=") + std::to_string(precommitMsg->index()) +
                    ",propView=" + std::to_string(precommitMsg->view()));
            return false;
        }
        if (!m_cacheProcessor->checkPrecommitMsg(precommitMsg))
        {
            logViewChangeRejected(bcos::LogLevel::INFO, "prepared_proposal_invalid", _viewChangeMsg,
                std::string(",propIndex=") + std::to_string(precommitMsg->index()) +
                    ",propHash=" + precommitMsg->hash().abridged());
            return false;
        }
    }
    if (!_shouldCheckSig)
    {
        return true;
    }
    auto ret = checkSignature(_viewChangeMsg);
    if (ret == CheckResult::INVALID)
    {
        logViewChangeRejected(bcos::LogLevel::INFO, "signature", _viewChangeMsg);
        return false;
    }
    return true;
}

bool PBFTEngine::handleViewChangeMsg(ViewChangeMsgInterface::Ptr _viewChangeMsg)
{
    if (!isValidViewChangeMsg(_viewChangeMsg->from(), _viewChangeMsg))
    {
        return false;
    }
    if (!m_config->timeout() && _viewChangeMsg->from())
    {
        sendRecoverResponse(_viewChangeMsg->from());
    }
    m_cacheProcessor->addViewChangeReq(_viewChangeMsg);
    // try to trigger fast view change if receive more than (f+1) valid view
    // change messages whose view is greater than the current view: sends a
    // view-change message for the smallest view in the set, even if its timer has
    // not expired
    auto leaderIndex =
        m_config->leaderIndexInNewViewPeriod(_viewChangeMsg->index() + 1, _viewChangeMsg->index());
    if (_viewChangeMsg->generatedFrom() == leaderIndex ||
        (m_cacheProcessor->getViewChangeWeight(_viewChangeMsg->view()) >
            m_config->maxFaultyQuorum()))
    {
        auto view = m_cacheProcessor->tryToTriggerFastViewChange();
        if (view > 0)
        {
            // trigger timeout to reach fast view change
            triggerTimeout(false, ViewChangeReason::FPlusOneHigherView);
        }
    }
    auto newViewMsg = m_cacheProcessor->checkAndTryIntoNewView();
    if (newViewMsg)
    {
        reHandlePrePrepareProposals(newViewMsg);
        return true;
    }
    return true;
}

bool PBFTEngine::isValidNewViewMsg(std::shared_ptr<NewViewMsgInterface> _newViewMsg)
{
    if (!_newViewMsg)
    {
        return false;
    }
    if (_newViewMsg->view() <= m_config->view() || _newViewMsg->view() >= MaxView)
    {
        logNewViewRejected(bcos::LogLevel::INFO, "stale_view", _newViewMsg);
        return false;
    }
    auto committedProposal = m_config->committedProposal();
    if (!committedProposal)
    {
        return false;
    }
    if (_newViewMsg->index() > committedProposal->index())
    {
        logNewViewRejected(bcos::LogLevel::INFO, "future_index", _newViewMsg,
            std::string(",index=") + std::to_string(_newViewMsg->index()));
        return false;
    }
    if (m_config->consensusNodesNum() == 0 ||
        _newViewMsg->generatedFrom() != m_config->leaderIndexInNewViewPeriod(_newViewMsg->view()))
    {
        logNewViewRejected(bcos::LogLevel::WARNING, "invalid_leader", _newViewMsg);
        return false;
    }
    auto const& viewChangeList = _newViewMsg->viewChangeMsgList();
    if (viewChangeList.size() > m_config->consensusNodesNum())
    {
        logNewViewRejected(bcos::LogLevel::WARNING, "viewchange_invalid", _newViewMsg);
        return false;
    }
    // Verify the outer NewView wrapper signature before processing embedded viewChanges
    // (the embedded prePrepares are unsigned by design; after FIB-124 cross-check below,
    // the bypass of per-item sig checks in reHandlePrePrepareProposals is safe).
    auto ret = checkSignature(_newViewMsg);
    if (ret == CheckResult::INVALID)
    {
        logNewViewRejected(bcos::LogLevel::WARNING, "signature", _newViewMsg);
        return false;
    }
    // Each validator can contribute its voting weight only once, for this view.
    std::unordered_set<IndexType> voters;
    uint64_t weight = 0;
    for (const auto& viewChangeReq : viewChangeList)
    {
        if (!viewChangeReq || viewChangeReq->view() != _newViewMsg->view() ||
            !voters.emplace(viewChangeReq->generatedFrom()).second ||
            !isValidViewChangeMsg(nullptr, viewChangeReq))
        {
            logNewViewRejected(bcos::LogLevel::WARNING, "viewchange_invalid", _newViewMsg,
                std::string(",viewChangeFrom=") +
                    (viewChangeReq ? std::to_string(viewChangeReq->generatedFrom()) : "null"));
            return false;
        }
        auto nodeInfo = m_config->getConsensusNodeByIndex(viewChangeReq->generatedFrom());
        if (!nodeInfo || nodeInfo->voteWeight > std::numeric_limits<uint64_t>::max() - weight)
        {
            logNewViewRejected(bcos::LogLevel::WARNING, "viewchange_invalid", _newViewMsg,
                std::string(",viewChangeFrom=") + std::to_string(viewChangeReq->generatedFrom()));
            return false;
        }
        weight += nodeInfo->voteWeight;
    }
    // TODO: need to ensure the accuracy of local weight parameters
    if (weight < m_config->minRequiredQuorum())
    {
        logNewViewRejected(bcos::LogLevel::WARNING, "insufficient_weight", _newViewMsg,
            std::string(",weight=") + std::to_string(weight) +
                ",minRequiredQuorum=" + std::to_string(m_config->minRequiredQuorum()));
        return false;
    }
    // FIB-124: cross-check the prePrepareList against the bundled viewChange evidence.
    // The dedicated helper mirrors PBFTCacheProcessor::generatePrePrepareMsg so a byzantine
    // new leader cannot substitute prepared proposals from view-changes the receiver has
    // already independently validated above.
    return isValidNewViewPrePrepareList(_newViewMsg);
}

bool PBFTEngine::isValidNewViewPrePrepareList(std::shared_ptr<NewViewMsgInterface> _newViewMsg)
{
    // FIB-124 contract:
    //   Every entry in _newViewMsg->prePrepareList() whose index appears in the union of
    //   preparedProposals across _newViewMsg->viewChangeMsgList() must carry exactly the
    //   hash of the highest-view prepared proposal for that index, and its view must equal
    //   the target view. Indices without viewChange evidence are the new leader's fresh
    //   proposals and are deliberately left for downstream content verification.
    //
    // Embedded prePrepares are unsigned by design (the new leader constructs them via
    // populateFrom() which never calls generateAndSetSignatureData()); security comes
    // from this cross-check plus the outer NewView signature verified by the caller.
    auto const& viewChangeList = _newViewMsg->viewChangeMsgList();
    auto committedIndex = m_config->committedProposal()->index();
    auto toView = _newViewMsg->view();

    // Step 1: collect the union of preparedProposals from the bundled viewChanges, keeping
    // the highest-view proposal per index. Mirrors PBFTCacheProcessor::generatePrePrepareMsg
    // (PBFTCacheProcessor.cpp:584-624) — drift here re-opens FIB-124.
    std::map<BlockNumber, PBFTMessageInterface::Ptr> preparedProposals;
    for (const auto& viewChangeReq : viewChangeList)
    {
        for (const auto& proposal : viewChangeReq->preparedProposals())
        {
            if (proposal->index() <= committedIndex)
            {
                continue;
            }
            if (!preparedProposals.contains(proposal->index()))
            {
                preparedProposals[proposal->index()] = proposal;
                continue;
            }
            auto existing = preparedProposals[proposal->index()];
            // Fatal: two proposals for the same index in the same view with different hash —
            // PBFT safety guarantees at most one prepared value per (index, view), so this
            // indicates a forged or corrupt viewChange bundle.
            if (existing->view() == proposal->view() && existing->hash() != proposal->hash())
                [[unlikely]]
            {
                logNewViewRejected(bcos::LogLevel::WARNING, "conflicting_prepared", _newViewMsg,
                    std::string(",propIndex=") + std::to_string(proposal->index()) +
                        ",existingHash=" + existing->hash().abridged() +
                        ",newHash=" + proposal->hash().abridged());
                return false;
            }
            // Keep the higher-view one.
            if (existing->view() < proposal->view())
            {
                preparedProposals[proposal->index()] = proposal;
            }
        }
    }

    // Step 2: verify each prePrepareList item that has viewChange evidence.
    // NOTE: generatePrePrepareMsg builds the new prePrepare from
    // preparedProposals[i]->consensusProposal() (see PBFTCacheProcessor line ~634),
    // so the justified-hash to compare is justified->consensusProposal()->hash(), NOT
    // justified->hash() (the latter is the outer PBFT-message hash, which the new leader
    // legitimately changes on rebuild).
    for (const auto& prePrepare : _newViewMsg->prePrepareList())
    {
        if (!prePrepare || !prePrepare->consensusProposal())
        {
            logNewViewRejected(bcos::LogLevel::WARNING, "preprepare_invalid", _newViewMsg);
            return false;
        }
        auto ppIndex = prePrepare->consensusProposal()->index();
        auto ppHash = prePrepare->consensusProposal()->hash();
        if (prePrepare->view() != toView)
        {
            // FIB-124
            logNewViewRejected(bcos::LogLevel::WARNING, "preprepare_view_mismatch", _newViewMsg,
                std::string(",ppIndex=") + std::to_string(ppIndex) +
                    ",ppView=" + std::to_string(prePrepare->view()));
            return false;
        }

        if (!preparedProposals.contains(ppIndex))
        {
            // No viewChange evidence for this index: the new leader may propose any block
            // (including an empty-block placeholder from generateEmptyProposal). No hash
            // binding is required here; downstream verifyProposal() runs full content checks.
            continue;
        }

        auto& justified = preparedProposals[ppIndex];
        auto justifiedPropHash = justified->consensusProposal() ?
                                     justified->consensusProposal()->hash() :
                                     justified->hash();
        if (ppHash != justifiedPropHash)
        {
            // FIB-124
            logNewViewRejected(bcos::LogLevel::WARNING, "preprepare_hash_mismatch", _newViewMsg,
                std::string(",ppIndex=") + std::to_string(ppIndex) + ",ppHash=" +
                    ppHash.abridged() + ",justifiedHash=" + justifiedPropHash.abridged());
            return false;
        }
    }
    return true;
}

bool PBFTEngine::deferFutureNewViewMsg(
    NewViewMsgInterface::Ptr _newViewMsg, BlockNumber _localCommittedIndex)
{
    RecursiveGuard lock(m_mutex);
    auto waterMarkLimit = m_config->waterMarkLimit();
    auto maxFutureOffset = waterMarkLimit > 0 ? static_cast<BlockNumber>(2) * waterMarkLimit :
                                                static_cast<BlockNumber>(0);
    if (_localCommittedIndex < 0 || _newViewMsg->index() - _localCommittedIndex > maxFutureOffset)
    {
        logNewViewRejected(bcos::LogLevel::INFO, "future_index", _newViewMsg,
            std::string(",index=") + std::to_string(_newViewMsg->index()));
        return false;
    }

    std::string senderKey = _newViewMsg->from() ?
                                _newViewMsg->from()->hex() :
                                ("#" + std::to_string(_newViewMsg->generatedFrom()));
    PendingNewViewKey key{_newViewMsg->index(), _newViewMsg->view(), senderKey};
    if (m_pendingFutureNewViews.contains(key))
    {
        return true;
    }

    // Enforce per-peer quota first so a single peer cannot evict honest peers' deferred NewViews.
    size_t peerCount = 0;
    auto oldestPeerIt = m_pendingFutureNewViews.end();
    for (auto it = m_pendingFutureNewViews.begin(); it != m_pendingFutureNewViews.end(); ++it)
    {
        if (it->first.senderKey == senderKey)
        {
            if (oldestPeerIt == m_pendingFutureNewViews.end())
            {
                oldestPeerIt = it;
            }
            ++peerCount;
        }
    }
    if (peerCount >= c_maxPendingFutureNewViewsPerPeer &&
        oldestPeerIt != m_pendingFutureNewViews.end())
    {
        m_pendingFutureNewViews.erase(oldestPeerIt);
    }
    while (m_pendingFutureNewViews.size() >= c_maxPendingFutureNewViews)
    {
        m_pendingFutureNewViews.erase(m_pendingFutureNewViews.begin());
    }

    auto targetIndex = _newViewMsg->index();
    auto fromNode = _newViewMsg->from();
    auto targetView = _newViewMsg->view();
    auto fromIdx = _newViewMsg->generatedFrom();
    m_pendingFutureNewViews.emplace(std::move(key), std::move(_newViewMsg));

    PBFT_LOG(INFO) << LOG_DESC("deferFutureNewViewMsg: wait for local committed height")
                   << LOG_KV("targetIndex", targetIndex)
                   << LOG_KV("committedIndex", _localCommittedIndex) << LOG_KV("view", targetView)
                   << LOG_KV("fromIdx", fromIdx)
                   << LOG_KV("pendingSize", m_pendingFutureNewViews.size());

    if (fromNode && (!m_config->nodeID() || fromNode->data() != m_config->nodeID()->data()) &&
        m_logSync && !isSyncingHigher())
    {
        auto startIndex = _localCommittedIndex + 1;
        auto offset = static_cast<size_t>(targetIndex - _localCommittedIndex);
        m_logSync->requestCommittedProposals(fromNode, startIndex, offset);
    }
    return true;
}

void PBFTEngine::tryProcessPendingNewViews()
{
    RecursiveGuard lock(m_mutex);
    if (m_pendingFutureNewViews.empty() || isSyncingHigher())
    {
        return;
    }
    auto committedProposal = m_config->committedProposal();
    if (!committedProposal)
    {
        return;
    }
    auto committedIndex = committedProposal->index();
    auto currentView = m_config->view();

    std::vector<NewViewMsgInterface::Ptr> readyNewViews;
    for (auto it = m_pendingFutureNewViews.begin(); it != m_pendingFutureNewViews.end();)
    {
        if (it->first.view <= currentView)
        {
            it = m_pendingFutureNewViews.erase(it);
            continue;
        }
        if (it->first.index <= committedIndex)
        {
            readyNewViews.push_back(std::move(it->second));
            it = m_pendingFutureNewViews.erase(it);
            continue;
        }
        ++it;
    }
    std::sort(readyNewViews.begin(), readyNewViews.end(),
        [](NewViewMsgInterface::Ptr const& _lhs, NewViewMsgInterface::Ptr const& _rhs) {
            if (_lhs->view() != _rhs->view())
            {
                return _lhs->view() > _rhs->view();
            }
            return _lhs->index() > _rhs->index();
        });
    for (auto& pendingNewView : readyNewViews)
    {
        if (pendingNewView->view() <= m_config->view())
        {
            continue;
        }
        handleNewViewMsg(std::move(pendingNewView));
    }
}

bool PBFTEngine::handleNewViewMsg(NewViewMsgInterface::Ptr _newViewMsg)
{
    RecursiveGuard lock(m_mutex);
    if (!_newViewMsg)
    {
        return false;
    }
    if (_newViewMsg->view() <= m_config->view() || _newViewMsg->view() >= MaxView)
    {
        logNewViewRejected(bcos::LogLevel::INFO, "stale_view", _newViewMsg);
        return false;
    }
    auto committedProposal = m_config->committedProposal();
    if (!committedProposal)
    {
        return false;
    }
    auto localCommittedIndex = committedProposal->index();
    if (_newViewMsg->index() > localCommittedIndex)
    {
        deferFutureNewViewMsg(std::move(_newViewMsg), localCommittedIndex);
        return false;
    }
    if (!isValidNewViewMsg(_newViewMsg))
    {
        return false;
    }
    PBFT_LOG(INFO) << LOG_DESC("NewViewReceived") << LOG_KV("view", _newViewMsg->view())
                   << LOG_KV("fromIdx", _newViewMsg->generatedFrom())
                   << LOG_KV("prePrepareCount", _newViewMsg->prePrepareList().size());
    reHandlePrePrepareProposals(_newViewMsg);
    return true;
}

void PBFTEngine::reachNewView(ViewType _view)
{
    for (auto it = m_pendingFutureNewViews.begin(); it != m_pendingFutureNewViews.end();)
    {
        if (it->first.view <= _view)
        {
            it = m_pendingFutureNewViews.erase(it);
        }
        else
        {
            ++it;
        }
    }
    m_config->resetNewViewState(_view);
    m_cacheProcessor->resetCacheAfterViewChange(
        m_config->view(), m_config->committedProposal()->index());
    // try to preCommit/commit after no-timeout
    m_cacheProcessor->checkAndPreCommit();
    m_cacheProcessor->checkAndCommit();
    // reset the lowWarterMark after reachNewView
    m_config->setLowWaterMark(m_config->progressedIndex());
    PBFT_LOG(INFO) << LOG_DESC("NewViewReached") << LOG_KV("view", m_config->view())
                   << LOG_KV("leaderIdx", m_config->getLeader())
                   << LOG_KV("committedIndex", m_config->committedProposal()->index())
                   << LOG_KV("changeCycle", m_config->timer()->changeCycle())
                   << LOG_KV("lowWaterMark", m_config->lowWaterMark())
                   << LOG_KV("highWaterMark", m_config->highWaterMark());
    // FIB-146 follow-up: dedup state from the previous view has no value after
    // we cross into a new view — drop it to bound long-term memory and avoid
    // stale entries shadowing legitimate first-occurrence msgs in the new view.
    m_pipeline.reset();
    m_cacheProcessor->tryToApplyCommitQueue();
    m_cacheProcessor->tryToCommitStableCheckPoint();
}

void PBFTEngine::reHandlePrePrepareProposals(NewViewMsgInterface::Ptr _newViewReq)
{
    reachNewView(_newViewReq->view());
    // note the sealer to reset after viewchange
    m_config->notifyResetSealing();
    auto const& prePrepareList = _newViewReq->prePrepareList();
    auto maxProposalIndex = m_config->committedProposal()->index();
    auto self = weak_from_this();
    for (const auto& prePrepare : prePrepareList)
    {
        // empty block proposal
        if (!prePrepare->consensusProposal()->data().empty())
        {
            PBFT_LOG(INFO) << LOG_DESC("reHandlePrePrepareProposals: hit the proposal")
                           << printPBFTMsgInfo(prePrepare) << m_config->printCurrentState();
            handlePrePrepareMsg(prePrepare, true, true, false);
            continue;
        }
        if (prePrepare->index() > maxProposalIndex)
        {
            maxProposalIndex = prePrepare->index();
        }
        // hit the cache
        if (m_cacheProcessor->tryToFillProposal(prePrepare))
        {
            PBFT_LOG(INFO) << LOG_DESC(
                                  "reHandlePrePrepareProposals: hit the cache, "
                                  "into prepare phase directly")
                           << printPBFTMsgInfo(prePrepare) << m_config->printCurrentState();
            handlePrePrepareMsg(prePrepare, true, true, false);
            continue;
        }
        // miss the cache, request to from node
        auto from = m_config->getConsensusNodeByIndex(prePrepare->generatedFrom());
        if (!from)
        {
            continue;
        }
        m_logSync->requestPrecommitData(
            from->nodeID, prePrepare, [self](PBFTMessageInterface::Ptr _prePrepare) {
                auto engine = self.lock();
                if (!engine)
                {
                    return;
                }
                PBFT_LOG(INFO) << LOG_DESC(
                                      "reHandlePrePrepareProposals: get the "
                                      "missed proposal and handle now")
                               << printPBFTMsgInfo(_prePrepare)
                               << engine->m_config->printCurrentState();
                RecursiveGuard lock(engine->m_mutex);
                engine->handlePrePrepareMsg(_prePrepare, true, true, false);
            });
    }
    if (!prePrepareList.empty())
    {
        // Note: in case of the reHandled proposals have system transactions, must
        // wait to reseal until all reHandled proposal committed
        m_config->setWaitResealUntil(maxProposalIndex);
        noteSealSkipped(SealSkipReason::WaitReseal, maxProposalIndex + 1, maxProposalIndex);
    }
    else
    {
        m_config->reNotifySealer(maxProposalIndex + 1);
    }
}

void PBFTEngine::finalizeConsensus(LedgerConfig::Ptr _ledgerConfig, bool _syncedBlock)
{
    RecursiveGuard lock(m_mutex);
    // Keep m_ledgerConfig in sync with the freshly-committed block.  Without this,
    // m_ledgerConfig stays at the value loaded by fetchAndUpdateLedgerConfig() at init
    // and is only refreshed on exception paths, leaving readers (e.g. FIB-126 timestamp
    // validation in handlePrePrepareMsg) anchored to a stale parent timestamp.
    *m_ledgerConfig = *_ledgerConfig;
    // try to switch rpbft
    switchToRPBFT(_ledgerConfig);
    // resetConfig after submit the block to ledger
    m_config->resetConfig(_ledgerConfig, _syncedBlock);
    m_cacheProcessor->checkAndCommitStableCheckPoint();
    m_cacheProcessor->tryToApplyCommitQueue();
    // tried to commit the stable checkpoint
    m_cacheProcessor->removeConsensusedCache(m_config->view(), _ledgerConfig->blockNumber());
    m_cacheProcessor->tryToCommitStableCheckPoint();
    // Note: only the consensus-triggered finalize should resetTimer
    // resetTimer will try to trigger-fast-viewchange when the leader disconnected or
    // falling-far-behind
    if (!_syncedBlock)
    {
        m_cacheProcessor->resetTimer();
        m_timer->restart();
    }
    tryProcessPendingNewViews();
}

bool PBFTEngine::handleCheckPointMsg(std::shared_ptr<PBFTMessageInterface> _checkPointMsg)
{
    // check index
    if (_checkPointMsg->index() <= m_config->committedProposal()->index())
    {
        PBFT_LOG(TRACE) << LOG_DESC("handleCheckPointMsg: Invalid expired checkpoint msg")
                        << LOG_KV("committedIndex", m_config->committedProposal()->index())
                        << LOG_KV("recvIndex", _checkPointMsg->index())
                        << LOG_KV("hash", _checkPointMsg->hash().abridged())
                        << m_config->printCurrentState();
        return false;
    }
    if (isSyncingHigher())
    {
        PBFT_LOG(INFO) << LOG_DESC(
                              "handleCheckPointMsg: reject the checkPoint for the node is "
                              "syncing higher block")
                       << LOG_KV("committedIndex", m_config->committedProposal()->index())
                       << LOG_KV("recvIndex", _checkPointMsg->index())
                       << LOG_KV("hash", _checkPointMsg->hash().abridged())
                       << LOG_KV("syncingNum", m_config->syncingHighestNumber())
                       << m_config->printCurrentState();
        return false;
    }
    // check signature
    auto result = checkSignature(_checkPointMsg);
    if (result == CheckResult::INVALID)
    {
        PBFT_LOG(WARNING) << LOG_DESC("handleCheckPointMsg: invalid signature")
                          << printPBFTMsgInfo(_checkPointMsg);
        return false;
    }
    // check the proposal signature
    if (!checkProposalSignature(
            _checkPointMsg->generatedFrom(), _checkPointMsg->consensusProposal()))
    {
        PBFT_LOG(WARNING) << LOG_DESC("handleCheckPointMsg: invalid  proposal signature")
                          << printPBFTMsgInfo(_checkPointMsg);
        return false;
    }
    m_cacheProcessor->addCheckPointMsg(_checkPointMsg);
    m_cacheProcessor->tryToApplyCommitQueue();
    m_cacheProcessor->checkAndCommitStableCheckPoint();
    if (m_cacheProcessor->shouldRequestCheckPoint(_checkPointMsg))
    {
        PBFT_LOG(INFO) << LOG_DESC("request checkPoint proposal")
                       << LOG_KV("checkPointIndex", _checkPointMsg->index())
                       << LOG_KV("checkPointHash", _checkPointMsg->hash().abridged())
                       << m_config->printCurrentState();
        m_logSync->requestCommittedProposals(_checkPointMsg->from(), _checkPointMsg->index(), 1);
    }
    return true;
}

void PBFTEngine::handleRecoverResponse(PBFTMessageInterface::Ptr _recoverResponse)
{
    if (checkSignature(_recoverResponse) == CheckResult::INVALID)
    {
        return;
    }
    m_cacheProcessor->addRecoverReqCache(_recoverResponse);
    m_cacheProcessor->checkAndTryToRecover();
}

void PBFTEngine::handleRecoverRequest(PBFTMessageInterface::Ptr _request)
{
    if (checkSignature(_request) == CheckResult::INVALID)
    {
        return;
    }
    sendRecoverResponse(_request->from());
    PBFT_LOG(INFO) << LOG_DESC("handleRecoverRequest and response current state")
                   << LOG_KV("peer", _request->from()->shortHex()) << m_config->printCurrentState();
}

void PBFTEngine::sendCommittedProposalResponse(
    PBFTProposalList const& _proposalList, SendResponseCallback _sendResponse)
{
    auto pbftMessage = m_config->pbftMessageFactory()->createPBFTMsg();
    pbftMessage->setPacketType(PacketType::CommittedProposalResponse);
    pbftMessage->setProposals(_proposalList);
    auto encodedData = m_config->codec()->encode(pbftMessage);
    _sendResponse(ref(*encodedData));
}

void PBFTEngine::onReceiveCommittedProposalRequest(
    PBFTBaseMessageInterface::Ptr _pbftMsg, SendResponseCallback _sendResponse)
{
    RecursiveGuard l(m_mutex);
    auto pbftRequest = std::dynamic_pointer_cast<PBFTRequestInterface>(_pbftMsg);
    PBFT_LOG(INFO) << LOG_DESC("Receive CommittedProposalRequest")
                   << LOG_KV("fromIndex", pbftRequest->index())
                   << LOG_KV("size", pbftRequest->size());
    // hit the local cache
    auto proposal = m_cacheProcessor->fetchPrecommitProposal(pbftRequest->index());
    if (pbftRequest->size() == 1 && proposal)
    {
        PBFTProposalList proposalList;
        proposalList.emplace_back(proposal);
        sendCommittedProposalResponse(proposalList, _sendResponse);
        return;
    }
    auto self = weak_from_this();
    m_config->storage()->asyncGetCommittedProposals(pbftRequest->index(), pbftRequest->size(),
        [self, pbftRequest, _sendResponse](PBFTProposalListPtr _proposalList) {
            auto engine = self.lock();
            if (!engine)
            {
                return;
            }
            // empty case
            if (!_proposalList || _proposalList->size() == 0)
            {
                PBFT_LOG(DEBUG) << LOG_DESC(
                                       "onReceiveCommittedProposalRequest: miss "
                                       "the expected proposal")
                                << LOG_KV("fromIndex", pbftRequest->index())
                                << LOG_KV("size", pbftRequest->size());
                _sendResponse(bytesConstRef());
                return;
            }
            // hit case
            engine->sendCommittedProposalResponse(*_proposalList, _sendResponse);
        });
}

void PBFTEngine::onReceivePrecommitRequest(
    std::shared_ptr<PBFTBaseMessageInterface> _pbftMessage, SendResponseCallback _sendResponse)
{
    RecursiveGuard l(m_mutex);
    // receive the precommitted proposals request message
    auto pbftRequest = std::dynamic_pointer_cast<PBFTRequestInterface>(_pbftMessage);
    // get the local precommitData
    auto precommitMsg =
        m_cacheProcessor->fetchPrecommitData(pbftRequest->index(), pbftRequest->hash());
    if (!precommitMsg)
    {
        PBFT_LOG(INFO) << LOG_DESC("onReceivePrecommitRequest: miss the requested precommit")
                       << LOG_KV("hash", pbftRequest->hash().abridged())
                       << LOG_KV("index", pbftRequest->index());
        return;
    }
    precommitMsg->setPacketType(PacketType::PreparedProposalResponse);
    auto encodedData = m_config->codec()->encode(precommitMsg);
    // response the precommitData
    _sendResponse(ref(*encodedData));
    PBFT_LOG(INFO) << LOG_DESC("Receive precommitRequest and send response")
                   << LOG_KV("hash", pbftRequest->hash().abridged())
                   << LOG_KV("index", pbftRequest->index());
}

void PBFTEngine::onStableCheckPointCommitFailed(
    Error::Ptr&& _error, PBFTProposalInterface::Ptr _stableProposal)
{
    if (!m_config->asMasterNode())
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "onStableCheckPointCommitFailed: but do nothing for the node-self "
                                 "is not a master node")
                          << printPBFTProposal(_stableProposal) << m_config->printCurrentState();
        return;
    }

    if (_stableProposal->index() <= m_config->committedProposal()->index())
    {
        PBFT_LOG(INFO) << LOG_DESC(
                              "onStableCheckPointCommitFailed: drop the expired stable proposal")
                       << m_config->printCurrentState() << printPBFTProposal(_stableProposal);
        return;
    }
    if (_error->errorCode() == bcos::scheduler::SchedulerError::BlockIsCommitting)
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "onStableCheckPointCommitFailed for BlockIsCommitting: "
                                 "retry to commit again")
                          << m_config->printCurrentState() << printPBFTProposal(_stableProposal);
        // Re-push for retry; Worker timer provides natural backoff.
        RecursiveGuard l(m_mutex);
        m_cacheProcessor->updateStableCheckPointQueue(_stableProposal);
        return;
    }
    if (_error->errorCode() == bcos::scheduler::SchedulerError::InvalidBlocks)
    {
        PBFT_LOG(WARNING) << LOG_DESC(
                                 "onStableCheckPointCommitFailed for InvalidBlocks: "
                                 "fetchAndUpdateLedgerConfig")
                          << m_config->printCurrentState() << printPBFTProposal(_stableProposal);
        fetchAndUpdateLedgerConfig();
        return;
    }
    clearExceptionProposalState(_stableProposal->index());
}

void PBFTEngine::recoverState()
{
    // Note: only replay the PBFT state when all-modules ready
    PBFT_LOG(INFO) << LOG_DESC("fetch PBFT state");
    auto stateProposals = m_config->storage()->loadState(m_config->committedProposal()->index());
    if (stateProposals && stateProposals->size() > 0)
    {
        initState(*stateProposals, m_config->keyPair()->publicKey());
        auto lowWaterMarkIndex = stateProposals->size() - 1;
        auto lowWaterMark = ((*stateProposals)[lowWaterMarkIndex])->index();
        m_config->setLowWaterMark(lowWaterMark + 1);
        PBFT_LOG(INFO) << LOG_DESC("recoverState")
                       << LOG_KV("stateProposals", stateProposals->size())
                       << LOG_KV("lowWaterMark", lowWaterMark)
                       << LOG_KV("highWaterMark", m_config->highWaterMark());
    }
    m_config->timer()->start();
}

void PBFTEngine::clearExceptionProposalState(bcos::protocol::BlockNumber _number)
{
    try
    {
        if (!m_config->asMasterNode())
        {
            PBFT_LOG(INFO) << LOG_DESC(
                "clearExceptionProposalState return directly for the node is the backup node");
            return;
        }
        RecursiveGuard l(m_mutex);
        if (!m_config->committedProposal())
        {
            PBFT_LOG(WARNING) << LOG_DESC(
                "clearExceptionProposalState return directly for the pbft module has not been "
                "inited");
            return;
        }
        // update the ledgerConfig when switch
        fetchAndUpdateLedgerConfig();
        m_config->timer()->restart();
        m_cacheProcessor->resetUnCommittedCacheState(_number);
        m_config->setExpectedCheckPoint(_number);
        m_cacheProcessor->checkAndPreCommit();
        m_cacheProcessor->checkAndCommit();
        m_cacheProcessor->tryToApplyCommitQueue();
        recoverState();
    }
    catch (std::exception const& e)
    {
        PBFT_LOG(WARNING) << LOG_DESC("clearExceptionProposalState exception")
                          << LOG_KV("number", _number)
                          << LOG_KV("msg", boost::diagnostic_information(e));
    }
}

void PBFTEngine::fetchAndUpdateLedgerConfig()
{
    PBFT_LOG(INFO) << LOG_DESC("fetchAndUpdateLedgerConfig");
    task::syncWait(ledger::getLedgerConfig(*m_ledger, *m_ledgerConfig));
    auto& ledgerConfig = m_ledgerConfig;
    PBFT_LOG(INFO) << LOG_DESC("fetchAndUpdateLedgerConfig success")
                   << LOG_KV("blockNumber", ledgerConfig->blockNumber())
                   << LOG_KV("hash", ledgerConfig->hash().abridged())
                   << LOG_KV("maxTxsPerBlock", ledgerConfig->blockTxCountLimit())
                   << LOG_KV("consensusNodeList", ledgerConfig->consensusNodeList().size());
    m_config->resetConfig(ledgerConfig);
}


void PBFTEngine::switchToRPBFT(const LedgerConfig::Ptr& _ledgerConfig)
{
    // switch to rpbft
    if (_ledgerConfig->features().get(ledger::Features::Flag::feature_rpbft) &&
        this->m_config->consensusType() == ledger::ConsensusType::PBFT_TYPE &&
        this->m_config->rpbftConfigTools() == nullptr) [[unlikely]]
    {
        this->m_config->setRPBFTConfigTools(std::make_shared<RPBFTConfigTools>());
    }
}
bool bcos::consensus::PBFTEngine::shouldRotateSealers(protocol::BlockNumber _number) const
{
    if (m_config->rpbftConfigTools() == nullptr)
    {
        return false;
    }
    return m_config->rpbftConfigTools()->shouldRotateSealers(_number);
}
void bcos::consensus::PBFTEngine::setLedger(ledger::LedgerInterface::Ptr ledger)
{
    m_ledger = std::move(ledger);
}

void PBFTEngine::logPrePrepareRejected(bcos::LogLevel _level, std::string_view _reason,
    PBFTMessageInterface::Ptr const& _prePrepareMsg, std::string const& _extra)
{
    PBFT_LOG_DYN(_level) << LOG_DESC("PrePrepareRejected") << LOG_KV("reason", _reason)
                         << LOG_KV("index", _prePrepareMsg->index())
                         << LOG_KV("hash", _prePrepareMsg->hash().abridged())
                         << LOG_KV("view", _prePrepareMsg->view())
                         << LOG_KV("fromIdx", _prePrepareMsg->generatedFrom()) << _extra
                         << m_config->printCurrentState();
}

void PBFTEngine::logViewChangeRejected(bcos::LogLevel _level, std::string_view _reason,
    ViewChangeMsgInterface::Ptr const& _viewChangeMsg, std::string const& _extra)
{
    PBFT_LOG_DYN(_level) << LOG_DESC("ViewChangeRejected") << LOG_KV("reason", _reason)
                         << LOG_KV("toView", _viewChangeMsg->view())
                         << LOG_KV("fromIdx", _viewChangeMsg->generatedFrom())
                         << LOG_KV("index", _viewChangeMsg->index()) << _extra
                         << m_config->printCurrentState();
}

void PBFTEngine::logNewViewRejected(bcos::LogLevel _level, std::string_view _reason,
    NewViewMsgInterface::Ptr const& _newViewMsg, std::string const& _extra)
{
    PBFT_LOG_DYN(_level) << LOG_DESC("NewViewRejected") << LOG_KV("reason", _reason)
                         << LOG_KV("view", _newViewMsg->view())
                         << LOG_KV("fromIdx", _newViewMsg->generatedFrom()) << _extra
                         << m_config->printCurrentState();
}

void PBFTEngine::countReceivedPacket(PacketType _type, size_t _bytes)
{
    auto& stat = m_config->blockStat();
    stat.add(PBFTStatSlot::BytesRecv, _bytes);
    switch (_type)
    {
    case PacketType::PrePreparePacket:
        stat.add(PBFTStatSlot::PrePrepareRecv);
        break;
    case PacketType::PreparePacket:
        stat.add(PBFTStatSlot::PrepareRecv);
        break;
    case PacketType::CommitPacket:
        stat.add(PBFTStatSlot::CommitRecv);
        break;
    case PacketType::CheckPoint:
        stat.add(PBFTStatSlot::CheckpointRecv);
        break;
    case PacketType::ViewChangePacket:
        stat.add(PBFTStatSlot::ViewChangeRecv);
        break;
    default:
        break;
    }
}
