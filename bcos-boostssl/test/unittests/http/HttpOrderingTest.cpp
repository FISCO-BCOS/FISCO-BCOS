// SPDX-License-Identifier: Apache-2.0
#include <bcos-boostssl/httpserver/HttpSession.h>
#include <boost/test/unit_test.hpp>
#include <thread>

namespace bcos::boostssl::http::test
{
namespace
{
class DeferredStream : public HttpStream
{
public:
    boost::asio::io_context io;
    boost::beast::tcp_stream tcp{io};
    unsigned reads = 0;
    boost::beast::tcp_stream& stream() override { return tcp; }
    ws::WsStreamDelegate::Ptr wsStream() override { return {}; }
    bool open() override { return true; }
    void close() override {}
    void asyncRead(boost::beast::flat_buffer&,
        boost::beast::http::request_parser<boost::beast::http::string_body>& parser,
        HttpStreamRWHandler done) override
    {
        if (++reads == 1)
        {
            parser.get().method(boost::beast::http::verb::post);
            parser.get().version(11);
            done({}, 0);
        }
    }
    void asyncWrite(const HttpResponse&, HttpStreamRWHandler) override
    {
        BOOST_FAIL("Unexpected write");
    }
};
}  // namespace

BOOST_AUTO_TEST_SUITE(HttpOrderingTest)
BOOST_AUTO_TEST_CASE(waitForResponseBeforeReadingNextRequest)
{
    auto stream = std::make_shared<DeferredStream>();
    auto session = std::make_shared<HttpSession>(1024, CorsConfig{});
    session->setHttpStream(stream);
    std::function<void(bytes)> respond;
    session->setRequestHandler([&](auto, auto done) { respond = std::move(done); });
    unsigned writes = 0;
    session->queue().setSender([&](auto response) {
        ++writes;
        BOOST_CHECK(response->body() == bytes{1});
    });
    session->read();
    BOOST_REQUIRE(respond);
    BOOST_CHECK_EQUAL(stream->reads, 1U);
    std::thread worker([&] {
        respond({1});
        respond({2});
    });
    worker.join();
    BOOST_CHECK_EQUAL(writes, 0U);
    stream->io.run();
    BOOST_CHECK_EQUAL(writes, 1U);
    BOOST_CHECK_EQUAL(stream->reads, 1U);
    session->onWrite(false, {}, 0);
    BOOST_CHECK_EQUAL(stream->reads, 2U);
}
BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::boostssl::http::test
