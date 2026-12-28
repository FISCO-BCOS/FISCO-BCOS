/*
 * Copyright (C) 2026 FISCO BCOS.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <bcos-boostssl/websocket/WsSession.h>
#include <boost/test/unit_test.hpp>

namespace bcos::boostssl::ws::test
{
BOOST_AUTO_TEST_SUITE(WsSessionTest)

BOOST_AUTO_TEST_CASE(pendingWritesIncludeTheInFlightFrame)
{
    struct Session : WsSession
    {
        Session() : WsSession(nullptr) {}
        using WsSession::m_writeQueue;
        using WsSession::m_writing;
    };

    Session session;
    BOOST_CHECK(!session.hasPendingWrites());

    session.m_writeQueue.push(std::make_shared<WsSession::Message>());
    BOOST_CHECK(session.hasPendingWrites());

    // Model the state after onWritePacket takes the frame and before async_write completes.
    session.m_writing = true;
    session.m_writeQueue.pop();
    BOOST_CHECK_EQUAL(session.writeQueueSize(), 0U);
    BOOST_CHECK(session.hasPendingWrites());

    session.m_writing = false;
    BOOST_CHECK(!session.hasPendingWrites());
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::boostssl::ws::test
