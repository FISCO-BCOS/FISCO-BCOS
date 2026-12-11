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
 * @brief test for WsConnector
 * @file WsConnectorTest.cpp
 * @author: octopus
 * @date 2021-10-04
 */

#include <bcos-boostssl/websocket/WsConnector.h>
#include <bcos-boostssl/websocket/WsSession.h>

#include <boost/asio/ip/tcp.hpp>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <utility>

using namespace bcos;

using namespace bcos::boostssl;
using namespace bcos::boostssl::ws;

BOOST_AUTO_TEST_SUITE(WsConnectorTest)

BOOST_AUTO_TEST_CASE(test_WsConnectorTest)
{
    auto connector = std::make_shared<WsConnector>();
    {
        std::string host = "0.0.0.0";
        uint16_t port = 1111;

        std::string endpoint = host + ":" + std::to_string(port);
        auto r = connector->insertPendingConns(endpoint);
        BOOST_CHECK(r);
        r = connector->insertPendingConns(endpoint);
        BOOST_CHECK(!r);
        r = connector->erasePendingConns(endpoint);
        BOOST_CHECK(r);
        r = connector->insertPendingConns(endpoint);
        BOOST_CHECK(r);
    }
}

// Drives connectToWsServer so the resolver lifetime is covered: the resolver
// must outlive the call until the async_resolve handler runs. With the previous
// stack-local resolver the resolve was cancelled on return and the callback
// received operation_aborted; here the resolve must reach the connect stage,
// which fails against a loopback port with no websocket server behind it.
BOOST_AUTO_TEST_CASE(test_connectToWsServerResolveFailure)
{
    auto connector = std::make_shared<WsConnector>();
    auto ioServicePool = std::make_shared<IOServicePool>(1);
    connector->setIOServicePool(ioServicePool);
    connector->setCtx(
        std::make_shared<boost::asio::ssl::context>(boost::asio::ssl::context::tls_client));

    // grab a free loopback port, then release it so nothing listens on it
    uint16_t port = 0;
    {
        boost::asio::io_context ioc;
        boost::asio::ip::tcp::acceptor acceptor(
            ioc, boost::asio::ip::tcp::endpoint(boost::asio::ip::tcp::v4(), 0));
        port = acceptor.local_endpoint().port();
    }

    std::string host = "127.0.0.1";
    std::string endpoint = host + ":" + std::to_string(port);

    // hold the promise on the heap and capture it by value, so it outlives the
    // handler chain even if the test exits early (e.g. on the timeout path)
    auto result = std::make_shared<std::promise<boost::beast::error_code>>();
    auto future = result->get_future();
    connector->connectToWsServer(host, port, true,
        [result](boost::beast::error_code _ec, const std::string&,
            std::shared_ptr<WsStreamDelegate>,
            std::shared_ptr<std::string>) { result->set_value(_ec); });

    BOOST_REQUIRE(future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    auto ec = future.get();
    // no websocket server is listening, so the connect must fail eventually —
    // but with a real connect/handshake error, not with operation_aborted,
    // which would mean the resolver was destroyed before async_resolve finished
    BOOST_CHECK_MESSAGE(ec && ec != boost::asio::error::operation_aborted,
        "expected a connect-stage error, got: " << ec.message());
    // erasePendingConns runs on the io thread right after the callback fired,
    // so poll briefly instead of racing it for the x_pendingConns lock
    bool erased = false;
    for (int i = 0; i < 100 && !erased; ++i)
    {
        erased = connector->insertPendingConns(endpoint);
        if (!erased)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    // the failed connect must erase the pending conns entry
    BOOST_CHECK(erased);
}

namespace
{
namespace asio = boost::asio;
namespace beast = boost::beast;
using asio::ip::tcp;

struct LoopbackWsSession
{
    asio::io_context context{1};
    WsSession::Ptr session;
    beast::websocket::stream<beast::tcp_stream> peer{context};

    explicit LoopbackWsSession(IOServicePool::Ptr _dispatchPool)
    {
        tcp::acceptor acceptor(context, {asio::ip::address_v4::loopback(), 0});
        peer.next_layer().connect(acceptor.local_endpoint());
        auto stream =
            std::make_shared<RawWsStream>(beast::websocket::stream<beast::tcp_stream>{context});
        auto& server = stream->stream();
        acceptor.accept(server.next_layer().socket());

        bool accepted = false;
        bool handshaken = false;
        server.async_accept([&](beast::error_code error) { accepted = !error; });
        peer.async_handshake(
            "localhost", "/", [&](beast::error_code error) { handshaken = !error; });
        context.run_for(std::chrono::seconds(5));
        if (!(accepted && handshaken))
        {
            closePeer();
        }
        BOOST_REQUIRE(accepted && handshaken);
        context.restart();

        session = std::make_shared<WsSession>(std::move(_dispatchPool));
        session->setWsStreamDelegate(std::make_shared<WsStreamDelegate>(std::move(stream)));
        session->setMaxWriteMsgSize(1024);
        session->setDisconnectHandler([](Error::Ptr, WsSession::Ptr) {});
    }

    ~LoopbackWsSession() { closePeer(); }

    void closePeer()
    {
        beast::error_code ignored;
        peer.next_layer().socket().close(ignored);
    }
};
}  // namespace

BOOST_AUTO_TEST_CASE(pendingWritesIncludePostedAndInFlightFrames)
{
    LoopbackWsSession connection(std::make_shared<IOServicePool>(1));
    auto& [context, session, peer] = connection;
    BOOST_CHECK(!session->hasPendingWrites());

    const bytes payload{'r', 'e', 'p', 'l', 'y'};
    WsMessage reply;
    reply.setPayload(payload);
    session->asyncSendMessage(reply);
    BOOST_CHECK_EQUAL(session->writeQueueSize(), 0U);
    BOOST_CHECK(session->hasPendingWrites());  // the executor has not run the queueing handler

    BOOST_REQUIRE_EQUAL(context.poll_one(), 1U);
    BOOST_CHECK_EQUAL(session->writeQueueSize(), 0U);
    BOOST_CHECK(session->hasPendingWrites());  // the frame left the queue, but is still in flight

    beast::flat_buffer received;
    bool delivered = false;
    peer.async_read(received, [&](beast::error_code error, std::size_t) { delivered = !error; });
    context.run_for(std::chrono::seconds(5));
    BOOST_REQUIRE(delivered);
    BOOST_CHECK(!session->hasPendingWrites());

    auto const buffer = beast::buffers_front(received.data());
    WsMessage decoded;
    BOOST_REQUIRE_GT(
        decoded.decode(bytesConstRef(static_cast<const byte*>(buffer.data()), buffer.size())), 0);
    BOOST_CHECK(decoded.payload().toBytes() == payload);

    context.restart();
    session->asyncSendMessage(reply);
    BOOST_CHECK(session->hasPendingWrites());
    connection.closePeer();
    session->drop(WsError::UserDisconnect);
    BOOST_CHECK(!session->hasPendingWrites());
    context.poll();
}

BOOST_AUTO_TEST_CASE(responseAlreadyReadSurvivesPeerClose)
{
    std::atomic_bool unmatchedReply = false;
    std::atomic_uint completionCount = 0;
    auto dispatchPool = std::make_shared<IOServicePool>(1);
    LoopbackWsSession connection(dispatchPool);
    auto& [context, session, peer] = connection;
    session->setRecvMessageHandler([&](WsMessage, WsSession::Ptr) { unmatchedReply = true; });

    auto completion = std::make_shared<std::promise<std::pair<int, bytes>>>();
    auto result = completion->get_future();
    const bytes payload{'r', 'e', 'p', 'l', 'y'};
    WsMessage request;
    request.setSeq(newSeq());
    request.setPayload(payload);
    session->asyncSendMessage(
        request, {}, [completion, &completionCount](Error::Ptr error, WsMessage message, auto) {
            ++completionCount;
            completion->set_value({error ? error->errorCode() : 0, message.payload().toBytes()});
        });

    beast::flat_buffer received;
    bool delivered = false;
    peer.async_read(received, [&](beast::error_code error, std::size_t) { delivered = !error; });
    context.run_for(std::chrono::seconds(5));
    BOOST_REQUIRE(delivered);
    auto const frame = beast::buffers_front(received.data());
    WsMessage reply;
    BOOST_REQUIRE_GT(
        reply.decode(bytesConstRef(static_cast<const byte*>(frame.data()), frame.size())), 0);
    BOOST_REQUIRE_EQUAL(reply.seq(), request.seq());
    reply.setRespPacket();
    bytes encoded;
    BOOST_REQUIRE(reply.encode(encoded));

    // Keep the message worker busy while the stream receives the reply and the close.
    std::promise<void> resumeDispatch;
    dispatchPool->post([resume = resumeDispatch.get_future()]() { resume.wait(); });
    context.restart();
    session->asyncRead();
    peer.binary(true);
    beast::error_code writeError;
    auto written = peer.write(asio::buffer(encoded), writeError);
    bool closed = false;
    peer.async_close(
        beast::websocket::close_code::normal, [&](beast::error_code error) { closed = !error; });
    context.run_for(std::chrono::seconds(5));
    bool dropped = !session->isConnected();
    BOOST_CHECK(result.wait_for(std::chrono::seconds::zero()) == std::future_status::timeout);

    if (!dropped)
    {
        connection.closePeer();
    }
    std::weak_ptr<WsSession> releasedSession = session;
    session.reset();
    std::promise<void> dispatchFence;
    auto drained = dispatchFence.get_future();
    dispatchPool->post([fence = std::move(dispatchFence)]() mutable { fence.set_value(); });
    resumeDispatch.set_value();
    drained.wait();  // keep the stream's context alive until the worker releases the session

    BOOST_REQUIRE(!writeError);
    BOOST_REQUIRE_EQUAL(written, encoded.size());
    BOOST_REQUIRE(closed);
    BOOST_CHECK(dropped);
    BOOST_CHECK(releasedSession.expired());
    BOOST_CHECK_EQUAL(completionCount.load(), 1U);
    BOOST_REQUIRE(result.wait_for(std::chrono::seconds::zero()) == std::future_status::ready);
    auto [error, echoed] = result.get();
    BOOST_CHECK_EQUAL(error, 0);
    BOOST_CHECK(echoed == payload);
    BOOST_CHECK_MESSAGE(!unmatchedReply, "the decoded reply reached the unsolicited handler");
}

BOOST_AUTO_TEST_SUITE_END()
