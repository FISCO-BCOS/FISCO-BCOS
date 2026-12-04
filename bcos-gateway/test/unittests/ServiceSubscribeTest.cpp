#include "bcos-gateway/Gateway.h"
#include "bcos-gateway/libnetwork/ASIOInterface.h"
#include "bcos-gateway/libnetwork/Host.h"
#include "bcos-gateway/libp2p/Service.h"
#include "bcos-utilities/testutils/TestPromptFixture.h"
#include <bcos-task/Wait.h>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>

using namespace bcos;
using namespace bcos::gateway;
using namespace bcos::test;

BOOST_FIXTURE_TEST_SUITE(ServiceSubscribeTest, TestPromptFixture)

namespace
{
class TestSession : public SessionFace
{
public:
    void start() override {}
    void disconnect(DisconnectReason) override {}
    task::Task<std::optional<Message>> fastSendMessage(
        const Message&, ::ranges::any_view<bytesConstRef>, Options) override
    {
        co_return std::nullopt;
    }
    std::shared_ptr<SocketFace> socket() override { return nullptr; }
    void setMessageHandler(
        std::function<void(NetworkException, SessionFace::Ptr, Message)>) override
    {}
    void setBeforeMessageHandler(
        std::function<std::optional<bcos::Error>(SessionFace&, const Message&, uint32_t)>) override
    {}
    NodeIPEndpoint nodeIPEndpoint() const override { return {}; }
    bool active() const override { return true; }
    std::size_t writeQueueSize() override { return 0; }
};

P2PSession::Ptr makeP2PSession()
{
    auto session = std::make_shared<P2PSession>();
    session->setSession(std::make_shared<TestSession>());
    session->setP2PInfo(P2PInfo("peerP2pID", "peerRawP2pID"));
    return session;
}

Message heartbeat(uint32_t seq)
{
    Message message;
    message.setPacketType(GatewayMessageType::Heartbeat);
    message.setSeq(seq);
    message.setPayload(bytes{1, 2, 3});
    return message;
}

class TestHost : public Host
{
public:
    TestHost()
      : Host(nullptr,
            std::make_shared<ASIOInterface>(
                std::make_shared<IOServicePool>(1, "AcceptChannelTest"), "0.0.0.0", 0),
            nullptr)
    {
        m_run = true;
    }
};
}  // namespace

BOOST_AUTO_TEST_CASE(fullTypeQueueBackpressuresProducer)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto session = makeP2PSession();
    std::atomic<int> handled{0};
    std::promise<void> firstEntered;
    std::promise<void> releaseFirst;
    service->subscribeHandler(
        GatewayMessageType::Heartbeat,
        [&](InboundMessage&&) -> task::Task<bool> {
            if (handled.fetch_add(1) == 0)
            {
                firstEntered.set_value();
                releaseFirst.get_future().wait();
            }
            co_return true;
        },
        1);

    auto send = [&](uint32_t seq) {
        return std::async(std::launch::async, [service, session, seq]() {
            task::syncWait(service->onMessage(
                NetworkException{}, session->session(), heartbeat(seq), session));
        });
    };
    auto first = send(1);
    BOOST_REQUIRE(
        firstEntered.get_future().wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    auto second = send(2);
    for (int i = 0; i < 100 && service->inboundChannel(GatewayMessageType::Heartbeat)->size() != 1;
        ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    BOOST_REQUIRE_EQUAL(service->inboundChannel(GatewayMessageType::Heartbeat)->size(), 1);
    auto third = send(3);
    BOOST_CHECK(third.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);

    releaseFirst.set_value();
    BOOST_CHECK(first.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    BOOST_CHECK(second.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    BOOST_CHECK(third.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    first.get();
    second.get();
    third.get();
    BOOST_CHECK_EQUAL(handled.load(), 3);
    service->stop();
}

BOOST_AUTO_TEST_CASE(unsubscribedTypeUsesLegacyHandler)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto session = makeP2PSession();
    std::atomic<int> calls{0};
    service->registerHandlerByMsgType(GatewayMessageType::ForwardMessage,
        [&](NetworkException, P2PSession::Ptr, Message) { ++calls; });
    auto message = heartbeat(7);
    message.setPacketType(GatewayMessageType::ForwardMessage);
    task::syncWait(
        service->onMessage(NetworkException{}, session->session(), std::move(message), session));
    BOOST_CHECK_EQUAL(calls.load(), 1);
    service->stop();
}

BOOST_AUTO_TEST_CASE(hostStopWakesAcceptConsumer)
{
    auto host = std::make_shared<TestHost>();
    std::promise<std::string> result;
    bcos::task::wait([](Host::Ptr _host, std::promise<std::string>& _result) -> task::Task<void> {
        try
        {
            (void)co_await _host->acceptSession();
            _result.set_value("no exception");
        }
        catch (NetworkException const& e)
        {
            _result.set_value(e.what());
        }
    }(host, result));
    host->stop();
    BOOST_CHECK_EQUAL(result.get_future().get(), "HostStopped");
}

BOOST_AUTO_TEST_CASE(gatewayMainTrafficUsesPullSubscriptions)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto gateway = std::make_shared<Gateway>(nullptr, service, nullptr, nullptr, nullptr);
    BOOST_CHECK(service->inboundChannel(GatewayMessageType::PeerToPeerMessage));
    BOOST_CHECK(service->inboundChannel(GatewayMessageType::BroadcastMessage));
    BOOST_CHECK(!service->inboundChannel(GatewayMessageType::Heartbeat));
    gateway->stop();
}

BOOST_AUTO_TEST_CASE(queuedMessageIsNotDispatchedAfterStop)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto session = makeP2PSession();
    std::vector<std::function<void()>> wakes;
    auto channel = service->subscribe(
        GatewayMessageType::Heartbeat, [&](std::function<void()> wake) { wakes.push_back(wake); },
        1);
    std::atomic<int> calls{0};
    bcos::task::wait(service->handlerPump(
        GatewayMessageType::Heartbeat, channel, [&](InboundMessage&&) -> task::Task<bool> {
            ++calls;
            co_return true;
        }));
    bcos::task::wait(
        service->onMessage(NetworkException{}, session->session(), heartbeat(9), session));
    service->stop();
    for (auto& wake : wakes)
    {
        wake();
    }
    BOOST_CHECK_EQUAL(calls.load(), 0);
}

BOOST_AUTO_TEST_SUITE_END()
