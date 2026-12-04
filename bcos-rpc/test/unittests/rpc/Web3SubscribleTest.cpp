/**
 *  Copyright (C) 2024 FISCO BCOS.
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
 * @file Web3SubscribeTest.cpp
 * @author: octopus
 * @date 2025/01/06
 */

#include "../common/RPCFixture.h"
#include <bcos-boostssl/websocket/WsSession.h>
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-rpc/groupmgr/GroupManager.h>
#include <bcos-rpc/web3jsonrpc/Web3JsonRpcImpl.h>
#include <bcos-rpc/web3jsonrpc/Web3Subscribe.h>
#include <bcos-utilities/IOServicePool.h>
#include <boost/test/unit_test.hpp>
using namespace bcos;
using namespace bcos::rpc;
using namespace bcos::crypto;
using namespace bcos::boostssl::ws;

namespace bcos::test
{

// Mock Web3JsonRpcImpl for testing
class MockWeb3JsonRpcImpl : public Web3JsonRpcImpl,
                            public std::enable_shared_from_this<MockWeb3JsonRpcImpl>
{
public:
    using Ptr = std::shared_ptr<MockWeb3JsonRpcImpl>;
    using WeakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>;

    MockWeb3JsonRpcImpl()
      : Web3JsonRpcImpl("test-group", 1000,
            std::make_shared<GroupManager>("test-group", "1", nullptr, nullptr), nullptr, false,
            false)
    {}

    ~MockWeb3JsonRpcImpl() = default;

    // Mock methods that Web3Subscribe might call
    void mockMethod() {}
};

// WsSession is no longer polymorphic, so tests use a real session object.
// Only endPoint()/setEndPoint() are exercised by these tests.
static WsSession::Ptr makeMockWsSession(IOServicePool::Ptr ioServicePool)
{
    auto session = std::make_shared<WsSession>(std::move(ioServicePool));
    session->setEndPoint("127.0.0.1:8080");
    return session;
}

BOOST_FIXTURE_TEST_SUITE(testWeb3Subscribe, RPCFixture)

BOOST_AUTO_TEST_CASE(newHeadsSubscriptionsActivateAfterSendingTheirIds)
{
    auto rpc = std::make_shared<MockWeb3JsonRpcImpl>();
    auto subscriptions = std::make_shared<Web3Subscribe>(rpc);
    rpc->setWeb3Subscribe(subscriptions);
    auto ioPool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioPool);

    auto checkActivation = [&](std::string_view request, std::size_t count) {
        std::vector<std::string> ids;
        rpc->onRPCRequest(request, session, [&](bytes payload, boost::beast::http::status) {
            Json::Value response;
            Json::Reader reader;
            BOOST_REQUIRE(reader.parse(std::string(payload.begin(), payload.end()), response));
            auto checkPending = [&](Json::Value const& item) {
                auto id = item["result"].asString();
                BOOST_REQUIRE(!id.empty());
                BOOST_CHECK_EQUAL(subscriptions->subscriptions().at(id).sequence, 0);
                ids.push_back(std::move(id));
            };
            if (response.isArray())
            {
                for (const auto& item : response)
                {
                    checkPending(item);
                }
            }
            else
            {
                checkPending(response);
            }
        });
        BOOST_REQUIRE_EQUAL(ids.size(), count);
        for (const auto& id : ids)
        {
            BOOST_CHECK_NE(subscriptions->subscriptions().at(id).sequence, 0);
        }
    };

    checkActivation(
        R"({"jsonrpc":"2.0","id":1,"method":"eth_subscribe","params":["newHeads"]})", 1);
    checkActivation(R"([{"jsonrpc":"2.0","id":2,"method":"eth_subscribe","params":["newHeads"]},
                         {"jsonrpc":"2.0","id":3,"method":"eth_subscribe","params":["newHeads"]}])",
        2);
}

BOOST_AUTO_TEST_CASE(pendingSubscriptionCutoffFollowsAcknowledgementAndDisconnect)
{
    auto rpc = std::make_shared<MockWeb3JsonRpcImpl>();
    auto cutoff = std::make_shared<std::atomic<std::uint64_t>>(0);
    auto subscriptions = std::make_shared<Web3Subscribe>(rpc, cutoff);
    rpc->setWeb3Subscribe(subscriptions);
    auto ioPool = std::make_shared<IOServicePool>(1, "web3sub");
    auto firstSession = makeMockWsSession(ioPool);
    auto secondSession = makeMockWsSession(ioPool);
    secondSession->setEndPoint("127.0.0.1:8081");

    auto call = [&](std::string_view request, const WsSession::Ptr& session) {
        auto const cutoffBeforeSend = cutoff->load();
        Json::Value response;
        rpc->onRPCRequest(request, session, [&](bytes payload, boost::beast::http::status) {
            BOOST_CHECK_EQUAL(cutoff->load(), cutoffBeforeSend);
            Json::Reader reader;
            BOOST_REQUIRE(reader.parse(std::string(payload.begin(), payload.end()), response));
        });
        return response;
    };
    auto first = call(
        R"({"jsonrpc":"2.0","id":1,"method":"eth_subscribe","params":["newPendingTransactions"]})",
        firstSession)["result"]
                     .asString();
    BOOST_REQUIRE(!first.empty());
    BOOST_CHECK_EQUAL(cutoff->load(), subscriptions->subscriptions().at(first).sequence);
    auto const invalid = call(
        R"({"jsonrpc":"2.0","id":2,"method":"eth_subscribe","params":["newPendingTransactions",true]})",
        firstSession);
    BOOST_CHECK_EQUAL(invalid["error"]["code"].asInt(), InvalidParams);
    auto const batch = call(
        R"([{"jsonrpc":"2.0","id":3,"method":"eth_subscribe","params":["newHeads"]},
            {"jsonrpc":"2.0","id":4,"method":"eth_subscribe","params":["newPendingTransactions",false]}])",
        secondSession);
    auto heads = batch[0U]["result"].asString();
    auto pending = batch[1U]["result"].asString();
    BOOST_REQUIRE(!heads.empty() && !pending.empty());
    BOOST_CHECK_EQUAL(cutoff->load(), subscriptions->subscriptions().at(pending).sequence);

    subscriptions->onRemoveSubscribeBySession(firstSession);
    BOOST_CHECK_NE(cutoff->load(), 0);
    BOOST_CHECK(!subscriptions->isSubscriptionIdExists(first));
    subscriptions->onRemoveSubscribeBySession(secondSession);
    BOOST_CHECK_EQUAL(cutoff->load(), 0);
    BOOST_CHECK(subscriptions->subscriptions().empty());
}

BOOST_AUTO_TEST_CASE(pendingNotificationsUseBoundedRawFifosAndRecoverAfterClose)
{
    struct QueuedSession : WsSession
    {
        explicit QueuedSession(boost::asio::io_context& transport) : WsSession(nullptr)
        {
            setEndPoint("127.0.0.1:8080");
            setRawMessage(true);
            setMaxWriteMsgSize(4096);
            auto raw = std::make_shared<RawWsStream>(
                boost::beast::websocket::stream<boost::beast::tcp_stream>(transport));
            setWsStreamDelegate(std::make_shared<WsStreamDelegate>(std::move(raw)));
        }

        Json::Value nextFrame()
        {
            BOOST_REQUIRE(!m_writeQueue.empty());
            auto message = m_writeQueue.front();
            m_writeQueue.pop();
            Json::Reader reader;
            Json::Value response;
            BOOST_REQUIRE(reader.parse(
                std::string(message->buffer.begin(), message->buffer.end()), response));
            return response;
        }

        void markDropped() { m_isDrop = true; }
    };

    // Leave the socket pumps queued. Running only the dispatcher gives deterministic FIFO
    // observations and backpressure without network load or a timing dependency.
    boost::asio::io_context transport;
    boost::asio::io_context dispatch;
    boost::asio::any_io_executor executor = boost::asio::make_strand(dispatch);
    auto cutoff = std::make_shared<std::atomic<std::uint64_t>>(0);
    auto rpc = std::make_shared<MockWeb3JsonRpcImpl>();
    auto subscriptions = std::make_shared<Web3Subscribe>(rpc, cutoff, 2, 2);
    rpc->setWeb3Subscribe(subscriptions);
    Json::Value subscribe;
    subscribe["params"].append("newPendingTransactions");
    auto activate = [&](const WsSession::Ptr& session) {
        auto id = subscriptions->onSubscribeRequest(subscribe, session);
        subscriptions->activateSubscriptions({&id, 1});
        return id;
    };
    auto unsubscribe = [&](const WsSession::Ptr& session, const std::string& id) {
        Json::Value request;
        request["params"].append(id);
        return subscriptions->onUnsubscribeRequest(std::move(request), session);
    };
    auto check = [](QueuedSession& session, const std::string& id, const HashType& hash) {
        auto frame = session.nextFrame();
        BOOST_CHECK_EQUAL(frame["jsonrpc"].asString(), "2.0");
        BOOST_CHECK_EQUAL(frame["method"].asString(), "eth_subscription");
        BOOST_CHECK_EQUAL(frame["params"]["subscription"].asString(), id);
        BOOST_CHECK_EQUAL(frame["params"]["result"].asString(), hash.hexPrefixed());
    };
    auto enqueue = [&](const HashType& hash) {
        subscriptions->enqueuePendingTransaction(hash, cutoff->load(), executor);
    };
    auto send = [](const WsSession::Ptr& session) {
        return [session](bytes payload, boost::beast::http::status) {
            return session->asyncSendRawResponse(std::move(payload));
        };
    };
    auto unsubscribeWithReply = [&](const WsSession::Ptr& session, const std::string& id) {
        Json::Value request;
        request["jsonrpc"] = "2.0";
        request["id"] = 1;
        request["method"] = "eth_unsubscribe";
        request["params"].append(id);
        rpc->onWebSocketRequest(request.toStyledString(), session, send(session));
    };
    auto drain = [&] {
        dispatch.restart();
        BOOST_CHECK_EQUAL(dispatch.run(), 1U);
    };
    auto const a = bcos::crypto::keccak256Hash(bcos::ref(bcos::bytes{1}));
    auto const b = bcos::crypto::keccak256Hash(bcos::ref(bcos::bytes{2}));
    auto const c = bcos::crypto::keccak256Hash(bcos::ref(bcos::bytes{3}));

    auto old = std::make_shared<QueuedSession>(transport);
    auto peer = std::make_shared<QueuedSession>(transport);
    auto oldId = activate(old);
    enqueue(a);
    auto peerId = activate(peer);
    enqueue(b);
    drain();
    check(*old, oldId, a);
    check(*old, oldId, b);
    check(*peer, peerId, b);
    BOOST_CHECK_EQUAL(peer->writeQueueSize(), 0U);
    BOOST_CHECK(!unsubscribe(peer, oldId));
    old->markDropped();
    subscriptions->onRemoveSubscribeBySession(old);
    BOOST_CHECK(!subscriptions->isSubscriptionIdExists(oldId));
    BOOST_CHECK(subscriptions->isSubscriptionIdExists(peerId));
    BOOST_CHECK_THROW(activate(old), JsonRpcException);

    // The third event overruns the dispatch FIFO. A later subscription is unaffected.
    enqueue(a);
    enqueue(b);
    enqueue(c);
    auto later = std::make_shared<QueuedSession>(transport);
    auto laterId = activate(later);
    drain();
    BOOST_CHECK(peer->isClosing());
    BOOST_CHECK(!subscriptions->isSubscriptionIdExists(peerId));
    BOOST_CHECK(!later->isClosing());
    BOOST_CHECK_EQUAL(later->writeQueueSize(), 0U);

    // Two notifications fit in this socket's FIFO while the transport remains paused.
    enqueue(a);
    enqueue(b);
    drain();
    enqueue(c);
    drain();
    BOOST_CHECK(later->isClosing());
    BOOST_CHECK_EQUAL(later->writeQueueSize(), 2U);
    check(*later, laterId, a);
    check(*later, laterId, b);
    BOOST_CHECK_EQUAL(cutoff->load(), 0U);

    auto reconnected = std::make_shared<QueuedSession>(transport);
    auto id = activate(reconnected);
    enqueue(c);
    drain();
    unsubscribeWithReply(reconnected, id);
    check(*reconnected, id, c);
    BOOST_CHECK(reconnected->nextFrame()["result"].asBool());
    BOOST_CHECK_EQUAL(reconnected->writeQueueSize(), 0U);
    BOOST_CHECK_EQUAL(cutoff->load(), 0U);
    id = activate(reconnected);
    enqueue(a);
    unsubscribeWithReply(reconnected, id);
    id = activate(reconnected);
    drain();
    BOOST_CHECK(reconnected->nextFrame()["result"].asBool());
    BOOST_CHECK_EQUAL(reconnected->writeQueueSize(), 0U);

    // An overflowing old subscription cannot close the same socket after it re-subscribes.
    enqueue(a);
    enqueue(b);
    enqueue(c);
    BOOST_CHECK(unsubscribe(reconnected, id));
    id = activate(reconnected);
    drain();
    BOOST_CHECK(!reconnected->isClosing());
    BOOST_CHECK_EQUAL(reconnected->writeQueueSize(), 0U);
    enqueue(b);
    drain();
    check(*reconnected, id, b);
    BOOST_CHECK(unsubscribe(reconnected, id));

    // A normal mixed batch can exceed a small frame limit. The actual raw enqueue reports
    // failure and the unconfirmed ID must disappear rather than activating without an ACK.
    boost::asio::io_context ackTransport;
    auto ackSession = std::make_shared<QueuedSession>(ackTransport);
    ackSession->setMaxWriteMsgSize(96);
    bool senderCalled = false;
    rpc->onWebSocketRequest(
        R"([{"jsonrpc":"2.0","id":2,"method":"eth_subscribe","params":["newPendingTransactions"]},
            {"jsonrpc":"2.0","id":3,"method":"web3_clientVersion","params":[]}])",
        ackSession, [&](bytes payload, boost::beast::http::status status) {
            senderCalled = true;
            BOOST_CHECK_GT(payload.size(), 96U);
            Json::Reader reader;
            Json::Value response;
            BOOST_REQUIRE(reader.parse(std::string(payload.begin(), payload.end()), response));
            BOOST_REQUIRE_EQUAL(response.size(), 2U);
            BOOST_CHECK(response[0U]["result"].isString());
            BOOST_CHECK(response[1U]["result"].isString());
            return send(ackSession)(std::move(payload), status);
        });
    BOOST_CHECK(!senderCalled);
    BOOST_CHECK_EQUAL(ackTransport.poll_one(), 1U);
    BOOST_CHECK(senderCalled);
    BOOST_CHECK_EQUAL(ackSession->writeQueueSize(), 0U);
    BOOST_CHECK_EQUAL(cutoff->load(), 0U);
    BOOST_CHECK(subscriptions->subscriptions().empty());
    BOOST_CHECK(subscriptions->endpoint2SubscriptionIds().empty());

    ackTransport.restart();
    ackSession->setMaxWriteMsgSize(4096);
    rpc->onWebSocketRequest(
        R"({"jsonrpc":"2.0","id":4,"method":"eth_subscribe","params":["newPendingTransactions"]})",
        ackSession, send(ackSession));
    BOOST_CHECK_EQUAL(ackSession->writeQueueSize(), 0U);
    BOOST_CHECK_EQUAL(cutoff->load(), 0U);
    // Run the ACK handler only. The next handler on this executor may consume the ACK.
    BOOST_CHECK_EQUAL(ackTransport.poll_one(), 1U);
    BOOST_CHECK_NE(cutoff->load(), 0U);
    auto recovered = ackSession->nextFrame()["result"].asString();
    BOOST_REQUIRE(!recovered.empty());
    BOOST_CHECK_EQUAL(cutoff->load(), subscriptions->subscriptions().at(recovered).sequence);
    BOOST_CHECK(unsubscribe(ackSession, recovered));
    BOOST_CHECK_EQUAL(cutoff->load(), 0U);
    BOOST_CHECK(subscriptions->subscriptions().empty());
}

BOOST_AUTO_TEST_CASE(testIsSubscribeRequest)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);

    // Test valid subscribe methods
    BOOST_CHECK(web3Subscribe->isSubscribeRequest("eth_subscribe"));
    BOOST_CHECK(web3Subscribe->isSubscribeRequest("eth_unsubscribe"));

    // Test invalid methods
    BOOST_CHECK(!web3Subscribe->isSubscribeRequest("eth_getBlockByNumber"));
    BOOST_CHECK(!web3Subscribe->isSubscribeRequest("eth_sendTransaction"));
    BOOST_CHECK(!web3Subscribe->isSubscribeRequest(""));
    BOOST_CHECK(!web3Subscribe->isSubscribeRequest("subscribe"));
    BOOST_CHECK(!web3Subscribe->isSubscribeRequest("unsubscribe"));
}

BOOST_AUTO_TEST_CASE(testGenerateSubscriptionId)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);

    // Test that subscription IDs are generated and are unique
    std::string id1 = web3Subscribe->generateSubscriptionId();
    std::string id2 = web3Subscribe->generateSubscriptionId();
    std::string id3 = web3Subscribe->generateSubscriptionId();

    BOOST_CHECK(!id1.empty());
    BOOST_CHECK(!id2.empty());
    BOOST_CHECK(!id3.empty());

    BOOST_CHECK_NE(id1, id2);
    BOOST_CHECK_NE(id1, id3);
    BOOST_CHECK_NE(id2, id3);

    // Test that IDs are hexadecimal strings
    BOOST_CHECK(id1.substr(0, 2) == "0x");
    BOOST_CHECK(id2.substr(0, 2) == "0x");
    BOOST_CHECK(id3.substr(0, 2) == "0x");
    BOOST_CHECK(id1.substr(2).find_first_not_of("0123456789abcdef") == std::string::npos);
    BOOST_CHECK(id2.substr(2).find_first_not_of("0123456789abcdef") == std::string::npos);
    BOOST_CHECK(id3.substr(2).find_first_not_of("0123456789abcdef") == std::string::npos);
}


BOOST_AUTO_TEST_CASE(testOnHttpSubscribeRequest)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);

    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);

    // Create mock session
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioServicePool);

    auto mockSession = makeMockWsSession(ioServicePool);

    int id = 111;
    // Test newHeads subscription
    Json::Value request;
    request["jsonrpc"] = "2.0";
    request["id"] = id;
    request["method"] = "eth_subscribe";
    request["params"] = Json::Value(Json::arrayValue);
    request["params"].append("newHeads");

    std::string strRequest =
        "{\"jsonrpc\":  \"2.0\",  \"id\":  111,  \"method\":  \"eth_subscribe\",  \"params\":  "
        "[\"newHeads\"]}";

    Json::Value requestJson;
    Json::Reader reader;
    BOOST_CHECK(reader.parse(strRequest, requestJson));
    std::string strRequest1 = requestJson.toStyledString();
    BOOST_CHECK(strRequest1 == request.toStyledString());

    bcos::bytes respBytes1;
    auto sender = [&respBytes1](
                      bcos::bytes bytes, boost::beast::http::status) { respBytes1 = bytes; };

    mockWeb3JsonRpcImpl->onRPCRequest(request.toStyledString(), nullptr, sender);

    Json::Value responseJson;
    // Json::Reader reader;
    BOOST_CHECK(reader.parse(std::string(respBytes1.begin(), respBytes1.end()), responseJson));

    std::cout << "responseJson: " << responseJson.toStyledString() << std::endl;

    BOOST_CHECK(responseJson.isMember("jsonrpc"));
    BOOST_CHECK(responseJson["jsonrpc"].asString() == "2.0");
    BOOST_CHECK(responseJson.isMember("id"));
    BOOST_CHECK(responseJson["id"].asInt() == id);
    BOOST_CHECK(responseJson.isMember("error"));
    BOOST_CHECK(responseJson["error"]["code"].asInt() == -32600);
    BOOST_CHECK(responseJson["error"]["message"].asString() ==
                "Subscribe request only support websocket protocol");
    // Test pending transactions subscription
}

BOOST_AUTO_TEST_CASE(testOnSubscribeRequest)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);

    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);

    // Create mock session
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioServicePool);

    auto mockSession = makeMockWsSession(ioServicePool);

    int id = 111;
    // Test newHeads subscription
    Json::Value request;
    request["jsonrpc"] = "2.0";
    request["id"] = id;
    request["method"] = "eth_subscribe";
    request["params"] = Json::Value(Json::arrayValue);
    request["params"].append("newHeads");

    std::string strRequest =
        "{\"jsonrpc\":  \"2.0\",  \"id\":  111,  \"method\":  \"eth_subscribe\",  \"params\":  "
        "[\"newHeads\"]}";

    Json::Value requestJson;
    Json::Reader reader;
    BOOST_CHECK(reader.parse(strRequest, requestJson));
    std::string strRequest1 = requestJson.toStyledString();
    BOOST_CHECK(strRequest1 == request.toStyledString());

    bcos::bytes respBytes1;
    auto sender = [&respBytes1](
                      bcos::bytes bytes, boost::beast::http::status) { respBytes1 = bytes; };

    mockWeb3JsonRpcImpl->onRPCRequest(request.toStyledString(), mockSession, sender);

    Json::Value responseJson;
    // Json::Reader reader;
    BOOST_CHECK(reader.parse(std::string(respBytes1.begin(), respBytes1.end()), responseJson));

    BOOST_CHECK(responseJson.isMember("jsonrpc"));
    BOOST_CHECK(responseJson["jsonrpc"].asString() == "2.0");
    BOOST_CHECK(responseJson.isMember("id"));
    BOOST_CHECK(responseJson["id"].asInt() == id);
    BOOST_CHECK(responseJson.isMember("result"));
    BOOST_CHECK(!responseJson["result"].asString().empty());

    BOOST_CHECK(web3Subscribe->endpoint2SubscriptionIds().contains(mockSession->endPoint()));
    BOOST_CHECK(web3Subscribe->subscriptions().contains(responseJson["result"].asString()));
    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(responseJson["result"].asString()));

    // Test pending transactions subscription
    Json::Value request2;
    request2["jsonrpc"] = "2.0";
    request2["id"] = 2;
    request2["method"] = "eth_subscribe";
    request2["params"] = Json::Value(Json::arrayValue);
    request2["params"].append("newPendingTransactions");

    bcos::bytes respBytes2;
    auto sender2 = [&respBytes2](
                       bcos::bytes bytes, boost::beast::http::status) { respBytes2 = bytes; };

    mockWeb3JsonRpcImpl->onRPCRequest(request2.toStyledString(), mockSession, sender2);

    Json::Value responseJson2;
    BOOST_CHECK(reader.parse(std::string(respBytes2.begin(), respBytes2.end()), responseJson2));
    BOOST_CHECK(responseJson2.isMember("error"));
    BOOST_CHECK(responseJson2["error"]["code"].asInt() == -32600);
    BOOST_CHECK(responseJson2["error"]["message"].asString() == "Unsupported eth_subscribe method");
}

BOOST_AUTO_TEST_CASE(testOnSubscribeNewHeads)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);
    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);

    // Create mock session
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioServicePool);

    int id = 123;
    Json::Value request;
    request["jsonrpc"] = "2.0";
    request["id"] = id;
    request["method"] = "eth_subscribe";
    request["params"] = Json::Value(Json::arrayValue);
    request["params"].append("newHeads");

    bcos::bytes respBytes;
    auto sender = [&respBytes](
                      bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes; };

    mockWeb3JsonRpcImpl->onRPCRequest(request.toStyledString(), session, sender);

    Json::Value responseJson;
    Json::Reader reader;
    BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));

    BOOST_CHECK(responseJson.isMember("jsonrpc"));
    BOOST_CHECK(responseJson["jsonrpc"].asString() == "2.0");
    BOOST_CHECK(responseJson.isMember("id"));
    BOOST_CHECK(responseJson["id"].asInt() == id);
    BOOST_CHECK(responseJson.isMember("result"));
    BOOST_CHECK(!responseJson["result"].asString().empty());

    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(responseJson["result"].asString()));
}

BOOST_AUTO_TEST_CASE(testOnUnsubscribeRequest)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);
    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);


    std::string subscriptionId1;
    std::string subscriptionId2;
    std::string subscriptionId3;
    std::string subscriptionId4;

    // Create mock session
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    // auto session = makeMockWsSession(ioServicePool);

    auto session1 = makeMockWsSession(ioServicePool);
    session1->setEndPoint("127.0.0.1:8080");
    auto session2 = makeMockWsSession(ioServicePool);
    session2->setEndPoint("127.0.0.1:8081");

    Json::Reader reader;

    const auto& newHeads2Session = web3Subscribe->subscriptions();
    const auto& endpoint2SubscriptionIds = web3Subscribe->endpoint2SubscriptionIds();
    BOOST_CHECK(newHeads2Session.empty());
    BOOST_CHECK(endpoint2SubscriptionIds.empty());

    {
        // Subscribe1 with session1
        Json::Value request1;
        request1["jsonrpc"] = "2.0";
        request1["id"] = 1;
        request1["method"] = "eth_subscribe";
        request1["params"] = Json::Value(Json::arrayValue);
        request1["params"].append("newHeads");

        bcos::bytes respBytes1;
        auto sender1 = [&respBytes1](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes1 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request1.toStyledString(), session1, sender1);

        Json::Value responseJson1;

        BOOST_CHECK(reader.parse(std::string(respBytes1.begin(), respBytes1.end()), responseJson1));
        subscriptionId1 = responseJson1["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId1));
    }

    {
        // Subscribe2 with session2
        Json::Value request2;
        request2["jsonrpc"] = "2.0";
        request2["id"] = 2;
        request2["method"] = "eth_subscribe";
        request2["params"] = Json::Value(Json::arrayValue);
        request2["params"].append("newHeads");

        bcos::bytes respBytes2;
        auto sender2 = [&respBytes2](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes2 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request2.toStyledString(), session2, sender2);

        Json::Value responseJson2;
        BOOST_CHECK(reader.parse(std::string(respBytes2.begin(), respBytes2.end()), responseJson2));
        subscriptionId2 = responseJson2["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId2));
    }

    {
        // Subscribe3 with session1
        Json::Value request3;
        request3["jsonrpc"] = "2.0";
        request3["id"] = 3;
        request3["method"] = "eth_subscribe";
        request3["params"] = Json::Value(Json::arrayValue);
        request3["params"].append("newHeads");

        bcos::bytes respBytes3;
        auto sender3 = [&respBytes3](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes3 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request3.toStyledString(), session1, sender3);
        Json::Value responseJson3;
        BOOST_CHECK(reader.parse(std::string(respBytes3.begin(), respBytes3.end()), responseJson3));
        subscriptionId3 = responseJson3["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId3));
    }

    {
        // Subscribe4 with session2
        Json::Value request4;
        request4["jsonrpc"] = "2.0";
        request4["id"] = 4;
        request4["method"] = "eth_subscribe";
        request4["params"] = Json::Value(Json::arrayValue);
        request4["params"].append("newHeads");

        bcos::bytes respBytes4;
        auto sender4 = [&respBytes4](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes4 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request4.toStyledString(), session2, sender4);
        Json::Value responseJson4;
        BOOST_CHECK(reader.parse(std::string(respBytes4.begin(), respBytes4.end()), responseJson4));
        subscriptionId4 = responseJson4["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId4));
    }

    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId1));
    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId2));
    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId3));
    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId4));

    BOOST_CHECK(newHeads2Session.size() == 4);
    BOOST_CHECK(newHeads2Session.contains(subscriptionId1));
    BOOST_CHECK(newHeads2Session.contains(subscriptionId2));
    BOOST_CHECK(newHeads2Session.contains(subscriptionId3));
    BOOST_CHECK(newHeads2Session.contains(subscriptionId4));

    BOOST_CHECK(endpoint2SubscriptionIds.size() == 2);
    BOOST_CHECK(endpoint2SubscriptionIds.contains(session1->endPoint()));
    BOOST_CHECK(endpoint2SubscriptionIds.contains(session2->endPoint()));

    {
        // unsubscribe subscription1
        Json::Value unsubscribeRequest;
        unsubscribeRequest["jsonrpc"] = "2.0";
        unsubscribeRequest["id"] = 2;
        unsubscribeRequest["method"] = "eth_unsubscribe";
        unsubscribeRequest["params"] = Json::Value(Json::arrayValue);
        unsubscribeRequest["params"].append(subscriptionId1);

        bcos::bytes respBytes;
        auto sender = [&respBytes](
                          bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes; };

        mockWeb3JsonRpcImpl->onRPCRequest(unsubscribeRequest.toStyledString(), session1, sender);

        Json::Value responseJson;
        BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));
        BOOST_CHECK(!responseJson.isMember("error"));
        BOOST_CHECK(responseJson["result"].asBool());

        BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId1));

        BOOST_CHECK(newHeads2Session.size() == 3);
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId1));
        BOOST_CHECK(newHeads2Session.contains(subscriptionId2));
        BOOST_CHECK(newHeads2Session.contains(subscriptionId3));
        BOOST_CHECK(newHeads2Session.contains(subscriptionId4));

        BOOST_CHECK(endpoint2SubscriptionIds.size() == 2);
        BOOST_CHECK(endpoint2SubscriptionIds.contains(session1->endPoint()));
        BOOST_CHECK(endpoint2SubscriptionIds.contains(session2->endPoint()));
    }

    {
        // unsubscribe subscription2
        Json::Value unsubscribeRequest;
        unsubscribeRequest["jsonrpc"] = "2.0";
        unsubscribeRequest["id"] = 2;
        unsubscribeRequest["method"] = "eth_unsubscribe";
        unsubscribeRequest["params"] = Json::Value(Json::arrayValue);
        unsubscribeRequest["params"].append(subscriptionId2);

        bcos::bytes respBytes;
        auto sender = [&respBytes](
                          bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes; };

        mockWeb3JsonRpcImpl->onRPCRequest(unsubscribeRequest.toStyledString(), session2, sender);

        Json::Value responseJson;
        BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));
        BOOST_CHECK(!responseJson.isMember("error"));
        BOOST_CHECK(responseJson["result"].asBool());

        BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId2));

        BOOST_CHECK(newHeads2Session.size() == 2);
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId1));
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId2));
        BOOST_CHECK(newHeads2Session.contains(subscriptionId3));
        BOOST_CHECK(newHeads2Session.contains(subscriptionId4));

        BOOST_CHECK(endpoint2SubscriptionIds.size() == 2);
        BOOST_CHECK(endpoint2SubscriptionIds.contains(session1->endPoint()));
        BOOST_CHECK(endpoint2SubscriptionIds.contains(session2->endPoint()));
    }

    {
        // unsubscribe subscription3
        Json::Value unsubscribeRequest;
        unsubscribeRequest["jsonrpc"] = "2.0";
        unsubscribeRequest["id"] = 2;
        unsubscribeRequest["method"] = "eth_unsubscribe";
        unsubscribeRequest["params"] = Json::Value(Json::arrayValue);
        unsubscribeRequest["params"].append(subscriptionId3);

        bcos::bytes respBytes;
        auto sender = [&respBytes](
                          bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes; };

        mockWeb3JsonRpcImpl->onRPCRequest(unsubscribeRequest.toStyledString(), session1, sender);

        Json::Value responseJson;
        BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));
        BOOST_CHECK(!responseJson.isMember("error"));
        BOOST_CHECK(responseJson["result"].asBool());

        BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId3));

        BOOST_CHECK(newHeads2Session.size() == 1);
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId1));
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId2));
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId3));
        BOOST_CHECK(newHeads2Session.contains(subscriptionId4));

        BOOST_CHECK(endpoint2SubscriptionIds.size() == 1);
        BOOST_CHECK(!endpoint2SubscriptionIds.contains(session1->endPoint()));
        BOOST_CHECK(endpoint2SubscriptionIds.contains(session2->endPoint()));
    }

    {
        // unsubscribe subscription4
        Json::Value unsubscribeRequest;
        unsubscribeRequest["jsonrpc"] = "2.0";
        unsubscribeRequest["id"] = 2;
        unsubscribeRequest["method"] = "eth_unsubscribe";
        unsubscribeRequest["params"] = Json::Value(Json::arrayValue);
        unsubscribeRequest["params"].append(subscriptionId4);

        bcos::bytes respBytes;
        auto sender = [&respBytes](
                          bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes; };

        mockWeb3JsonRpcImpl->onRPCRequest(unsubscribeRequest.toStyledString(), session2, sender);

        Json::Value responseJson;
        BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));
        BOOST_CHECK(!responseJson.isMember("error"));
        BOOST_CHECK(responseJson["result"].asBool());

        BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId4));

        BOOST_CHECK(newHeads2Session.size() == 0);
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId1));
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId2));
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId3));
        BOOST_CHECK(!newHeads2Session.contains(subscriptionId4));

        BOOST_CHECK_EQUAL(endpoint2SubscriptionIds.size(), 0);
        BOOST_CHECK(!endpoint2SubscriptionIds.contains(session1->endPoint()));
        BOOST_CHECK(!endpoint2SubscriptionIds.contains(session2->endPoint()));
    }

    {
        // unsubscribe subscription1 with session1 again
        Json::Value unsubscribeRequest;
        unsubscribeRequest["jsonrpc"] = "2.0";
        unsubscribeRequest["id"] = 2;
        unsubscribeRequest["method"] = "eth_unsubscribe";
        unsubscribeRequest["params"] = Json::Value(Json::arrayValue);
        unsubscribeRequest["params"].append(subscriptionId1);

        bcos::bytes respBytes2;
        auto sender2 = [&respBytes2](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes2 = bytes; };

        mockWeb3JsonRpcImpl->onRPCRequest(unsubscribeRequest.toStyledString(), session1, sender2);

        Json::Value responseJson2;
        BOOST_CHECK(reader.parse(std::string(respBytes2.begin(), respBytes2.end()), responseJson2));
        BOOST_CHECK(!responseJson2.isMember("error"));
        BOOST_CHECK(!responseJson2["result"].asBool());

        BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId1));
    }
}

BOOST_AUTO_TEST_CASE(testOnRemoveSubscribeBySession)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);
    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);


    std::string subscriptionId1;
    std::string subscriptionId2;
    std::string subscriptionId3;
    std::string subscriptionId4;

    // Create mock session
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    // auto session = makeMockWsSession(ioServicePool);

    auto session1 = makeMockWsSession(ioServicePool);
    session1->setEndPoint("127.0.0.1:8080");
    auto session2 = makeMockWsSession(ioServicePool);
    session2->setEndPoint("127.0.0.1:8081");

    Json::Reader reader;

    const auto& newHeads2Session = web3Subscribe->subscriptions();
    const auto& endpoint2SubscriptionIds = web3Subscribe->endpoint2SubscriptionIds();
    BOOST_CHECK(newHeads2Session.empty());
    BOOST_CHECK(endpoint2SubscriptionIds.empty());

    {
        // Subscribe1 with session1
        Json::Value request1;
        request1["jsonrpc"] = "2.0";
        request1["id"] = 1;
        request1["method"] = "eth_subscribe";
        request1["params"] = Json::Value(Json::arrayValue);
        request1["params"].append("newHeads");

        bcos::bytes respBytes1;
        auto sender1 = [&respBytes1](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes1 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request1.toStyledString(), session1, sender1);

        Json::Value responseJson1;

        BOOST_CHECK(reader.parse(std::string(respBytes1.begin(), respBytes1.end()), responseJson1));
        subscriptionId1 = responseJson1["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId1));
    }

    {
        // Subscribe2 with session2
        Json::Value request2;
        request2["jsonrpc"] = "2.0";
        request2["id"] = 2;
        request2["method"] = "eth_subscribe";
        request2["params"] = Json::Value(Json::arrayValue);
        request2["params"].append("newHeads");

        bcos::bytes respBytes2;
        auto sender2 = [&respBytes2](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes2 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request2.toStyledString(), session2, sender2);

        Json::Value responseJson2;
        BOOST_CHECK(reader.parse(std::string(respBytes2.begin(), respBytes2.end()), responseJson2));
        subscriptionId2 = responseJson2["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId2));
    }

    {
        // Subscribe3 with session1
        Json::Value request3;
        request3["jsonrpc"] = "2.0";
        request3["id"] = 3;
        request3["method"] = "eth_subscribe";
        request3["params"] = Json::Value(Json::arrayValue);
        request3["params"].append("newHeads");

        bcos::bytes respBytes3;
        auto sender3 = [&respBytes3](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes3 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request3.toStyledString(), session1, sender3);
        Json::Value responseJson3;
        BOOST_CHECK(reader.parse(std::string(respBytes3.begin(), respBytes3.end()), responseJson3));
        subscriptionId3 = responseJson3["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId3));
    }

    {
        // Subscribe4 with session2
        Json::Value request4;
        request4["jsonrpc"] = "2.0";
        request4["id"] = 4;
        request4["method"] = "eth_subscribe";
        request4["params"] = Json::Value(Json::arrayValue);
        request4["params"].append("newHeads");

        bcos::bytes respBytes4;
        auto sender4 = [&respBytes4](
                           bcos::bytes bytes, boost::beast::http::status) { respBytes4 = bytes; };
        mockWeb3JsonRpcImpl->onRPCRequest(request4.toStyledString(), session2, sender4);
        Json::Value responseJson4;
        BOOST_CHECK(reader.parse(std::string(respBytes4.begin(), respBytes4.end()), responseJson4));
        subscriptionId4 = responseJson4["result"].asString();

        BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId4));
    }

    // Remove session1 subscriptions
    web3Subscribe->onRemoveSubscribeBySession(session1);
    BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId1));
    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId2));
    BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId3));
    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId4));

    BOOST_CHECK_EQUAL(newHeads2Session.size(), 2);
    BOOST_CHECK(newHeads2Session.contains(subscriptionId2));
    BOOST_CHECK(newHeads2Session.contains(subscriptionId4));
    BOOST_CHECK(!newHeads2Session.contains(subscriptionId3));
    BOOST_CHECK(!newHeads2Session.contains(subscriptionId1));
    BOOST_CHECK_EQUAL(endpoint2SubscriptionIds.size(), 1);
    BOOST_CHECK(endpoint2SubscriptionIds.contains(session2->endPoint()));

    // Remove session2 subscriptions
    web3Subscribe->onRemoveSubscribeBySession(session2);
    BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId1));
    BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId2));
    BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId3));
    BOOST_CHECK(!web3Subscribe->isSubscriptionIdExists(subscriptionId4));

    BOOST_CHECK_EQUAL(newHeads2Session.size(), 0);
    BOOST_CHECK_EQUAL(endpoint2SubscriptionIds.size(), 0);
}

BOOST_AUTO_TEST_CASE(testOnNewBlock)
{
    /*
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);
    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);

    // Create mock session
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioServicePool);

    Json::Value request;
    request["jsonrpc"] = "2.0";
    request["id"] = 1;
    request["method"] = "eth_subscribe";
    request["params"] = Json::Value(Json::arrayValue);
    request["params"].append("newHeads");

    bcos::bytes respBytes;
    auto sender = [&respBytes](bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes;
    }; mockWeb3JsonRpcImpl->onRPCRequest(request.toStyledString(), session, sender);

    Json::Value responseJson;
    Json::Reader reader;
    BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));
    std::string subscriptionId = responseJson["result"].asString();

    BOOST_CHECK(web3Subscribe->isSubscriptionIdExists(subscriptionId));

    // Test onNewBlock with different block numbers
    BOOST_CHECK_NO_THROW(web3Subscribe->onNewBlock(100));
    BOOST_CHECK_NO_THROW(web3Subscribe->onNewBlock(101));
    BOOST_CHECK_NO_THROW(web3Subscribe->onNewBlock(102));

    // Test with negative block numbers
    BOOST_CHECK_NO_THROW(web3Subscribe->onNewBlock(-1));
    BOOST_CHECK_NO_THROW(web3Subscribe->onNewBlock(0));
    */
}

BOOST_AUTO_TEST_CASE(testWeb3SubscribeInvalidRequests)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);

    // Create mock session
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioServicePool);

    // Test with empty request
    Json::Value emptyRequest;
    BOOST_CHECK_THROW(web3Subscribe->onSubscribeRequest(emptyRequest, session), std::exception);

    // Test with invalid method
    Json::Value invalidRequest;
    invalidRequest["jsonrpc"] = "2.0";
    invalidRequest["id"] = 1;
    invalidRequest["method"] = "invalid_method";
    invalidRequest["params"] = Json::Value(Json::arrayValue);

    BOOST_CHECK_THROW(web3Subscribe->onSubscribeRequest(invalidRequest, session), std::exception);

    // Test with missing params
    Json::Value missingParamsRequest;
    missingParamsRequest["jsonrpc"] = "2.0";
    missingParamsRequest["id"] = 1;
    missingParamsRequest["method"] = "eth_subscribe";

    BOOST_CHECK_THROW(
        web3Subscribe->onSubscribeRequest(missingParamsRequest, session), std::exception);
}

BOOST_AUTO_TEST_CASE(testConcurrentAccess)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);
    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);

    // Create multiple mock sessions
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session1 = makeMockWsSession(ioServicePool);
    auto session2 = makeMockWsSession(ioServicePool);
    auto session3 = makeMockWsSession(ioServicePool);

    // Create subscription requests
    Json::Value request1, request2, request3;
    request1["jsonrpc"] = "2.0";
    request1["id"] = 1;
    request1["method"] = "eth_subscribe";
    request1["params"] = Json::Value(Json::arrayValue);
    request1["params"].append("newHeads");

    request2["jsonrpc"] = "2.0";
    request2["id"] = 2;
    request2["method"] = "eth_subscribe";
    request2["params"] = Json::Value(Json::arrayValue);
    request2["params"].append("newHeads");

    request3["jsonrpc"] = "2.0";
    request3["id"] = 3;
    request3["method"] = "eth_subscribe";
    request3["params"] = Json::Value(Json::arrayValue);
    request3["params"].append("newHeads");

    // Test concurrent subscriptions
    bcos::bytes respBytes1;
    auto sender1 = [&respBytes1](
                       bcos::bytes bytes, boost::beast::http::status) { respBytes1 = bytes; };
    mockWeb3JsonRpcImpl->onRPCRequest(request1.toStyledString(), session1, sender1);
    bcos::bytes respBytes2;
    auto sender2 = [&respBytes2](
                       bcos::bytes bytes, boost::beast::http::status) { respBytes2 = bytes; };
    mockWeb3JsonRpcImpl->onRPCRequest(request2.toStyledString(), session2, sender2);
    bcos::bytes respBytes3;
    auto sender3 = [&respBytes3](
                       bcos::bytes bytes, boost::beast::http::status) { respBytes3 = bytes; };
    mockWeb3JsonRpcImpl->onRPCRequest(request3.toStyledString(), session3, sender3);

    Json::Value responseJson1, responseJson2, responseJson3;
    Json::Reader reader;
    BOOST_CHECK(reader.parse(std::string(respBytes1.begin(), respBytes1.end()), responseJson1));
    BOOST_CHECK(reader.parse(std::string(respBytes2.begin(), respBytes2.end()), responseJson2));
    BOOST_CHECK(reader.parse(std::string(respBytes3.begin(), respBytes3.end()), responseJson3));

    BOOST_CHECK(responseJson1.isMember("result"));
    BOOST_CHECK(responseJson2.isMember("result"));
    BOOST_CHECK(responseJson3.isMember("result"));
    BOOST_CHECK(!responseJson1.isMember("error"));
    BOOST_CHECK(!responseJson2.isMember("error"));
    BOOST_CHECK(!responseJson3.isMember("error"));

    BOOST_CHECK(responseJson1["id"].asInt() == 1);
    BOOST_CHECK(responseJson2["id"].asInt() == 2);
    BOOST_CHECK(responseJson3["id"].asInt() == 3);

    std::string id1 = responseJson1["result"].asString();
    std::string id2 = responseJson2["result"].asString();
    std::string id3 = responseJson3["result"].asString();

    // All IDs should be unique
    BOOST_CHECK_NE(id1, id2);
    BOOST_CHECK_NE(id1, id3);
    BOOST_CHECK_NE(id2, id3);
}

BOOST_AUTO_TEST_CASE(testMultiSubInOneRequest)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);
    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);

    // Create multiple mock sessions
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioServicePool);


    Json::Value request;

    // Create subscription requests
    Json::Value request1, request2, request3;
    request1["jsonrpc"] = "2.0";
    request1["id"] = 1;
    request1["method"] = "eth_subscribe";
    request1["params"] = Json::Value(Json::arrayValue);
    request1["params"].append("newHeads");

    request2["jsonrpc"] = "2.0";
    request2["id"] = 2;
    request2["method"] = "eth_subscribe";
    request2["params"] = Json::Value(Json::arrayValue);
    request2["params"].append("newHeads");

    request3["jsonrpc"] = "2.0";
    request3["id"] = 3;
    request3["method"] = "eth_subscribe";
    request3["params"] = Json::Value(Json::arrayValue);
    request3["params"].append("newHeads");

    request.append(request1);
    request.append(request2);
    request.append(request3);

    // Test concurrent subscriptions
    bcos::bytes respBytes;
    auto sender = [&respBytes](
                      bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes; };
    mockWeb3JsonRpcImpl->onRPCRequest(request.toStyledString(), session, sender);

    Json::Value responseJson;
    Json::Reader reader;
    BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));

    std::cout << "responseJson: " << responseJson.toStyledString() << std::endl;

    BOOST_CHECK(responseJson.isArray());
    BOOST_CHECK(responseJson.size() == 3);
    BOOST_CHECK(responseJson[0].isMember("result"));
    BOOST_CHECK(responseJson[1].isMember("result"));
    BOOST_CHECK(responseJson[2].isMember("result"));
    BOOST_CHECK(!responseJson[0].isMember("error"));
    BOOST_CHECK(!responseJson[1].isMember("error"));
    BOOST_CHECK(!responseJson[2].isMember("error"));

    std::string id1 = responseJson[0]["result"].asString();
    std::string id2 = responseJson[1]["result"].asString();
    std::string id3 = responseJson[2]["result"].asString();

    // All IDs should be unique
    BOOST_CHECK_NE(id1, id2);
    BOOST_CHECK_NE(id1, id3);
    BOOST_CHECK_NE(id2, id3);
}

BOOST_AUTO_TEST_CASE(testMultiRequestInOneRequest)
{
    auto mockWeb3JsonRpcImpl = std::make_shared<MockWeb3JsonRpcImpl>();
    auto weakPtr = std::weak_ptr<MockWeb3JsonRpcImpl>(mockWeb3JsonRpcImpl);
    auto web3Subscribe = std::make_shared<Web3Subscribe>(weakPtr);
    mockWeb3JsonRpcImpl->setWeb3Subscribe(web3Subscribe);

    // Create multiple mock sessions
    auto ioServicePool = std::make_shared<IOServicePool>(1, "web3sub");
    auto session = makeMockWsSession(ioServicePool);


    Json::Value request;

    // Create subscription requests
    Json::Value request1, request2, request3;
    request1["jsonrpc"] = "2.0";
    request1["id"] = 1;
    request1["method"] = "eth_xxx";
    request1["params"] = Json::Value(Json::arrayValue);

    request2["jsonrpc"] = "2.0";
    request2["id"] = 2;
    request2["method"] = "eth_xxx";
    request2["params"] = Json::Value(Json::arrayValue);

    request3["jsonrpc"] = "2.0";
    request3["id"] = 3;
    request3["method"] = "eth_xxx";
    request3["params"] = Json::Value(Json::arrayValue);

    request.append(request1);
    request.append(request2);
    request.append(request3);

    // Test concurrent subscriptions
    bcos::bytes respBytes;
    auto sender = [&respBytes](
                      bcos::bytes bytes, boost::beast::http::status) { respBytes = bytes; };
    mockWeb3JsonRpcImpl->onRPCRequest(request.toStyledString(), session, sender);

    Json::Value responseJson;
    Json::Reader reader;
    BOOST_CHECK(reader.parse(std::string(respBytes.begin(), respBytes.end()), responseJson));

    std::cout << "responseJson: " << responseJson.toStyledString() << std::endl;

    BOOST_CHECK(responseJson.isArray());
    BOOST_CHECK(responseJson.size() == 3);
    // BOOST_CHECK(responseJson[0].isMember("result"));
    // BOOST_CHECK(responseJson[1].isMember("result"));
    // BOOST_CHECK(responseJson[2].isMember("result"));
    BOOST_CHECK(responseJson[0].isMember("error"));
    BOOST_CHECK(responseJson[1].isMember("error"));
    BOOST_CHECK(responseJson[2].isMember("error"));
}

BOOST_AUTO_TEST_SUITE_END()

}  // namespace bcos::test
