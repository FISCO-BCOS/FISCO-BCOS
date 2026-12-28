#include "bcos-gateway/Gateway.h"
#include "bcos-gateway/libnetwork/ASIOInterface.h"
#include "bcos-gateway/libnetwork/Host.h"
#include "bcos-gateway/libp2p/Service.h"
#include "bcos-utilities/testutils/TestPromptFixture.h"
#include <bcos-task/Wait.h>
#include <boost/asio/post.hpp>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>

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

Message makeMessage(uint16_t type, uint32_t seq)
{
    Message message;
    message.setPacketType(type);
    message.setSeq(seq);
    message.setPayload(bytes{1, 2, 3});
    return message;
}

InboundMessage makeInbound(const P2PSession::Ptr& session, uint16_t type, uint32_t seq)
{
    return InboundMessage{session, makeMessage(type, seq)};
}

class TestHost : public Host
{
public:
    explicit TestHost(size_t poolThreads = 4)
      : TestHost(std::make_shared<IOServicePool>(poolThreads, "InboundPullTest"), poolThreads)
    {}
    std::shared_ptr<IOServicePool> testPool() const { return m_testPool; }

private:
    TestHost(std::shared_ptr<IOServicePool> _pool, size_t)
      : Host(nullptr, std::make_shared<ASIOInterface>(_pool, "0.0.0.0", 0), nullptr),
        m_testPool(std::move(_pool))
    {
        m_run = true;
    }

    std::shared_ptr<IOServicePool> m_testPool;
};

bool waitForCondition(const std::function<bool()>& predicate, std::chrono::milliseconds timeout)
{
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline)
    {
        if (predicate())
        {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}
}  // namespace

BOOST_AUTO_TEST_CASE(fullQueueBackpressuresProducer)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    service->setInboundWorkerCount(1);
    service->setInboundQueueCapacity(1, 0);  // max 1 item in ring, byte budget unlimited
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    auto session = makeP2PSession();
    std::atomic<int> handled{0};
    std::promise<void> firstEntered;
    std::promise<void> releaseFirst;
    auto firstFuture = firstEntered.get_future();
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage,
        [&](NetworkException, P2PSession::Ptr, Message) {
            if (handled.fetch_add(1) == 0)
            {
                firstEntered.set_value();
                releaseFirst.get_future().wait();
            }
        });

    service->start();
    auto channel = service->inboundChannel();
    BOOST_REQUIRE(channel != nullptr);

    BOOST_CHECK(task::syncWait(channel->send(makeInbound(session, GatewayMessageType::ForwardMessage, 1))));
    BOOST_REQUIRE(firstFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);

    // Fills the single ring slot while worker 1 is occupied.
    BOOST_CHECK(task::syncWait(channel->send(makeInbound(session, GatewayMessageType::ForwardMessage, 2))));
    BOOST_CHECK_EQUAL(channel->size(), 1);

    auto third = std::async(std::launch::async, [channel, session]() {
        return task::syncWait(channel->send(makeInbound(session, GatewayMessageType::ForwardMessage, 3)));
    });
    BOOST_CHECK(third.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    BOOST_CHECK(channel->stats().producerWaiters >= 1);

    releaseFirst.set_value();
    BOOST_CHECK(third.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
    BOOST_CHECK(third.get());
    BOOST_CHECK(waitForCondition([&]() { return handled.load() == 3; }, std::chrono::seconds(1)));

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_CASE(workersConsumeConcurrentlyInParallel)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    service->setInboundWorkerCount(4);
    auto host = std::make_shared<TestHost>(4);
    service->setHost(host);

    std::atomic<int> entered{0};
    std::atomic<bool> release{false};
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage,
        [&](NetworkException, P2PSession::Ptr, Message) {
            entered.fetch_add(1);
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!release.load() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });

    service->start();
    auto session = makeP2PSession();
    auto channel = service->inboundChannel();
    for (uint32_t i = 0; i < 4; ++i)
    {
        BOOST_CHECK(task::syncWait(
            channel->send(makeInbound(session, GatewayMessageType::ForwardMessage, i))));
    }

    // All 4 items must be inside handlers simultaneously: proves N workers really consume in
    // parallel rather than one serialized pump.
    bool allConcurrent = waitForCondition([&]() { return entered.load() == 4; },
        std::chrono::seconds(2));
    release.store(true);
    BOOST_CHECK(allConcurrent);

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_CASE(legacyOnMessageAndHandlerWorkSynchronously)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto session = makeP2PSession();
    std::atomic<int> calls{0};
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage,
        [&](NetworkException, P2PSession::Ptr, Message) { ++calls; });

    // onMessage is synchronous void again.
    service->onMessage(NetworkException{}, session->session(),
        makeMessage(GatewayMessageType::ForwardMessage, 7), session);
    BOOST_CHECK_EQUAL(calls.load(), 1);
    service->stop();
}

BOOST_AUTO_TEST_CASE(workerPullPathDispatchesThroughOnMessage)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    service->setInboundWorkerCount(2);
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    auto session = makeP2PSession();
    std::atomic<int> calls{0};
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage,
        [&](NetworkException, P2PSession::Ptr p2p, Message msg) {
            BOOST_CHECK(p2p != nullptr);
            BOOST_CHECK_EQUAL(msg.seq(), 42U);
            ++calls;
        });

    service->start();
    BOOST_CHECK(task::syncWait(service->inboundChannel()->send(
        makeInbound(session, GatewayMessageType::ForwardMessage, 42))));
    BOOST_CHECK(waitForCondition([&]() { return calls.load() == 1; }, std::chrono::seconds(2)));

    service->stop();
    host->stop();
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

BOOST_AUTO_TEST_CASE(gatewayRegistersStandardHandlersAndStopCancelsQueue)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto host = std::make_shared<TestHost>();
    service->setHost(host);
    auto gateway = std::make_shared<Gateway>(nullptr, service, nullptr, nullptr, nullptr);

    BOOST_CHECK(service->inboundChannel() != nullptr);
    BOOST_CHECK(service->getMessageHandlerByMsgType(GatewayMessageType::PeerToPeerMessage));
    BOOST_CHECK(service->getMessageHandlerByMsgType(GatewayMessageType::BroadcastMessage));
    BOOST_CHECK(service->getMessageHandlerByMsgType(GatewayMessageType::Heartbeat));

    // Push without running workers: queued items sit in ring; stop() must cancel-drop them.
    auto session = makeP2PSession();
    auto channel = service->inboundChannel();
    BOOST_CHECK(channel->push(makeInbound(session, GatewayMessageType::PeerToPeerMessage, 9)));
    BOOST_CHECK_EQUAL(channel->size(), 1);

    service->stop();
    BOOST_CHECK(channel->closed());
    BOOST_CHECK_EQUAL(channel->size(), 0);

    gateway->stop();
    host->stop();
}


BOOST_AUTO_TEST_CASE(workersYieldPoolUnderContinuousLoad)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    service->setInboundWorkerCount(2);  // 2 workers on a 2-thread pool: both threads could starve
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    auto session = makeP2PSession();
    std::atomic<int> handled{0};
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage,
        [&](NetworkException, P2PSession::Ptr, Message) {
            handled.fetch_add(1, std::memory_order_relaxed);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        });

    // Pre-fill 200 items before workers start so queue stays continuously non-empty for a while.
    auto channel = service->inboundChannel();
    BOOST_REQUIRE(channel != nullptr);
    for (int i = 0; i < 200; ++i)
    {
        BOOST_CHECK(channel->push(makeInbound(session, GatewayMessageType::ForwardMessage, i)));
    }

    // Queue two ASIO sentinels directly onto each of the two pool io_contexts.
    auto ctx1 = host->testPool()->getIOService();
    auto ctx2 = host->testPool()->getIOService();
    BOOST_CHECK(ctx1 != ctx2);

    service->start();
    std::atomic<int> sentinels{0};
    std::atomic<int> maxHandledAtSentinel{0};
    auto recordSentinel = [&]() {
        int h = handled.load(std::memory_order_relaxed);
        int prev = maxHandledAtSentinel.load();
        while (h > prev && !maxHandledAtSentinel.compare_exchange_weak(prev, h))
        {
        }
        sentinels.fetch_add(1);
    };
    boost::asio::post(*ctx1, recordSentinel);
    boost::asio::post(*ctx2, recordSentinel);

    // Sentinels must run well before all 200 pre-filled items are drained (workers yield every 16).
    BOOST_CHECK(waitForCondition([&]() { return sentinels.load() == 2; }, std::chrono::seconds(2)));
    BOOST_CHECK_LT(maxHandledAtSentinel.load(), 150);

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_SUITE_END()
