/*
 *  Copyright (C) 2026 FISCO BCOS.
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
 * @file AMOPRequestTest.cpp
 */

#include <bcos-framework/protocol/AMOPRequest.h>
#include <bcos-utilities/testutils/TestPromptFixture.h>
#include <boost/endian/conversion.hpp>
#include <boost/test/unit_test.hpp>

using namespace bcos;
using namespace bcos::protocol;

namespace bcos::test
{
BOOST_FIXTURE_TEST_SUITE(AMOPRequestTest, TestPromptFixture)

BOOST_AUTO_TEST_CASE(roundTripAndTruncatedFrames)
{
    AMOPRequest req;
    req.setVersion(7);
    req.setTopic("hello-topic");
    std::string payload = "amop-payload";
    req.setData(bytesConstRef(reinterpret_cast<const byte*>(payload.data()), payload.size()));

    bytes encoded;
    BOOST_REQUIRE(req.encode(encoded));

    AMOPRequest decoded;
    BOOST_CHECK_EQUAL(decoded.decode(bytesConstRef(encoded.data(), encoded.size())),
        static_cast<int64_t>(encoded.size()));
    BOOST_CHECK_EQUAL(decoded.version(), 7U);
    BOOST_CHECK_EQUAL(decoded.topic(), "hello-topic");
    BOOST_CHECK_EQUAL(std::string(decoded.data().begin(), decoded.data().end()), payload);

    // Every frame shorter than MESSAGE_MIN_LENGTH (6 bytes) must return -1 without throwing.
    for (std::size_t len = 0; len < AMOPRequest::MESSAGE_MIN_LENGTH; ++len)
    {
        bytes shortBuf(len, 0);
        AMOPRequest bad;
        BOOST_CHECK_EQUAL(bad.decode(bytesConstRef(shortBuf.data(), shortBuf.size())), -1);
    }

    // Topic length exceeding remaining bytes must return -1 without throwing.
    bytes truncatedTopic(AMOPRequest::MESSAGE_MIN_LENGTH + 2, 0);
    boost::endian::store_big_u32(truncatedTopic.data(), 1);
    boost::endian::store_big_u16(truncatedTopic.data() + sizeof(uint32_t), 100);
    AMOPRequest badTopic;
    BOOST_CHECK_EQUAL(
        badTopic.decode(bytesConstRef(truncatedTopic.data(), truncatedTopic.size())), -1);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
