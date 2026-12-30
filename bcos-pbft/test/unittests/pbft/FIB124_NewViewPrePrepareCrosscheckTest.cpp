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
 * @brief Regression test for FIB-124: NewView prePrepareList items must be cross-checked
 *        against the bundled viewChange evidence. A prePrepare whose hash does not match
 *        the highest-view prepared proposal in the viewChange evidence must be rejected.
 * @file FIB124_NewViewPrePrepareCrosscheckTest.cpp
 */
#include "bcos-framework/bcos-framework/testutils/faker/FakeBlock.h"
#include "bcos-framework/bcos-framework/testutils/faker/FakeBlockHeader.h"
#include "test/unittests/pbft/PBFTFixture.h"
#include "test/unittests/protocol/FakePBFTMessage.h"
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/interfaces/crypto/CryptoSuite.h>
#include <bcos-crypto/signature/secp256k1/Secp256k1Crypto.h>
#include <bcos-pbft/pbft/protocol/PB/PBFTMessage.h>
#include <bcos-pbft/pbft/protocol/PB/PBFTNewViewMsg.h>
#include <bcos-pbft/pbft/protocol/PB/PBFTProposal.h>
#include <bcos-pbft/pbft/protocol/PB/PBFTViewChangeMsg.h>
#include <bcos-utilities/testutils/TestPromptFixture.h>
#include <boost/test/unit_test.hpp>

using namespace bcos;
using namespace bcos::consensus;
using namespace bcos::crypto;

namespace bcos
{
namespace test
{

// A thin subclass of FakePBFTEngine that exposes the protected isValidNewViewMsg for testing.
class TestPBFTEngine : public FakePBFTEngine
{
public:
    using Ptr = std::shared_ptr<TestPBFTEngine>;
    explicit TestPBFTEngine(
        PBFTConfig::Ptr _config, boost::asio::io_context& io, bcos::IOServicePool::Ptr pool)
      : FakePBFTEngine(_config, io, std::move(pool))
    {}
    bool testIsValidNewViewMsg(std::shared_ptr<NewViewMsgInterface> _msg)
    {
        return PBFTEngine::isValidNewViewMsg(_msg);
    }
    bool testHandleNewViewMsg(std::shared_ptr<NewViewMsgInterface> _msg)
    {
        return PBFTEngine::handleNewViewMsg(std::move(_msg));
    }
    void testFinalizeConsensus(
        std::shared_ptr<bcos::ledger::LedgerConfig> _ledgerConfig, bool _syncedBlock = false)
    {
        PBFTEngine::finalizeConsensus(std::move(_ledgerConfig), _syncedBlock);
    }
    size_t pendingFutureNewViewSizeForTest()
    {
        RecursiveGuard lock(m_mutex);
        return m_pendingFutureNewViews.size();
    }
};

BOOST_FIXTURE_TEST_SUITE(FIB124NewViewPrePrepareCrosscheckTest, TestPromptFixture)

// FIB-124: A NewView message whose prePrepare for an index WITH viewChange evidence carries
// a DIFFERENT hash must be rejected.  We build the viewChange evidence with the real keypairs
// from the fake consensus cluster so that viewChange signature verification passes, then
// inject a prePrepare with a tampered hash and verify rejection.
BOOST_AUTO_TEST_CASE(testRejectNewViewWithTamperedPrePrepareHash)
{
    auto hashImpl = std::make_shared<Keccak256>();
    auto signatureImpl = std::make_shared<Secp256k1Crypto>();
    auto cryptoSuite = std::make_shared<CryptoSuite>(hashImpl, signatureImpl, nullptr);

    size_t consensusNodeSize = 4;
    size_t currentBlockNumber = 10;
    auto fakerMap =
        createFakers(cryptoSuite, consensusNodeSize, currentBlockNumber, consensusNodeSize);

    auto verifierFaker = fakerMap[0];
    auto verifierConfig = verifierFaker->pbftConfig();

    // Build a TestPBFTEngine backed by the verifier's config.
    auto ioPool = std::make_shared<IOServicePool>(1, "fib124");
    auto testEngine =
        std::make_shared<TestPBFTEngine>(verifierConfig, verifierFaker->ioContext(), ioPool);

    // Advance to a higher view so that isValidNewViewMsg passes the view check.
    ViewType targetView = 1;
    verifierConfig->setView(0);
    verifierConfig->setToView(targetView);

    // The real committed proposal comes from the verifier's ledger state.
    auto rawCommitted = verifierConfig->committedProposal();
    auto committedPropFromConfig = std::make_shared<PBFTProposal>();
    committedPropFromConfig->setIndex(rawCommitted->index());
    committedPropFromConfig->setHash(rawCommitted->hash());

    BlockNumber preparedIndex = currentBlockNumber + 1;
    auto realHash = hashImpl->hash(bytesConstRef("real-block-hash-for-fib124"));

    // Build quorum viewChange messages using the actual consensus node keypairs.
    // Each viewChange carries a prepared proposal for preparedIndex with realHash.
    ViewChangeMsgList viewChangeList;
    size_t quorum = 3;
    for (size_t i = 0; i < quorum; i++)
    {
        auto vc = std::make_shared<PBFTViewChangeMsg>();
        vc->setView(targetView);
        vc->setGeneratedFrom(i);
        vc->setIndex(committedPropFromConfig->index());
        vc->setHash(committedPropFromConfig->hash());
        vc->setCommittedProposal(committedPropFromConfig);
        vc->setTimestamp(utcTime());
        vc->setVersion(1);
        vc->setPacketType(PacketType::ViewChangePacket);

        // Build prepared proposal with realHash; no signature proofs needed because
        // FakeCacheProcessor::checkPrecommitWeight always returns true.
        auto innerProposal = std::make_shared<PBFTProposal>();
        innerProposal->setIndex(preparedIndex);
        innerProposal->setHash(realHash);

        auto inner = std::make_shared<PBFTMessage>();
        inner->setConsensusProposal(innerProposal);
        inner->setIndex(preparedIndex);
        inner->setHash(realHash);
        inner->setView(0);
        inner->setGeneratedFrom(i);
        inner->setTimestamp(utcTime());
        inner->setVersion(1);
        inner->setPacketType(PacketType::PrePreparePacket);
        vc->setPreparedProposals({inner});

        // PBFTViewChangeMsg::encode() ignores cryptoSuite/keyPair; the codec wraps it.
        // Manually simulate the codec signature: encode payload → hash → sign → set.
        auto signerKP = fakerMap[i]->keyPair();
        auto vcPayload = vc->encode(nullptr, nullptr);
        auto vcPayloadHash = cryptoSuite->hashImpl()->hash(*vcPayload);
        auto vcSig = cryptoSuite->signatureImpl()->sign(*signerKP, vcPayloadHash, false);
        vc->setSignatureDataHash(vcPayloadHash);
        vc->setSignatureData(vcSig);
        viewChangeList.push_back(vc);
    }

    // Build a NewView with a prePrepare that carries a TAMPERED hash (not realHash).
    auto tamperedHash = hashImpl->hash(bytesConstRef("tampered-hash-by-attacker"));
    auto tamperedProposal = std::make_shared<PBFTProposal>();
    tamperedProposal->setIndex(preparedIndex);
    tamperedProposal->setHash(tamperedHash);

    auto tamperedPrePrepare = std::make_shared<PBFTMessage>();
    tamperedPrePrepare->setConsensusProposal(tamperedProposal);
    tamperedPrePrepare->setIndex(preparedIndex);
    tamperedPrePrepare->setHash(tamperedHash);
    tamperedPrePrepare->setView(targetView);
    tamperedPrePrepare->setGeneratedFrom(0);
    tamperedPrePrepare->setTimestamp(utcTime());
    tamperedPrePrepare->setVersion(1);
    tamperedPrePrepare->setPacketType(PacketType::PrePreparePacket);

    auto newViewMsg = std::make_shared<PBFTNewViewMsg>();
    newViewMsg->setView(targetView);
    newViewMsg->setGeneratedFrom(0);
    newViewMsg->setIndex(committedPropFromConfig->index());
    newViewMsg->setHash(committedPropFromConfig->hash());
    newViewMsg->setTimestamp(utcTime());
    newViewMsg->setVersion(1);
    newViewMsg->setPacketType(PacketType::NewViewPacket);
    newViewMsg->setViewChangeMsgList(viewChangeList);
    newViewMsg->setPrePrepareList({tamperedPrePrepare});

    // PBFTNewViewMsg::encode ignores crypto params (same as ViewChangeMsg). Sign manually.
    auto leaderKP = fakerMap[0]->keyPair();
    auto nvPayload = newViewMsg->encode(nullptr, nullptr);
    auto nvHash = cryptoSuite->hashImpl()->hash(*nvPayload);
    auto nvSig = cryptoSuite->signatureImpl()->sign(*leaderKP, nvHash, false);
    newViewMsg->setSignatureDataHash(nvHash);
    newViewMsg->setSignatureData(nvSig);

    // The FIB-124 cross-check must reject this NewView (tamperedHash != realHash).
    // We test against `newViewMsg` directly (not re-encoded) to avoid decode issues.
    BOOST_CHECK(!testEngine->testIsValidNewViewMsg(newViewMsg));
}

// FIB-124: The full end-to-end viewchange flow (including NewView) must complete successfully
// after the FIB-124 fix, proving the fix does not break normal consensus recovery.
BOOST_AUTO_TEST_CASE(testViewChangeFLowWithPrecommitProposals)
{
    auto hashImpl = std::make_shared<Keccak256>();
    auto signatureImpl = std::make_shared<Secp256k1Crypto>();
    auto cryptoSuite = std::make_shared<CryptoSuite>(hashImpl, signatureImpl, nullptr);

    size_t consensusNodeSize = 10;
    size_t connectedNodes = 10;
    size_t currentBlockNumber = 11;
    auto fakerMap =
        createFakers(cryptoSuite, consensusNodeSize, currentBlockNumber, connectedNodes);

    BlockNumber expectedProposal = fakerMap[0]->ledger()->blockNumber() + 1;
    IndexType leaderIndex = fakerMap[0]->pbftConfig()->leaderIndex(expectedProposal);
    auto leaderFaker = fakerMap[leaderIndex];

    auto block = fakeBlock(cryptoSuite, leaderFaker, expectedProposal, 10);
    auto blockData = std::make_shared<bytes>();
    block->encode(*blockData);

    BlockNumber futureBlockIndex = expectedProposal + 2;
    IndexType futureLeaderIndex = fakerMap[0]->pbftConfig()->leaderIndex(futureBlockIndex);
    auto futureLeader = fakerMap[futureLeaderIndex];
    auto futureBlock = fakeBlock(cryptoSuite, futureLeader, futureBlockIndex, 10);
    auto futureBlockData = std::make_shared<bytes>();
    futureBlock->encode(*futureBlockData);

    auto blockHeader = block->blockHeader();
    leaderFaker->pbftEngine()->asyncSubmitProposal(
        false, *block, blockHeader->number(), blockHeader->hash(), nullptr);
    auto futureBlockHeader = futureBlock->blockHeader();
    futureLeader->pbftEngine()->asyncSubmitProposal(
        false, *futureBlock, futureBlockHeader->number(), futureBlockHeader->hash(), nullptr);

    for (auto const& kv : fakerMap)
    {
        kv.second->pbftEngine()->executeWorker();
    }
    std::this_thread::sleep_for(std::chrono::seconds(5));

    size_t precommitSize = 5;
    for (size_t i = 0; i < std::min(precommitSize, fakerMap.size()); i++)
    {
        FakeCacheProcessor::Ptr cp = std::dynamic_pointer_cast<FakeCacheProcessor>(
            fakerMap[i]->pbftEngine()->cacheProcessor());
        if (cp->caches().count(expectedProposal))
        {
            auto cache = std::dynamic_pointer_cast<FakePBFTCache>(cp->caches()[expectedProposal]);
            if (cache)
            {
                cache->intoPrecommit();
            }
        }
        if (cp->caches().count(futureBlockIndex))
        {
            auto futureCache =
                std::dynamic_pointer_cast<FakePBFTCache>(cp->caches()[futureBlockIndex]);
            if (futureCache)
            {
                futureCache->intoPrecommit();
            }
        }
    }

    for (size_t i = 0; i < fakerMap.size(); i++)
    {
        fakerMap[i]->pbftConfig()->setConsensusTimeout(1000);
    }

    auto startT = utcTime();
    while (utcTime() - startT <= 10 * 3000)
    {
        bool allDone = true;
        for (size_t i = 0; i < fakerMap.size(); i++)
        {
            fakerMap[i]->pbftEngine()->executeWorkerByRoundbin();
            if (fakerMap[i]->ledger()->blockNumber() < futureBlockIndex)
            {
                allDone = false;
            }
        }
        if (allDone)
        {
            break;
        }
    }

    for (size_t i = 0; i < fakerMap.size(); i++)
    {
        BOOST_CHECK_EQUAL(fakerMap[i]->ledger()->blockNumber(), futureBlockIndex);
    }
}

BOOST_AUTO_TEST_CASE(testNewViewLeaderDedupAndEmbeddedViewChangeDigest)
{
    auto hashImpl = std::make_shared<Keccak256>();
    auto signatureImpl = std::make_shared<Secp256k1Crypto>();
    auto cryptoSuite = std::make_shared<CryptoSuite>(hashImpl, signatureImpl, nullptr);

    size_t consensusNodeSize = 4;
    size_t currentBlockNumber = 10;
    auto fakerMap =
        createFakers(cryptoSuite, consensusNodeSize, currentBlockNumber, consensusNodeSize);

    auto verifierFaker = fakerMap[0];
    auto verifierConfig = verifierFaker->pbftConfig();
    auto ioPool = std::make_shared<IOServicePool>(1, "nvcheck");
    auto testEngine =
        std::make_shared<TestPBFTEngine>(verifierConfig, verifierFaker->ioContext(), ioPool);

    ViewType targetView = 1;
    verifierConfig->setView(0);
    verifierConfig->setToView(targetView);

    auto expectedLeader = verifierConfig->leaderIndexInNewViewPeriod(targetView);
    auto nonLeader = static_cast<IndexType>((expectedLeader + 1) % consensusNodeSize);

    auto rawCommitted = verifierConfig->committedProposal();
    auto committedProp = std::make_shared<PBFTProposal>();
    committedProp->setIndex(rawCommitted->index());
    committedProp->setHash(rawCommitted->hash());

    auto makeSignedViewChange = [&](IndexType signerIdx, ViewType vcView) {
        auto vc = std::make_shared<PBFTViewChangeMsg>();
        vc->setView(vcView);
        vc->setGeneratedFrom(signerIdx);
        vc->setIndex(committedProp->index());
        vc->setHash(committedProp->hash());
        vc->setCommittedProposal(committedProp);
        vc->setTimestamp(utcTime());
        vc->setVersion(verifierConfig->pbftMsgDefaultVersion());
        vc->setPacketType(PacketType::ViewChangePacket);

        auto encoded = fakerMap[signerIdx]->pbftConfig()->codec()->encode(vc);
        auto decoded = std::dynamic_pointer_cast<PBFTViewChangeMsg>(
            verifierConfig->codec()->decode(ref(*encoded)));
        BOOST_REQUIRE(decoded != nullptr);
        return decoded;
    };

    auto encodeAndDecodeNewView = [&](IndexType senderIdx, ViewType nvView,
                                      ViewChangeMsgList const& vcList) {
        auto nv = std::make_shared<PBFTNewViewMsg>();
        nv->setView(nvView);
        nv->setGeneratedFrom(senderIdx);
        nv->setIndex(committedProp->index());
        nv->setHash(committedProp->hash());
        nv->setTimestamp(utcTime());
        nv->setVersion(verifierConfig->pbftMsgDefaultVersion());
        nv->setPacketType(PacketType::NewViewPacket);
        nv->setViewChangeMsgList(vcList);
        nv->setPrePrepareList({});

        auto encoded = fakerMap[senderIdx]->pbftConfig()->codec()->encode(nv);
        auto decoded = std::dynamic_pointer_cast<PBFTNewViewMsg>(
            verifierConfig->codec()->decode(ref(*encoded)));
        BOOST_REQUIRE(decoded != nullptr);
        return decoded;
    };

    // Valid NewView from expected leader with 3 distinct voters passes.
    ViewChangeMsgList validVcs{makeSignedViewChange(0, targetView),
        makeSignedViewChange(1, targetView), makeSignedViewChange(2, targetView)};
    auto validNewView = encodeAndDecodeNewView(expectedLeader, targetView, validVcs);
    BOOST_CHECK(testEngine->testIsValidNewViewMsg(validNewView));

    // Reject NewView sent by a non-leader for targetView.
    auto wrongLeaderNewView = encodeAndDecodeNewView(nonLeader, targetView, validVcs);
    BOOST_CHECK(!testEngine->testIsValidNewViewMsg(wrongLeaderNewView));

    // Reject NewView with view >= MaxView.
    ViewChangeMsgList maxViewVcs{makeSignedViewChange(0, MaxView), makeSignedViewChange(1, MaxView),
        makeSignedViewChange(2, MaxView)};
    auto maxViewLeader = verifierConfig->leaderIndexInNewViewPeriod(MaxView);
    auto maxViewNewView = encodeAndDecodeNewView(maxViewLeader, MaxView, maxViewVcs);
    BOOST_CHECK(!testEngine->testIsValidNewViewMsg(maxViewNewView));

    // Reject duplicate voter entries attempting to reach quorum weight.
    auto vc0 = makeSignedViewChange(0, targetView);
    ViewChangeMsgList dupVcs{vc0, vc0, vc0};
    auto dupNewView = encodeAndDecodeNewView(expectedLeader, targetView, dupVcs);
    BOOST_CHECK(!testEngine->testIsValidNewViewMsg(dupNewView));

    // Reject embedded ViewChange whose payload was modified after signing (stale signatureHash).
    auto tamperedVc = makeSignedViewChange(2, targetView);
    tamperedVc->setTimestamp(tamperedVc->timestamp() + 12345);
    ViewChangeMsgList tamperedVcs{
        makeSignedViewChange(0, targetView), makeSignedViewChange(1, targetView), tamperedVc};
    auto tamperedDigestNewView = encodeAndDecodeNewView(expectedLeader, targetView, tamperedVcs);
    BOOST_CHECK(!testEngine->testIsValidNewViewMsg(tamperedDigestNewView));
}

// Delay receiver's commit across a leader rotation: 4 validators, leaderSwitchPeriod=1,
// targetView=1. Receiver is at committed height 10 (progressedIndex=11, leader=0) while the
// cluster commits height 11 (progressedIndex=12, leader=1) and emits a valid NewView anchored
// at height 11. Verify the receiver defers the future-height NewView, issues
// CommittedProposalRequest catch-up, rejects forged future NewViews after catch-up, and
// processes the valid NewView using locally confirmed state once height 11 commits.
BOOST_AUTO_TEST_CASE(testFutureHeightNewViewDeferredUntilCatchUpAcrossLeaderRotation)
{
    auto hashImpl = std::make_shared<Keccak256>();
    auto signatureImpl = std::make_shared<Secp256k1Crypto>();
    auto cryptoSuite = std::make_shared<CryptoSuite>(hashImpl, signatureImpl, nullptr);

    constexpr size_t consensusNodeSize = 4;
    constexpr size_t currentBlockNumber = 10;
    auto fakerMap =
        createFakers(cryptoSuite, consensusNodeSize, currentBlockNumber, consensusNodeSize);

    auto receiverFaker = fakerMap[0];
    auto receiverConfig = receiverFaker->pbftConfig();
    receiverConfig->setLeaderSwitchPeriod(1);
    receiverConfig->setView(0);
    receiverConfig->setToView(0);

    // Track CommittedProposalRequest messages sent via PBFTLogSync.
    class CatchUpRecordingGateWay : public FakeGateWay
    {
    public:
        explicit CatchUpRecordingGateWay(std::shared_ptr<PBFTCodecInterface> _codec)
          : m_codec(std::move(_codec))
        {}

        void asyncSendMessageByNodeID(int _moduleId, NodeIDPtr _fromNode, NodeIDPtr _nodeId,
            bytesConstRef _data, uint32_t _timeout, CallbackFunc _responseCallback) override
        {
            if (_moduleId == ModuleID::PBFT)
            {
                auto decoded = m_codec->decode(_data);
                if (decoded && decoded->packetType() == PacketType::CommittedProposalRequest)
                {
                    auto req = std::dynamic_pointer_cast<PBFTRequestInterface>(decoded);
                    if (req)
                    {
                        Guard l(m_recordMutex);
                        m_requests.emplace_back(_nodeId, req->index(), req->size());
                    }
                }
            }
            FakeGateWay::asyncSendMessageByNodeID(
                _moduleId, _fromNode, _nodeId, _data, _timeout, std::move(_responseCallback));
        }

        bool hasRequest(NodeIDPtr const& _target, BlockNumber _startIndex, size_t _offset)
        {
            Guard l(m_recordMutex);
            for (auto const& [target, startIndex, offset] : m_requests)
            {
                if (target && _target && target->data() == _target->data() &&
                    startIndex == _startIndex && offset == _offset)
                {
                    return true;
                }
            }
            return false;
        }

    private:
        std::shared_ptr<PBFTCodecInterface> m_codec;
        Mutex m_recordMutex;
        std::vector<std::tuple<NodeIDPtr, BlockNumber, size_t>> m_requests;
    };

    auto recordingGateWay = std::make_shared<CatchUpRecordingGateWay>(receiverConfig->codec());
    receiverFaker->frontService()->setGateWay(recordingGateWay);

    auto ioPool = std::make_shared<IOServicePool>(1, "nvdefer");
    auto testEngine =
        std::make_shared<TestPBFTEngine>(receiverConfig, receiverFaker->ioContext(), ioPool);

    constexpr ViewType targetView = 1;
    constexpr BlockNumber localCommitted = currentBlockNumber;     // 10 -> progressedIndex 11
    constexpr BlockNumber nextCommitted = currentBlockNumber + 1;  // 11 -> progressedIndex 12

    // Verify the exact leader rotation across height 10 -> 11 for view 1 with 4 validators:
    //   local (progressedIndex=11, view=1) -> leader 0
    //   next  (progressedIndex=12, view=1) -> leader 1
    BOOST_REQUIRE_EQUAL(receiverConfig->committedProposal()->index(), localCommitted);
    BOOST_REQUIRE_EQUAL(receiverConfig->leaderIndexInNewViewPeriod(targetView), 0);
    BOOST_REQUIRE_EQUAL(
        receiverConfig->leaderIndexInNewViewPeriod(nextCommitted + 1, targetView), 1);

    auto block11Hash = hashImpl->hash(bytesConstRef("committed-block-11-hash"));
    auto committedProp11 = std::make_shared<PBFTProposal>();
    committedProp11->setIndex(nextCommitted);
    committedProp11->setHash(block11Hash);

    auto makeSignedViewChangeAtHeight = [&](IndexType signerIdx, ViewType vcView,
                                            PBFTProposal::Ptr const& committedProp) {
        auto vc = std::make_shared<PBFTViewChangeMsg>();
        vc->setView(vcView);
        vc->setGeneratedFrom(signerIdx);
        vc->setIndex(committedProp->index());
        vc->setHash(committedProp->hash());
        vc->setCommittedProposal(committedProp);
        vc->setTimestamp(utcTime());
        vc->setVersion(receiverConfig->pbftMsgDefaultVersion());
        vc->setPacketType(PacketType::ViewChangePacket);

        auto encoded = fakerMap[signerIdx]->pbftConfig()->codec()->encode(vc);
        auto decoded = std::dynamic_pointer_cast<PBFTViewChangeMsg>(
            receiverConfig->codec()->decode(ref(*encoded)));
        BOOST_REQUIRE(decoded != nullptr);
        return decoded;
    };

    auto makeSignedNewViewAtHeight = [&](IndexType senderIdx, ViewType nvView,
                                         PBFTProposal::Ptr const& committedProp,
                                         ViewChangeMsgList const& vcList) {
        auto nv = std::make_shared<PBFTNewViewMsg>();
        nv->setView(nvView);
        nv->setGeneratedFrom(senderIdx);
        nv->setIndex(committedProp->index());
        nv->setHash(committedProp->hash());
        nv->setTimestamp(utcTime());
        nv->setVersion(receiverConfig->pbftMsgDefaultVersion());
        nv->setPacketType(PacketType::NewViewPacket);
        nv->setViewChangeMsgList(vcList);
        nv->setPrePrepareList({});

        auto encoded = fakerMap[senderIdx]->pbftConfig()->codec()->encode(nv);
        auto decoded = std::dynamic_pointer_cast<PBFTNewViewMsg>(
            receiverConfig->codec()->decode(ref(*encoded)));
        BOOST_REQUIRE(decoded != nullptr);
        decoded->setFrom(fakerMap[senderIdx]->nodeID());
        return decoded;
    };

    // Valid quorum ViewChanges anchored at committed height 11.
    ViewChangeMsgList height11Vcs{makeSignedViewChangeAtHeight(1, targetView, committedProp11),
        makeSignedViewChangeAtHeight(2, targetView, committedProp11),
        makeSignedViewChangeAtHeight(3, targetView, committedProp11)};

    // Valid NewView from leader 1 for (progressedIndex=12, view=1).
    auto validFutureNewView =
        makeSignedNewViewAtHeight(1, targetView, committedProp11, height11Vcs);
    // Forged future NewView from stale leader 0 (valid at height 10, invalid at height 11).
    auto forgedFutureNewView =
        makeSignedNewViewAtHeight(0, targetView, committedProp11, height11Vcs);
    // Far-future NewView past 2 * waterMarkLimit must be rejected rather than buffered.
    auto farFutureProp = std::make_shared<PBFTProposal>();
    farFutureProp->setIndex(localCommitted + 2 * receiverConfig->waterMarkLimit() + 5);
    farFutureProp->setHash(hashImpl->hash(bytesConstRef("far-future-block")));
    auto farFutureNewView = makeSignedNewViewAtHeight(1, targetView, farFutureProp, height11Vcs);

    // 1. Direct isValidNewViewMsg rejects future-height NewView (cannot validate before catch-up).
    BOOST_CHECK(!testEngine->testIsValidNewViewMsg(validFutureNewView));

    // 2. Far-future NewView is rejected and not buffered.
    BOOST_CHECK(!testEngine->testHandleNewViewMsg(farFutureNewView));
    BOOST_CHECK_EQUAL(testEngine->pendingFutureNewViewSizeForTest(), 0u);

    // 3. Deliver both forged (from 0) and valid (from 1) height-11 NewViews while receiver is
    //    still delayed at height 10. Both are deferred (distinct senders) and trigger catch-up.
    BOOST_CHECK(!testEngine->testHandleNewViewMsg(forgedFutureNewView));
    BOOST_CHECK(!testEngine->testHandleNewViewMsg(validFutureNewView));
    BOOST_CHECK_EQUAL(receiverConfig->view(), 0u);
    BOOST_CHECK_EQUAL(testEngine->pendingFutureNewViewSizeForTest(), 2u);

    // Wait for PBFTLogSync::requestCommittedProposals to post the catch-up request to leader 1.
    auto waitStart = std::chrono::steady_clock::now();
    while (!recordingGateWay->hasRequest(fakerMap[1]->nodeID(), nextCommitted, 1) &&
           std::chrono::steady_clock::now() - waitStart < std::chrono::seconds(2))
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    BOOST_CHECK(recordingGateWay->hasRequest(fakerMap[1]->nodeID(), nextCommitted, 1));

    // 4. First verify that a forged future NewView alone does NOT advance view after catch-up.
    {
        auto fakerMap2 =
            createFakers(cryptoSuite, consensusNodeSize, currentBlockNumber, consensusNodeSize);
        auto rxConfig2 = fakerMap2[0]->pbftConfig();
        rxConfig2->setLeaderSwitchPeriod(1);
        rxConfig2->setView(0);
        auto ioPool2 = std::make_shared<IOServicePool>(1, "nvdefer2");
        auto engine2 =
            std::make_shared<TestPBFTEngine>(rxConfig2, fakerMap2[0]->ioContext(), ioPool2);

        auto prop11_2 = std::make_shared<PBFTProposal>();
        prop11_2->setIndex(nextCommitted);
        prop11_2->setHash(block11Hash);

        ViewChangeMsgList vcs2;
        for (IndexType i = 1; i <= 3; ++i)
        {
            auto vc = std::make_shared<PBFTViewChangeMsg>();
            vc->setView(targetView);
            vc->setGeneratedFrom(i);
            vc->setIndex(prop11_2->index());
            vc->setHash(prop11_2->hash());
            vc->setCommittedProposal(prop11_2);
            vc->setTimestamp(utcTime());
            vc->setVersion(rxConfig2->pbftMsgDefaultVersion());
            vc->setPacketType(PacketType::ViewChangePacket);
            auto enc = fakerMap2[i]->pbftConfig()->codec()->encode(vc);
            auto dec =
                std::dynamic_pointer_cast<PBFTViewChangeMsg>(rxConfig2->codec()->decode(ref(*enc)));
            BOOST_REQUIRE(dec != nullptr);
            vcs2.push_back(dec);
        }
        auto nvWrongLeader = std::make_shared<PBFTNewViewMsg>();
        nvWrongLeader->setView(targetView);
        nvWrongLeader->setGeneratedFrom(0);
        nvWrongLeader->setIndex(prop11_2->index());
        nvWrongLeader->setHash(prop11_2->hash());
        nvWrongLeader->setTimestamp(utcTime());
        nvWrongLeader->setVersion(rxConfig2->pbftMsgDefaultVersion());
        nvWrongLeader->setPacketType(PacketType::NewViewPacket);
        nvWrongLeader->setViewChangeMsgList(vcs2);
        nvWrongLeader->setPrePrepareList({});
        auto encNv = fakerMap2[0]->pbftConfig()->codec()->encode(nvWrongLeader);
        auto decNv =
            std::dynamic_pointer_cast<PBFTNewViewMsg>(rxConfig2->codec()->decode(ref(*encNv)));
        BOOST_REQUIRE(decNv != nullptr);
        decNv->setFrom(fakerMap2[0]->nodeID());

        BOOST_CHECK(!engine2->testHandleNewViewMsg(decNv));
        BOOST_CHECK_EQUAL(engine2->pendingFutureNewViewSizeForTest(), 1u);

        auto caughtUpConfig2 =
            std::make_shared<LedgerConfig>(*fakerMap2[0]->ledger()->ledgerConfig());
        caughtUpConfig2->setBlockNumber(nextCommitted);
        caughtUpConfig2->setHash(block11Hash);
        engine2->testFinalizeConsensus(caughtUpConfig2, false);

        BOOST_CHECK_EQUAL(rxConfig2->committedProposal()->index(), nextCommitted);
        BOOST_CHECK_EQUAL(engine2->pendingFutureNewViewSizeForTest(), 0u);
        BOOST_CHECK_EQUAL(rxConfig2->view(), 0u);
    }

    // 5. Commit height 11 on the delayed receiver via finalizeConsensus().
    //    tryProcessPendingNewViews() revalidates both deferred entries against locally confirmed
    //    progressedIndex=12 and validator set: forged leader 0 fails, valid leader 1 succeeds.
    auto caughtUpConfig = std::make_shared<LedgerConfig>(*receiverFaker->ledger()->ledgerConfig());
    caughtUpConfig->setBlockNumber(nextCommitted);
    caughtUpConfig->setHash(block11Hash);
    testEngine->testFinalizeConsensus(caughtUpConfig, false);

    BOOST_CHECK_EQUAL(receiverConfig->committedProposal()->index(), nextCommitted);
    BOOST_CHECK_EQUAL(receiverConfig->progressedIndex(), nextCommitted + 1);
    BOOST_CHECK_EQUAL(receiverConfig->view(), targetView);
    BOOST_CHECK_EQUAL(testEngine->pendingFutureNewViewSizeForTest(), 0u);

    testEngine->stop();
}

BOOST_AUTO_TEST_SUITE_END()

}  // namespace test
}  // namespace bcos
