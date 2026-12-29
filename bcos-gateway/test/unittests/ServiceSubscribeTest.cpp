#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-framework/protocol/GlobalConfig.h"
#include "bcos-gateway/Gateway.h"
#include "bcos-gateway/libnetwork/ASIOInterface.h"
#include "bcos-gateway/libnetwork/Host.h"
#include "bcos-gateway/libnetwork/Session.h"
#include "bcos-gateway/libp2p/Service.h"
#include "bcos-tars-protocol/protocol/ProtocolInfoCodecImpl.h"
#include "bcos-utilities/testutils/TestPromptFixture.h"
#include <bcos-task/Wait.h>
#include <boost/asio/post.hpp>
#include <boost/test/unit_test.hpp>
#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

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
    explicit TestHost(size_t poolThreads = 4, std::shared_ptr<SessionFactory> _factory = nullptr)
      : TestHost(std::make_shared<IOServicePool>(poolThreads, "InboundPullTest"), poolThreads,
            std::move(_factory))
    {}
    std::shared_ptr<IOServicePool> testPool() const { return m_testPool; }

    bool pushAcceptedForTest(AcceptedConnection value)
    {
        auto channel = m_acceptChannel;
        return channel && channel->push(value);
    }

    // TestHost is a queue/worker fake without SSL contexts configured: track state and accept
    // channel only, never launching the real TLS acceptLoop. Starts already Running.
    void start() override
    {
        State expected = State::Created;
        m_state.compare_exchange_strong(expected, State::Running, std::memory_order_acq_rel);
    }

    void stop() override
    {
        if (m_state.exchange(State::Stopped, std::memory_order_acq_rel) == State::Stopped)
        {
            return;
        }
        if (auto channel = m_acceptChannel)
        {
            channel->cancel(std::make_exception_ptr(
                NetworkException(P2PExceptionType::Disconnect, "HostStopped")));
        }
    }

private:
    TestHost(std::shared_ptr<IOServicePool> _pool, size_t, std::shared_ptr<SessionFactory> _factory)
      : Host(nullptr, std::make_shared<ASIOInterface>(_pool, "0.0.0.0", 0), std::move(_factory)),
        m_testPool(std::move(_pool))
    {
        m_state.store(State::Running, std::memory_order_release);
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
    // 1-thread pool gives default worker count = 1 while the default ring capacity is used.
    auto host = std::make_shared<TestHost>(1);
    service->setHost(host);

    auto session = makeP2PSession();
    std::atomic<int> handled{0};
    std::promise<void> firstEntered;
    std::promise<void> releaseFirst;
    auto firstFuture = firstEntered.get_future();
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage, [&](NetworkException, P2PSession::Ptr, Message) {
            if (handled.fetch_add(1) == 0)
            {
                firstEntered.set_value();
                releaseFirst.get_future().wait();
            }
        });

    service->start();
    auto channel = service->inboundChannel();
    BOOST_REQUIRE(channel != nullptr);

    BOOST_CHECK(
        task::syncWait(channel->send(makeInbound(session, GatewayMessageType::ForwardMessage, 1))));
    BOOST_REQUIRE(firstFuture.wait_for(std::chrono::seconds(1)) == std::future_status::ready);

    // Worker is blocked inside the first handler (cannot pop): fill the default ring to capacity.
    std::size_t expectedTotal = 1;
    uint32_t seq = 2;
    while (channel->push(makeInbound(session, GatewayMessageType::ForwardMessage, seq++)))
    {
        ++expectedTotal;
    }
    BOOST_CHECK_EQUAL(channel->stats().count, Service::DEFAULT_INBOUND_QUEUE_SIZE);

    auto third = std::async(std::launch::async, [channel, session, seq]() {
        return task::syncWait(
            channel->send(makeInbound(session, GatewayMessageType::ForwardMessage, seq)));
    });
    ++expectedTotal;
    BOOST_CHECK(third.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
    BOOST_CHECK(waitForCondition(
        [&]() { return channel->stats().producerWaiters >= 1; }, std::chrono::seconds(1)));

    releaseFirst.set_value();
    BOOST_CHECK(third.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    BOOST_CHECK(third.get());
    BOOST_CHECK(waitForCondition(
        [&]() { return handled.load() == (int)expectedTotal; }, std::chrono::seconds(5)));

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_CASE(workersConsumeConcurrentlyInParallel)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto host = std::make_shared<TestHost>(4);
    service->setHost(host);

    struct ParallelState
    {
        std::atomic<int> entered{0};
        std::atomic<int> exited{0};
        std::atomic<bool> release{false};
    };
    auto state = std::make_shared<ParallelState>();
    // Release blocked handlers even if a BOOST_REQUIRE/test exception unwinds early; handler
    // captures state by value so late callbacks never touch destroyed stack variables.
    std::shared_ptr<void> releaseOnExit(
        nullptr, [state](void*) { state->release.store(true, std::memory_order_release); });
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage, [state](NetworkException, P2PSession::Ptr, Message) {
            state->entered.fetch_add(1);
            auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!state->release.load() && std::chrono::steady_clock::now() < deadline)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            state->exited.fetch_add(1);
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
    // parallel rather than one serialized pump. Completion barrier waits for fixed count 4 (not
    // exited == entered, which can hold transiently before later handlers enter).
    bool allConcurrent =
        waitForCondition([&]() { return state->entered.load() == 4; }, std::chrono::seconds(2));
    state->release.store(true, std::memory_order_release);
    bool allExited =
        waitForCondition([&]() { return state->exited.load() == 4; }, std::chrono::seconds(2));
    BOOST_CHECK(allConcurrent);
    BOOST_CHECK(allExited);

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_CASE(legacyOnMessageAndHandlerWorkSynchronously)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto session = makeP2PSession();
    std::atomic<int> calls{0};
    service->registerHandlerByMsgType(GatewayMessageType::ForwardMessage,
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
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    auto session = makeP2PSession();
    std::atomic<int> calls{0};
    service->registerHandlerByMsgType(GatewayMessageType::ForwardMessage,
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
    BOOST_CHECK_EQUAL(channel->stats().count, 1);

    service->stop();
    BOOST_CHECK(channel->closed());
    BOOST_CHECK_EQUAL(channel->stats().count, 0);

    gateway->stop();
    host->stop();
}


BOOST_AUTO_TEST_CASE(workersYieldPoolUnderContinuousLoad)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    // 2 workers on a 2-thread pool (default ioWorkerCount()): both threads could starve without
    // yield
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    struct LoadState
    {
        std::atomic<int> handled{0};
        std::atomic<int> inFlight{0};
        std::atomic<int> sentinels{0};
        std::atomic<int> maxHandledAtSentinel{0};
        std::atomic<bool> stopHandlers{false};
    };
    auto state = std::make_shared<LoadState>();
    std::shared_ptr<void> releaseOnExit(
        nullptr, [state](void*) { state->stopHandlers.store(true, std::memory_order_release); });

    auto session = makeP2PSession();
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage, [state](NetworkException, P2PSession::Ptr, Message) {
            state->inFlight.fetch_add(1, std::memory_order_acq_rel);
            state->handled.fetch_add(1, std::memory_order_relaxed);
            if (!state->stopHandlers.load(std::memory_order_relaxed))
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            state->inFlight.fetch_sub(1, std::memory_order_acq_rel);
        });

    // Pre-fill 200 items before workers start so queue stays continuously non-empty for a while.
    auto channel = service->inboundChannel();
    BOOST_REQUIRE(channel != nullptr);
    for (int i = 0; i < 200; ++i)
    {
        BOOST_CHECK(channel->push(makeInbound(session, GatewayMessageType::ForwardMessage, i)));
    }

    // Queue two ASIO sentinels directly onto each of the two pool io_contexts. Capture state by
    // value so an unexecuted sentinel on timeout cleanup never touches destroyed stack locals.
    auto ctx1 = host->testPool()->getIOService();
    auto ctx2 = host->testPool()->getIOService();
    BOOST_CHECK(ctx1 != ctx2);

    service->start();
    auto recordSentinel = [state]() {
        int h = state->handled.load(std::memory_order_relaxed);
        int prev = state->maxHandledAtSentinel.load();
        while (h > prev && !state->maxHandledAtSentinel.compare_exchange_weak(prev, h))
        {
        }
        state->sentinels.fetch_add(1);
    };
    boost::asio::post(*ctx1, recordSentinel);
    boost::asio::post(*ctx2, recordSentinel);

    // Sentinels must run well before all 200 pre-filled items are drained (workers yield every 16).
    BOOST_CHECK(
        waitForCondition([&]() { return state->sentinels.load() == 2; }, std::chrono::seconds(2)));
    BOOST_CHECK_LT(state->maxHandledAtSentinel.load(), 150);

    state->stopHandlers.store(true, std::memory_order_release);
    service->stop();
    // Completion barrier for handlers already inside dispatch; shared state also covers any
    // worker preempted between workerLoop's liveness check and handler entry.
    BOOST_CHECK(
        waitForCondition([&]() { return state->inFlight.load() == 0; }, std::chrono::seconds(2)));
    host->stop();
}

BOOST_AUTO_TEST_CASE(idleOwnerReleaseDestroysServiceAndStopsHost)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    std::weak_ptr<Service> weakService = service;
    service->start();
    BOOST_CHECK(service->active());

    // No external explicit stop(): releasing the last external Service owner must run ~Service
    // (acceptPump holds only weak Service) and stop the Host / cancel the accept wait.
    service.reset();
    BOOST_CHECK(weakService.expired());
    BOOST_CHECK(!host->haveNetwork());
    host->stop();
}

BOOST_AUTO_TEST_CASE(serviceStartAfterStopIsPermanentNoOp)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    std::atomic<int> calls{0};
    service->registerHandlerByMsgType(GatewayMessageType::ForwardMessage,
        [&](NetworkException, P2PSession::Ptr, Message) { calls.fetch_add(1); });

    service->start();
    auto session = makeP2PSession();
    auto channel1 = service->inboundChannel();
    BOOST_REQUIRE(channel1 != nullptr);
    BOOST_CHECK(task::syncWait(
        channel1->send(makeInbound(session, GatewayMessageType::ForwardMessage, 11))));
    BOOST_CHECK(waitForCondition([&]() { return calls.load() == 1; }, std::chrono::seconds(2)));

    service->stop();
    BOOST_CHECK(!service->active());
    BOOST_CHECK(channel1->closed());
    BOOST_CHECK(!host->haveNetwork());

    // One-shot contract: start() after stop() never reopens channels, restarts workers or Host.
    service->start();
    BOOST_CHECK(!service->active());
    BOOST_CHECK(service->inboundChannel() == channel1);
    BOOST_CHECK(channel1->closed());
    BOOST_CHECK(!host->haveNetwork());
    BOOST_CHECK(!channel1->push(makeInbound(session, GatewayMessageType::ForwardMessage, 12)));
    host->stop();
}

BOOST_AUTO_TEST_CASE(serviceStopBeforeFirstStartMakesLaterStartNoOp)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    service->stop();
    BOOST_CHECK(!service->active());
    auto channel = service->inboundChannel();
    BOOST_REQUIRE(channel != nullptr);
    BOOST_CHECK(channel->closed());

    service->start();
    BOOST_CHECK(!service->active());
    BOOST_CHECK(service->inboundChannel() == channel);
    BOOST_CHECK(channel->closed());
    BOOST_CHECK(!host->haveNetwork());
    host->stop();
}

BOOST_AUTO_TEST_CASE(realHostStartAfterStopIsPermanentNoOp)
{
    class OneShotProbeHost : public Host
    {
    public:
        using Host::Host;
        bool pushForTest(AcceptedConnection v)
        {
            return m_acceptChannel && m_acceptChannel->push(v);
        }
        bool channelClosedForTest() const { return m_acceptChannel && m_acceptChannel->closed(); }
    };

    auto pool = std::make_shared<IOServicePool>(2, "OneShotHostUT");
    auto asio = std::make_shared<ASIOInterface>(pool, "0.0.0.0", 0);
    asio->setSrvContext(boost::asio::ssl::context(boost::asio::ssl::context::tlsv12));
    auto host = std::make_shared<OneShotProbeHost>(nullptr, asio, nullptr);

    host->start();
    BOOST_CHECK(host->haveNetwork());

    auto session1 = std::make_shared<TestSession>();
    BOOST_CHECK(host->pushForTest(Host::AcceptedConnection{P2PInfo{}, session1}));
    BOOST_CHECK(task::syncWait(host->acceptSession()).session == session1);

    auto t0 = std::chrono::steady_clock::now();
    host->stop();
    BOOST_CHECK(!host->haveNetwork());
    BOOST_CHECK(host->channelClosedForTest());
    BOOST_CHECK_LT(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count(),
        5000);

    host->start();
    BOOST_CHECK(!host->haveNetwork());
    BOOST_CHECK(host->channelClosedForTest());
    auto session2 = std::make_shared<TestSession>();
    BOOST_CHECK(!host->pushForTest(Host::AcceptedConnection{P2PInfo{}, session2}));
}

BOOST_AUTO_TEST_CASE(concurrentInboundChannelAccessorAndFactoryAccess)
{
    auto factory = std::make_shared<SessionFactory>(
        P2PInfo("selfP2pID", "selfRawP2pID"), 1024, 65536, 4096, 65536, false);
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto host = std::make_shared<TestHost>(1, factory);
    service->setHost(host);
    service->start();
    auto channel = service->inboundChannel();
    BOOST_REQUIRE(channel != nullptr);
    BOOST_CHECK(factory->inboundChannel() == channel);

    std::atomic<bool> stop{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 3; ++i)
    {
        readers.emplace_back([&]() {
            while (!stop.load(std::memory_order_relaxed))
            {
                auto a = service->inboundChannel();
                auto b = factory->inboundChannel();
                (void)a;
                (void)b;
            }
        });
    }
    std::thread writer([&]() {
        for (int i = 0; i < 500; ++i)
        {
            factory->setInboundChannel(channel);
        }
        stop.store(true, std::memory_order_relaxed);
    });
    for (int i = 0; i < 200; ++i)
    {
        service->start();  // repeated start on running service must be a pure no-op
        BOOST_CHECK(service->inboundChannel() == channel);
    }
    writer.join();
    for (auto& t : readers)
    {
        t.join();
    }
    BOOST_CHECK(factory->inboundChannel() == channel);

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_CASE(workerSurvivesNonStdHandlerException)
{
    auto service = std::make_shared<Service>(P2PInfo("selfP2pID", "selfRawP2pID"));
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    std::atomic<int> seen{0};
    std::atomic<int> completed{0};
    service->registerHandlerByMsgType(
        GatewayMessageType::ForwardMessage, [&](NetworkException, P2PSession::Ptr, Message msg) {
            seen.fetch_add(1);
            if (msg.seq() == 1)
            {
                throw 42;  // non-std exception escaping onMessage
            }
            completed.fetch_add(1);
        });

    service->start();
    auto session = makeP2PSession();
    auto channel = service->inboundChannel();
    for (uint32_t seq = 1; seq <= 4; ++seq)
    {
        BOOST_CHECK(task::syncWait(
            channel->send(makeInbound(session, GatewayMessageType::ForwardMessage, seq))));
    }
    BOOST_CHECK(waitForCondition([&]() { return seen.load() == 4; }, std::chrono::seconds(2)));
    BOOST_CHECK(waitForCondition([&]() { return completed.load() == 3; }, std::chrono::seconds(2)));
    BOOST_CHECK(service->active());

    service->stop();
    host->stop();
}

namespace
{
class MockNetworkSocket : public SocketFace
{
public:
    MockNetworkSocket() : m_sslSocket(m_ioService, m_sslContext) {}

    bool isConnected() const override { return m_connected.load(); }
    void close() override { m_connected.store(false); }
    bi::tcp::endpoint remoteEndpoint(boost::system::error_code) override { return {}; }
    bi::tcp::endpoint localEndpoint(boost::system::error_code) override { return {}; }
    bi::tcp::socket& ref() override { return m_sslSocket.next_layer(); }
    ba::ssl::stream<bi::tcp::socket>& sslref() override { return m_sslSocket; }
    const NodeIPEndpoint& nodeIPEndpoint() const override { return m_nodeEndpoint; }
    void setNodeIPEndpoint(NodeIPEndpoint endpoint) override { m_nodeEndpoint = endpoint; }
    ba::io_context& ioService() override { return m_ioService; }

private:
    ba::io_context m_ioService;
    ba::ssl::context m_sslContext{ba::ssl::context::tlsv12};
    ba::ssl::stream<bi::tcp::socket> m_sslSocket;
    NodeIPEndpoint m_nodeEndpoint;
    std::atomic<bool> m_connected{true};
};

class ConnectSession : public SessionFace
{
public:
    ConnectSession() : m_socket(std::make_shared<MockNetworkSocket>()) {}

    void start() override
    {
        starts.fetch_add(1);
        m_active.store(true);
        if (onStart)
        {
            onStart();
        }
        bool expected = true;
        if (throwNonStdOnStart.compare_exchange_strong(expected, false))
        {
            m_active.store(false);
            throw 42;
        }
    }

    void disconnect(DisconnectReason) override
    {
        m_active.store(false);
        disconnects.fetch_add(1);
    }

    task::Task<std::optional<Message>> fastSendMessage(
        const Message&, ::ranges::any_view<bytesConstRef>, Options) override
    {
        co_return std::nullopt;
    }

    std::shared_ptr<SocketFace> socket() override { return m_socket; }
    void setBeforeMessageHandler(
        std::function<std::optional<bcos::Error>(SessionFace&, const Message&, uint32_t)> handler)
        override
    {
        beforeHandler = std::move(handler);
    }
    NodeIPEndpoint nodeIPEndpoint() const override { return m_socket->nodeIPEndpoint(); }
    bool active() const override { return m_active.load(); }
    std::size_t writeQueueSize() override { return 0; }

    std::function<void()> onStart;
    std::atomic<bool> throwNonStdOnStart{false};
    std::atomic<int> starts{0};
    std::atomic<int> disconnects{0};
    std::function<std::optional<bcos::Error>(SessionFace&, const Message&, uint32_t)> beforeHandler;

private:
    std::shared_ptr<MockNetworkSocket> m_socket;
    std::atomic<bool> m_active{true};
};

class ServiceProbe : public Service
{
public:
    using Service::Service;

    std::unique_lock<std::shared_mutex> lockSessionsForTest()
    {
        return std::unique_lock<std::shared_mutex>(x_sessions);
    }

    void markStoppedAndClearSessionsUnderSessionsLock()
    {
        m_state.store(State::Stopped, std::memory_order_release);
        m_sessions.clear();
    }

    void addP2PSessionForTest(const std::string& key, P2PSession::Ptr session)
    {
        std::unique_lock<std::shared_mutex> lock(x_sessions);
        m_sessions[key] = std::move(session);
    }
};

class FlakyAcceptHost : public TestHost
{
public:
    explicit FlakyAcceptHost(int failReceives) : TestHost(2), m_failReceives(failReceives) {}

    task::Task<Host::AcceptedConnection> acceptSession() override
    {
        int const attempt = m_receiveAttempts.fetch_add(1);
        if (attempt < m_failReceives.load())
        {
            throw std::runtime_error("injected transient receive failure");
        }
        co_return co_await Host::acceptSession();
    }

    std::atomic<int> receiveAttempts() const { return m_receiveAttempts.load(); }

private:
    std::atomic<int> m_failReceives;
    std::atomic<int> m_receiveAttempts{0};
};

class CountingSessionFactory : public SessionFactory
{
public:
    CountingSessionFactory()
      : SessionFactory(P2PInfo("selfHash", "selfRaw"), 4096, 65536, 4096, 65536, false)
    {}

    std::shared_ptr<SessionFace> createSession(Host&, std::shared_ptr<SocketFace> const&) override
    {
        created.fetch_add(1);
        return std::make_shared<ConnectSession>();
    }

    std::atomic<int> created{0};
};

class HandshakeProbeHost : public Host
{
public:
    HandshakeProbeHost(bcos::crypto::Hash::Ptr hash, std::shared_ptr<ASIOInterface> asio,
        std::shared_ptr<SessionFactory> factory)
      : Host(std::move(hash), std::move(asio), std::move(factory))
    {}

    void runHandshakeForTest(const boost::system::error_code& ec, std::shared_ptr<std::string> key,
        std::shared_ptr<SocketFace> socket)
    {
        handshakeServer(ec, std::move(key), std::move(socket));
    }
    std::size_t acceptQueueSizeForTest() const { return m_acceptChannel->stats().count; }
    bool acceptQueueClosedForTest() const { return m_acceptChannel->closed(); }
};

P2PInfo makePeerInfo(const std::string& tag)
{
    return P2PInfo(tag + "Hash", tag + "Raw");
}

void ensureProtocolCodec()
{
    bcos::protocol::g_BCOSConfig.setCodec(
        std::make_shared<bcostars::protocol::ProtocolInfoCodecImpl>());
}
}  // namespace

BOOST_AUTO_TEST_CASE(onConnectRejectsStaleAdmissionUnderSessionsLock)
{
    ensureProtocolCodec();
    auto service = std::make_shared<ServiceProbe>(P2PInfo("selfHash", "selfRaw"));
    auto host = std::make_shared<TestHost>(1);
    service->setHost(host);
    service->start();

    // Positive control: while service state is Running, registration succeeds normally.
    auto sCurrent = std::make_shared<ConnectSession>();
    service->onConnect(NetworkException{}, makePeerInfo("fresh"), sCurrent);
    BOOST_CHECK_EQUAL(sCurrent->starts.load(), 1);
    BOOST_CHECK(service->getP2PSessionByNodeId("freshRaw") != nullptr);

    // Reproduce a connection blocked entering x_sessions while stop's snapshot runs first:
    // after unlocking, onConnect revalidates state under x_sessions and rejects outside lock.
    auto s1 = std::make_shared<ConnectSession>();
    {
        auto lock = service->lockSessionsForTest();
        auto fut = std::async(std::launch::async,
            [&] { service->onConnect(NetworkException{}, makePeerInfo("staleRun"), s1); });
        service->markStoppedAndClearSessionsUnderSessionsLock();
        lock.unlock();
        BOOST_REQUIRE(fut.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        fut.get();
    }
    BOOST_CHECK_EQUAL(s1->starts.load(), 0);
    BOOST_CHECK_EQUAL(s1->disconnects.load(), 1);
    BOOST_CHECK(service->getP2PSessionByNodeId("staleRunRaw") == nullptr);

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_CASE(stopSessionSnapshotIncludesInFlightOnConnectRegistration)
{
    ensureProtocolCodec();
    auto service = std::make_shared<ServiceProbe>(P2PInfo("selfHash", "selfRaw"));
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);

    auto enteredPromise = std::make_shared<std::promise<void>>();
    auto releasePromise = std::make_shared<std::promise<void>>();
    auto releaseFuture = releasePromise->get_future().share();
    auto enteredOnce = std::make_shared<std::atomic<bool>>(false);

    auto blocker = std::make_shared<ConnectSession>();
    blocker->onStart = [enteredPromise, releaseFuture, enteredOnce]() mutable {
        bool expected = false;
        if (enteredOnce->compare_exchange_strong(expected, true))
        {
            enteredPromise->set_value();
        }
        releaseFuture.wait();
    };
    auto enteredFuture = enteredPromise->get_future();

    service->start();
    BOOST_REQUIRE(
        host->pushAcceptedForTest(Host::AcceptedConnection{makePeerInfo("blocked"), blocker}));
    BOOST_REQUIRE(enteredFuture.wait_for(std::chrono::seconds(2)) == std::future_status::ready);

    // Pump holds x_sessions inside onConnect -> start(). stop() must publish Stopped and then
    // wait on x_sessions for registration to publish, including this session in its snapshot.
    auto stopFuture = std::async(std::launch::async, [&] { service->stop(); });
    BOOST_CHECK(waitForCondition([&]() { return !service->active(); }, std::chrono::seconds(2)));
    BOOST_CHECK(stopFuture.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready);

    releasePromise->set_value();
    BOOST_REQUIRE(stopFuture.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    stopFuture.get();

    BOOST_CHECK_EQUAL(blocker->starts.load(), 1);
    BOOST_CHECK(blocker->disconnects.load() >= 1);
    BOOST_CHECK(service->getP2PSessionByNodeId("blockedRaw") == nullptr);
    BOOST_CHECK(service->sessionInfos().empty());
    host->stop();
}

BOOST_AUTO_TEST_CASE(acceptPumpStaysOnBoundChannelAndExitsOnChannelClose)
{
    ensureProtocolCodec();
    auto service = std::make_shared<ServiceProbe>(P2PInfo("selfHash", "selfRaw"));
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);
    service->start();

    // Pump consumes from Host's single accept channel.
    auto s1 = std::make_shared<ConnectSession>();
    BOOST_REQUIRE(host->pushAcceptedForTest(Host::AcceptedConnection{makePeerInfo("first"), s1}));
    BOOST_CHECK(
        waitForCondition([&]() { return service->getP2PSessionByNodeId("firstRaw") != nullptr; },
            std::chrono::seconds(2)));

    // Host::stop cancels its accept channel: pump exits and later items cannot be enqueued.
    host->stop();
    BOOST_CHECK(!host->haveNetwork());
    auto late = std::make_shared<ConnectSession>();
    BOOST_CHECK(!host->pushAcceptedForTest(Host::AcceptedConnection{makePeerInfo("late"), late}));
    BOOST_CHECK_EQUAL(late->starts.load(), 0);

    service->stop();
    BOOST_CHECK(service->sessionInfos().empty());
    BOOST_CHECK(service->getP2PSessionByNodeId("firstRaw") == nullptr);
}

BOOST_AUTO_TEST_CASE(acceptPumpSurvivesTransientReceiveAndNonStdHandlerException)
{
    ensureProtocolCodec();
    auto service = std::make_shared<ServiceProbe>(P2PInfo("selfHash", "selfRaw"));
    auto host = std::make_shared<FlakyAcceptHost>(1);
    service->setHost(host);
    service->start();

    // First receive failed once with std::runtime_error; pump must back off briefly and re-arm.
    BOOST_REQUIRE(
        waitForCondition([&]() { return host->receiveAttempts() >= 2; }, std::chrono::seconds(3)));

    auto bad = std::make_shared<ConnectSession>();
    bad->throwNonStdOnStart.store(true);
    auto good = std::make_shared<ConnectSession>();
    BOOST_REQUIRE(host->pushAcceptedForTest(Host::AcceptedConnection{makePeerInfo("bad"), bad}));
    BOOST_REQUIRE(host->pushAcceptedForTest(Host::AcceptedConnection{makePeerInfo("good"), good}));

    BOOST_CHECK(
        waitForCondition([&]() { return service->getP2PSessionByNodeId("goodRaw") != nullptr; },
            std::chrono::seconds(3)));
    BOOST_CHECK(service->getP2PSessionByNodeId("badRaw") == nullptr);
    BOOST_CHECK(bad->disconnects.load() >= 1);
    BOOST_CHECK_EQUAL(good->starts.load(), 1);
    BOOST_CHECK(service->active());
    BOOST_CHECK(host->receiveAttempts() >= 4);

    service->stop();
    host->stop();
}

BOOST_AUTO_TEST_CASE(lateHandshakeAfterStopIsRejectedWithoutRestart)
{
    auto pool = std::make_shared<IOServicePool>(2, "LateHandshakeUT");
    auto asio = std::make_shared<ASIOInterface>(pool, "0.0.0.0", 0);
    asio->setSrvContext(boost::asio::ssl::context(boost::asio::ssl::context::tlsv12));
    auto factory = std::make_shared<CountingSessionFactory>();
    auto host = std::make_shared<HandshakeProbeHost>(
        std::make_shared<bcos::crypto::Keccak256>(), asio, factory);

    host->start();
    auto key = std::make_shared<std::string>("latePeerRaw#agency#name");

    // Positive control while running: handshake result is pushed into the immutable channel.
    host->runHandshakeForTest(
        boost::system::error_code{}, key, std::make_shared<MockNetworkSocket>());
    BOOST_CHECK_EQUAL(factory->created.load(), 1);
    BOOST_REQUIRE_EQUAL(host->acceptQueueSizeForTest(), 1U);
    auto drained = task::syncWait(host->acceptSession());
    BOOST_CHECK(drained.session != nullptr);
    BOOST_CHECK_EQUAL(host->acceptQueueSizeForTest(), 0U);

    host->stop();
    BOOST_CHECK(host->acceptQueueClosedForTest());
    BOOST_CHECK(!host->haveNetwork());

    // Late handshake completing after stop(): Host state is permanently Stopped, so it
    // cannot create a session or publish anywhere, and a later start() cannot reopen Host.
    host->runHandshakeForTest(
        boost::system::error_code{}, key, std::make_shared<MockNetworkSocket>());
    BOOST_CHECK_EQUAL(factory->created.load(), 1);
    BOOST_CHECK_EQUAL(host->acceptQueueSizeForTest(), 0U);

    host->start();
    BOOST_CHECK(!host->haveNetwork());
    BOOST_CHECK(host->acceptQueueClosedForTest());
}

BOOST_AUTO_TEST_CASE(beforeMessageHookKeepsWeakServiceNoRawThisAfterOwnerRelease)
{
    ensureProtocolCodec();
    auto service = std::make_shared<ServiceProbe>(P2PInfo("selfHash", "selfRaw"));
    auto host = std::make_shared<TestHost>(2);
    service->setHost(host);
    service->start();

    auto session = std::make_shared<ConnectSession>();
    service->onConnect(NetworkException{}, makePeerInfo("outboundHook"), session);
    BOOST_REQUIRE(static_cast<bool>(session->beforeHandler));
    BOOST_CHECK(session->beforeHandler(*session, Message{}, 100) == std::nullopt);

    service->stop();
    std::weak_ptr<Service> weakService = service;
    service.reset();
    BOOST_CHECK(weakService.expired());

    auto result = session->beforeHandler(*session, Message{}, 100);
    BOOST_REQUIRE(result.has_value());
    BOOST_CHECK_EQUAL(
        static_cast<int>(result->errorCode()), static_cast<int>(P2PExceptionType::Disconnect));
}

BOOST_AUTO_TEST_CASE(lastServiceOwnerReleaseOnSinglePoolWorkerDoesNotSelfBlockStop)
{
    auto pool = std::make_shared<IOServicePool>(1, "SingleIoPoolStop");
    auto asio = std::make_shared<ASIOInterface>(pool, "0.0.0.0", 0);
    asio->setSrvContext(boost::asio::ssl::context(boost::asio::ssl::context::tlsv12));
    auto host = std::make_shared<Host>(nullptr, asio, nullptr);
    auto service = std::make_shared<Service>(P2PInfo("selfHash", "selfRaw"));
    service->setHost(host);
    service->start();
    BOOST_CHECK(service->active());
    BOOST_CHECK(host->haveNetwork());

    std::weak_ptr<Service> weakService = service;
    std::weak_ptr<Host> weakHost = host;
    auto releasedOnPool = std::make_shared<std::promise<void>>();
    auto releasedFuture = releasedOnPool->get_future();
    auto startTime = std::chrono::steady_clock::now();

    // Run on the pool's single worker with an outstanding async_accept still armed: releasing
    // the last Service ref runs ~Service -> stop() on that very worker. Pre-fix Host::stop waited
    // 10s on its own executor's cancelAcceptor; now stop returns immediately after offloading the
    // blocking barrier to a detached non-pool thread.
    asio->post([s = std::move(service), h = std::move(host), releasedOnPool]() mutable {
        s.reset();
        h.reset();
        releasedOnPool->set_value();
    });

    BOOST_REQUIRE(releasedFuture.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    auto const elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - startTime)
                               .count();
    BOOST_CHECK_LT(elapsedMs, 3000);
    BOOST_CHECK(weakService.expired());

    // Offloaded barrier waits acceptLoop exit on a non-pool thread, releases its Host keepalive
    // there and lets ~IOServicePool join pool threads cleanly (no self-detach teardown path).
    BOOST_CHECK(waitForCondition([&]() { return weakHost.expired(); }, std::chrono::seconds(5)));
}

BOOST_AUTO_TEST_CASE(poolDestructorDrainsQueuedHandlersBeforeStoppingThreads)
{
    auto pool = std::make_shared<IOServicePool>(2, "PoolDrainUT");
    auto io0 = pool->getIOService();
    auto io1 = pool->getIOService();
    BOOST_REQUIRE(io0 != io1);

    auto ran0 = std::make_shared<std::atomic<bool>>(false);
    auto ran1 = std::make_shared<std::atomic<bool>>(false);
    boost::asio::post(*io0, [ran0]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        ran0->store(true);
    });
    boost::asio::post(*io1, [ran1]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        ran1->store(true);
    });

    // ~IOServicePool runs its drain barriers BEFORE io_context::stop(), so these handlers execute
    // on their pool worker threads (not dropped unexecuted) and all threads are joined on return.
    pool.reset();
    BOOST_CHECK(ran0->load());
    BOOST_CHECK(ran1->load());
}

BOOST_AUTO_TEST_CASE(p2pSessionStopIsIdempotentAndDisconnectsEvenWhenSessionInactive)
{
    auto session = std::make_shared<ConnectSession>();
    auto p2pSession = std::make_shared<P2PSession>();
    p2pSession->setSession(session);

    p2pSession->start();
    BOOST_CHECK(p2pSession->active());
    BOOST_CHECK_EQUAL(session->starts.load(), 1);

    // Simulate the underlying session having already dropped on its own: active() is now false,
    // but P2PSession::stop() must still run disconnect() once to settle all teardown paths.
    session->disconnect(DisconnectReason::TCPError);
    BOOST_REQUIRE(!session->active());
    BOOST_REQUIRE_EQUAL(session->disconnects.load(), 1);

    p2pSession->stop(ClientQuit);
    BOOST_CHECK(!p2pSession->active());
    BOOST_CHECK_EQUAL(session->disconnects.load(), 2);

    p2pSession->stop(ClientQuit);
    BOOST_CHECK_EQUAL(session->disconnects.load(), 2);
}

BOOST_AUTO_TEST_CASE(p2pSessionOneShotStartAfterStopAndStopBeforeStart)
{
    auto session1 = std::make_shared<ConnectSession>();
    auto p2pSession1 = std::make_shared<P2PSession>();
    p2pSession1->setSession(session1);
    p2pSession1->start();
    p2pSession1->stop(ClientQuit);
    p2pSession1->start();
    BOOST_CHECK(!p2pSession1->active());
    BOOST_CHECK_EQUAL(session1->starts.load(), 1);
    BOOST_CHECK_EQUAL(session1->disconnects.load(), 1);

    auto session2 = std::make_shared<ConnectSession>();
    auto p2pSession2 = std::make_shared<P2PSession>();
    p2pSession2->setSession(session2);
    p2pSession2->stop(ClientQuit);
    p2pSession2->start();
    BOOST_CHECK(!p2pSession2->active());
    BOOST_CHECK_EQUAL(session2->starts.load(), 0);
    BOOST_CHECK_EQUAL(session2->disconnects.load(), 1);
}

BOOST_AUTO_TEST_CASE(p2pSessionConcurrentStartStartsSessionOnce)
{
    auto session = std::make_shared<ConnectSession>();
    auto p2pSession = std::make_shared<P2PSession>();
    p2pSession->setSession(session);

    constexpr int kThreads = 8;
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int i = 0; i < kThreads; ++i)
    {
        threads.emplace_back([&] {
            while (!go.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            p2pSession->start();
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& thread : threads)
    {
        thread.join();
    }

    BOOST_CHECK(p2pSession->active());
    BOOST_CHECK_EQUAL(session->starts.load(), 1);
    p2pSession->stop(ClientQuit);
    BOOST_CHECK_EQUAL(session->disconnects.load(), 1);
}

BOOST_AUTO_TEST_CASE(serviceStopDisconnectsEachSessionExactlyOnce)
{
    auto service = std::make_shared<ServiceProbe>(P2PInfo("selfHash", "selfRaw"));
    auto host = std::make_shared<TestHost>(1);
    service->setHost(host);
    service->start();

    auto session = std::make_shared<ConnectSession>();
    auto p2pSession = std::make_shared<P2PSession>();
    p2pSession->setSession(session);
    p2pSession->start();
    service->addP2PSessionForTest("peerRaw", p2pSession);
    BOOST_REQUIRE_EQUAL(session->starts.load(), 1);

    service->stop();
    BOOST_CHECK_EQUAL(session->disconnects.load(), 1);
    BOOST_CHECK(!p2pSession->active());

    service->stop();
    BOOST_CHECK_EQUAL(session->disconnects.load(), 1);
    host->stop();
}

BOOST_AUTO_TEST_CASE(serviceStartWithStoppedHostIsTerminalAndStopsCleanly)
{
    auto service = std::make_shared<Service>(P2PInfo("selfHash", "selfRaw"));
    auto host = std::make_shared<TestHost>(1);
    host->stop();
    BOOST_REQUIRE(!host->haveNetwork());
    service->setHost(host);

    service->start();
    BOOST_CHECK(!service->active());
    auto channel = service->inboundChannel();
    BOOST_REQUIRE(channel != nullptr);
    BOOST_CHECK(channel->closed());
    BOOST_CHECK(!host->haveNetwork());

    // start() after the failed start must be a permanent no-op.
    service->start();
    BOOST_CHECK(!service->active());
    BOOST_CHECK(service->inboundChannel() == channel);
    BOOST_CHECK(channel->closed());
    service->stop();
}

BOOST_AUTO_TEST_SUITE_END()
