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
 * @brief test for Timer
 * @file TimerTest.cpp
 * @author: yujiechen
 * @date 2021-04-26
 */
#include "bcos-pbft/pbft/engine/PBFTTimer.h"
#include <bcos-utilities/IOServicePool.h>
#include <bcos-utilities/Timer.h>
#include <bcos-utilities/testutils/TestPromptFixture.h>
#include <boost/asio/post.hpp>
#include <boost/test/unit_test.hpp>
#include <chrono>

using namespace bcos;
using namespace bcos::consensus;

namespace bcos::test
{
BOOST_FIXTURE_TEST_SUITE(TimerTest, TestPromptFixture)

BOOST_AUTO_TEST_CASE(testTimer)
{
    constexpr auto runLimit = std::chrono::seconds(5);
    boost::asio::io_context io;
    size_t timeoutCalls = 0;
    auto timer = std::make_shared<Timer>(io, 20, "testTimer");
    timer->registerTimeoutHandler([&timeoutCalls] { ++timeoutCalls; });

    // Run the timer and its callback on this thread, then inspect the completed work.
    for (size_t expected = 1; expected <= 4; ++expected)
    {
        timer->start();
        io.run_for(runLimit);
        BOOST_REQUIRE(io.stopped());
        BOOST_REQUIRE_EQUAL(timeoutCalls, expected);
        io.restart();
        timer->stop();
    }

    // Arm and cancel before the executor can dispatch the timeout.
    timer->setTimeout(60'000);
    boost::asio::post(io, [&timer] {
        timer->start();
        timer->stop();
    });
    io.run_for(runLimit);
    BOOST_REQUIRE(io.stopped());
    BOOST_CHECK_EQUAL(timeoutCalls, 4U);

    io.restart();
    boost::asio::post(io, [&timer] {
        timer->start();
        timer->reset(20);
    });
    io.run_for(runLimit);
    BOOST_REQUIRE(io.stopped());
    BOOST_CHECK_EQUAL(timeoutCalls, 5U);
}

BOOST_AUTO_TEST_CASE(testPBFTTimer)
{
    uint64_t timeoutInterval = 100;
    auto ioServicePool = std::make_shared<IOServicePool>(1, "testPBFTTimer");
    auto timer = std::make_shared<PBFTTimer>(*ioServicePool->getIOService(), timeoutInterval);
    timer->start();
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
