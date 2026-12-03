/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 */

#include <bcos-boostssl/websocket/Common.h>
#include <bcos-boostssl/websocket/WsMessage.h>
#include <bcos-boostssl/websocket/WsSession.h>
#include <bcos-boostssl/websocket/WsStream.h>
#include <bcos-utilities/IOServicePool.h>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/test/unit_test.hpp>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <vector>

using namespace bcos;
using namespace bcos::boostssl::ws;

namespace bcos::test
{
namespace
{
struct OpenWsPair
{
    WsStreamDelegate::Ptr server;
    std::shared_ptr<boost::beast::websocket::stream<boost::beast::tcp_stream>> client;
};

OpenWsPair makeOpenWsPair(boost::asio::io_context& ioCtx)
{
    using tcp = boost::asio::ip::tcp;
    tcp::acceptor acceptor(ioCtx, tcp::endpoint(boost::asio::ip::make_address("127.0.0.1"), 0));
    tcp::socket serverSock(ioCtx);
    tcp::socket clientSock(ioCtx);
    bool accepted = false;
    bool connected = false;
    acceptor.async_accept(serverSock, [&](boost::system::error_code ec) {
        BOOST_REQUIRE(!ec);
        accepted = true;
    });
    clientSock.async_connect(acceptor.local_endpoint(), [&](boost::system::error_code ec) {
        BOOST_REQUIRE(!ec);
        connected = true;
    });
    while (!accepted || !connected)
    {
        BOOST_REQUIRE_GT(ioCtx.run_one_for(std::chrono::seconds(2)), 0U);
    }
    acceptor.close();
    ioCtx.restart();

    auto rawServer =
        std::make_shared<RawWsStream>(boost::beast::websocket::stream<boost::beast::tcp_stream>(
            boost::beast::tcp_stream(std::move(serverSock))));
    auto clientWs = std::make_shared<boost::beast::websocket::stream<boost::beast::tcp_stream>>(
        boost::beast::tcp_stream(std::move(clientSock)));
    bool srvDone = false;
    bool cliDone = false;
    rawServer->stream().async_accept([&](boost::beast::error_code ec) {
        BOOST_REQUIRE(!ec);
        srvDone = true;
    });
    clientWs->async_handshake("127.0.0.1", "/", [&](boost::beast::error_code ec) {
        BOOST_REQUIRE(!ec);
        cliDone = true;
    });
    while (!srvDone || !cliDone)
    {
        BOOST_REQUIRE_GT(ioCtx.run_one_for(std::chrono::seconds(2)), 0U);
    }
    ioCtx.restart();
    return OpenWsPair{
        .server = std::make_shared<WsStreamDelegate>(std::move(rawServer)),
        .client = std::move(clientWs),
    };
}
}  // namespace

BOOST_AUTO_TEST_SUITE(RawWsMessageTest)

BOOST_AUTO_TEST_CASE(rawModeIsFixedAtConstruction)
{
    WsMessage msg(true);
    BOOST_CHECK(msg.raw());
    BOOST_CHECK_EQUAL(msg.packetType(), WS_RAW_MESSAGE_TYPE);
}

BOOST_AUTO_TEST_CASE(accessorsRoundTrip)
{
    WsMessage msg(true);
    // setPayload takes bcos::bytes by value and payload() returns a non-owning bytesConstRef
    msg.setPayload(bcos::bytes{0x01, 0x02, 0x03});
    msg.setSeq("seq-1");
    msg.setPacketType(7);

    BOOST_CHECK_EQUAL(msg.payload().size(), 3U);
    BOOST_CHECK_EQUAL(msg.seq(), "seq-1");
    // setPacketType is a no-op for raw messages: packetType() stays fixed at
    // WS_RAW_MESSAGE_TYPE regardless of the value passed above.
    BOOST_CHECK_EQUAL(msg.packetType(), WS_RAW_MESSAGE_TYPE);

    // setVersion/setExt are no-ops; the getters are hardcoded to 0.
    msg.setVersion(2);
    msg.setExt(1);
    BOOST_CHECK_EQUAL(msg.version(), 0);
    BOOST_CHECK_EQUAL(msg.ext(), 0);
}

BOOST_AUTO_TEST_CASE(respPacketFlag)
{
    WsMessage msg(true);
    // setRespPacket() is a no-op and isRespPacket() is hardcoded false: raw
    // messages carry no response flag, so the call must never report true.
    msg.setRespPacket();
    BOOST_CHECK(!msg.isRespPacket());
}

BOOST_AUTO_TEST_CASE(encodeAppendsPayloadDecodeRestoresIt)
{
    WsMessage msg(true);
    bcos::bytes data{0xDE, 0xAD, 0xBE, 0xEF};
    msg.setPayload(data);

    bcos::bytes buffer;
    BOOST_REQUIRE(msg.encode(buffer));
    BOOST_CHECK(buffer == data);  // raw message encodes payload verbatim
    BOOST_CHECK_EQUAL(msg.payload().size(), buffer.size());

    WsMessage decoded(true);
    auto consumed = decoded.decode(bcos::ref(buffer));
    BOOST_CHECK_EQUAL(consumed, static_cast<int64_t>(buffer.size()));
    BOOST_CHECK(decoded.payload().toBytes() == data);
}

BOOST_AUTO_TEST_CASE(backloggedSendsDequeueInSubmissionOrder)
{
    struct BusySession : WsSession
    {
        BusySession() : WsSession(nullptr) { m_writing = true; }

        void completeWrite()
        {
            m_writing = false;
            onWritePacket();
        }
    } session;
    session.setRawMessage(true);
    auto first = std::make_shared<WsSession::Message>();
    auto second = std::make_shared<WsSession::Message>();
    // Force the second packet to have the higher pointer priority, so a priority queue
    // with default shared_ptr ordering cannot accidentally pass the regression.
    if (std::less<std::shared_ptr<WsSession::Message>>{}(second, first))
    {
        std::swap(first, second);
    }
    session.send(first);
    session.send(second);
    BOOST_REQUIRE_EQUAL(session.writeQueueSize(), 2U);

    // A disconnected test session discards the packet after the production dequeue.
    session.completeWrite();
    BOOST_CHECK_EQUAL(first.use_count(), 1);
    BOOST_CHECK_EQUAL(second.use_count(), 2);
    session.completeWrite();
    BOOST_CHECK_EQUAL(session.writeQueueSize(), 0U);
}

BOOST_AUTO_TEST_CASE(rawAsyncSendMessageEnqueuesSynchronouslyInOrder)
{
    struct CaptureSession : WsSession
    {
        CaptureSession() : WsSession(nullptr) { m_writing = true; }

        std::vector<std::string> queuedPayloads()
        {
            Guard lock(x_writeQueue);
            std::vector<std::string> payloads;
            auto copy = m_writeQueue;
            while (!copy.empty())
            {
                auto const& buf = copy.front()->buffer;
                payloads.emplace_back(buf.begin(), buf.end());
                copy.pop();
            }
            return payloads;
        }
    };

    boost::asio::io_context ioCtx;
    auto pair = makeOpenWsPair(ioCtx);

    auto session = std::make_shared<CaptureSession>();
    session->setWsStreamDelegate(pair.server);
    session->setRawMessage(true);
    session->setMaxWriteMsgSize(1024 * 1024);

    WsMessage first(true);
    first.setPayload(bcos::bytes{'a', 'c', 'k'});
    WsMessage second(true);
    second.setPayload(bcos::bytes{'h', 'e', 'a', 'd'});

    session->asyncSendMessage(first);
    session->asyncSendMessage(second);

    // Enqueued synchronously before ioCtx.run() drains any posted write-pump tasks.
    BOOST_REQUIRE_EQUAL(session->writeQueueSize(), 2U);
    auto payloads = session->queuedPayloads();
    BOOST_REQUIRE_EQUAL(payloads.size(), 2U);
    BOOST_CHECK_EQUAL(payloads[0], "ack");
    BOOST_CHECK_EQUAL(payloads[1], "head");

    ioCtx.run();
    pair.server->abort();
}

BOOST_AUTO_TEST_CASE(rawWriteQueueOverflowDropsSlowSession)
{
    std::promise<void> disconnected;
    auto disconnectedFuture = disconnected.get_future();

    boost::asio::io_context streamIo;
    auto pair = makeOpenWsPair(streamIo);
    auto ioPool = std::make_shared<IOServicePool>(1, "ws-overflow");
    struct BusySession : WsSession
    {
        explicit BusySession(IOServicePool::Ptr pool) : WsSession(std::move(pool))
        {
            m_writing = true;
        }
    };

    auto session = std::make_shared<BusySession>(ioPool);
    session->setEndPoint("127.0.0.1:9001");
    session->setWsStreamDelegate(pair.server);
    session->setRawMessage(true);
    session->setMaxWriteMsgSize(1024 * 1024);
    session->setMaxWriteQueueSize(2);
    session->setDisconnectHandler([&](Error::Ptr, WsSession::Ptr) { disconnected.set_value(); });

    WsMessage msg(true);
    msg.setPayload(bcos::bytes{'o', 'k'});
    session->asyncSendMessage(msg);
    session->asyncSendMessage(msg);
    BOOST_CHECK(session->isConnected());
    BOOST_REQUIRE_EQUAL(session->writeQueueSize(), 2U);

    // Keep pair.client open and silent: overflow must return immediately without blocking
    // on a synchronous WebSocket close handshake, then drop and clear the queue on streamIo.
    session->asyncSendMessage(msg);
    BOOST_CHECK(!session->isConnected());
    while (session->writeQueueSize() > 0U)
    {
        BOOST_REQUIRE_GT(streamIo.run_one_for(std::chrono::seconds(2)), 0U);
    }
    BOOST_CHECK_EQUAL(session->writeQueueSize(), 0U);
    BOOST_REQUIRE(
        disconnectedFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
