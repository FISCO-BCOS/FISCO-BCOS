// SPDX-License-Identifier: Apache-2.0
#include <bcos-framework/protocol/AMOPRequest.h>
#include <boost/test/unit_test.hpp>

namespace bcos::test
{
BOOST_AUTO_TEST_SUITE(AMOPRequestTest)
BOOST_AUTO_TEST_CASE(validateHeaderAndTopicBeforeDecoding)
{
    protocol::AMOPRequest request;
    request.setTopic("example");
    request.setVersion(7);
    bytes buffer{0};  // Deliberately offset the encoded view.
    BOOST_REQUIRE(request.encode(buffer));
    protocol::AMOPRequest decoded;
    for (size_t count = 0; count < buffer.size() - 1; ++count)
    {
        BOOST_CHECK_EQUAL(decoded.decode(bytesConstRef(buffer.data() + 1, count)), -1);
    }
    buffer.push_back(42);
    const bytesConstRef encoded(buffer.data() + 1, buffer.size() - 1);
    BOOST_CHECK_EQUAL(decoded.decode(encoded), encoded.size());
    BOOST_CHECK_EQUAL(decoded.version(), request.version());
    BOOST_CHECK_EQUAL(decoded.topic(), request.topic());
    BOOST_REQUIRE_EQUAL(decoded.data().size(), 1U);
    BOOST_CHECK_EQUAL(decoded.data()[0], 42);
}
BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
