/** @file Service.cpp
 *  @author chaychen
 *  @date 20180910
 */

#include "bcos-gateway/libp2p/Service.h"
#include "bcos-framework/Common.h"
#include "bcos-framework/protocol/GlobalConfig.h"
#include "bcos-gateway/libnetwork/ASIOInterface.h"
#include "bcos-gateway/libnetwork/Common.h"  // for SocketFace
#include "bcos-gateway/libnetwork/Message.h"
#include "bcos-gateway/libnetwork/SocketFace.h"  // for SocketFace
#include "bcos-gateway/libp2p/Common.h"
#include "bcos-gateway/libp2p/P2PInterface.h"  // for SessionCallbackFunc...
#include "bcos-gateway/libp2p/P2PSession.h"    // for P2PSession
#include "bcos-utilities/BoostLog.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/LogStream.h"
#include <bcos-task/Deadline.h>
#include <bcos-task/FireAwaitable.h>
#include <bcos-task/Wait.h>
#include <boost/random.hpp>
#include <boost/throw_exception.hpp>
#include <algorithm>
#include <chrono>
#include <range/v3/view/single.hpp>
#include <ranges>
#include <shared_mutex>
#include <thread>
#include <utility>

// windows.h defines ERROR as 0; keep BCOS_LOG(ERROR) valid under Unity builds (see Worker.cpp).
#ifdef ERROR
#undef ERROR
#endif

using namespace bcos;
using namespace bcos::gateway;
using namespace bcos::protocol;

static const uint32_t CHECK_INTERVAL = 10000;

namespace
{
void safeDisconnect(const SessionFace::Ptr& session, DisconnectReason reason) noexcept
{
    if (!session)
    {
        return;
    }
    try
    {
        session->disconnect(reason);
    }
    catch (...)
    {}
}

bool pumpStopped(std::weak_ptr<Service> const& weak, std::shared_ptr<Host> const& host) noexcept
{
    auto self = weak.lock();
    return !self || !self->active() || !host || !host->haveNetwork();
}

bcos::task::Task<void> backoffSleep(std::shared_ptr<Host> host, uint32_t ms)
{
    try
    {
        if (host && host->asioInterface())
        {
            (void)co_await task::awaitableSleep(host->asioInterface()->ioContext(), ms);
            co_return;
        }
    }
    catch (...)
    {}
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
}  // namespace

Service::Service(P2PInfo const& _p2pInfo) : m_selfInfo(_p2pInfo), m_nodeID(m_selfInfo.rawP2pID)
{
    m_msgHandlers.fill(nullptr);
    m_localProtocol = g_BCOSConfig.protocolInfo(ProtocolModuleID::GatewayService);

    SERVICE_LOG(INFO) << LOG_BADGE("Service::Service") << LOG_DESC("local protocol")
                      << LOG_KV("protocolModuleID", m_localProtocol->protocolModuleID())
                      << LOG_KV("version", m_localProtocol->version())
                      << LOG_KV("minVersion", m_localProtocol->minVersion())
                      << LOG_KV("maxVersion", m_localProtocol->maxVersion());

    m_codec = g_BCOSConfig.codec();
    // Process handshake packet logic, handshake protocol and determine
    // the version, when handshake finished the version field of Message
    // should be set
    registerHandlerByMsgType(GatewayMessageType::Handshake,
        [this](NetworkException exception, std::shared_ptr<P2PSession> session, Message message) {
            onReceiveProtocol(std::move(exception), std::move(session), message);
        });

    registerHandlerByMsgType(GatewayMessageType::Heartbeat,
        [this](NetworkException exception, std::shared_ptr<P2PSession> session, Message message) {
            onReceiveHeartbeat(std::move(exception), std::move(session), message);
        });
}

Service::~Service()
{
    stop();
}

void Service::start()
{
    // One-shot lifecycle: start once per instance; any repeated start or start after stop is a
    // pure no-op and never touches channels, factory or Host.
    State expected = State::Created;
    if (!m_state.compare_exchange_strong(expected, State::Running, std::memory_order_acq_rel))
    {
        return;
    }

    std::shared_ptr<InboundChannel> channel;
    std::size_t workerCount = 0;
    {
        std::unique_lock lock(x_inboundChannel);
        ensureInboundChannelLocked();
        channel = m_inboundChannel;
        workerCount = m_inboundWorkerCount;
    }

    auto weakSelf = weak_from_this();
    for (std::size_t i = 0; i < workerCount; ++i)
    {
        task::wait(workerLoop(weakSelf, channel));
    }
    // If a concurrent stop() intervened while launching workers, workers see Stopped state /
    // closed channel and exit on their own; skip starting Host and acceptPump.
    if (!running())
    {
        return;
    }
    if (m_host)
    {
        m_host->start();
        if (m_host->haveNetwork())
        {
            task::wait(acceptPump(m_host, weakSelf));
            heartBeat();
        }
        else
        {
            // Host failed to bring network up: run full idempotent stop() so this Service is
            // terminally Stopped (cannot be restarted) and Host/channel/workers are cleaned up.
            stop();
        }
    }
}

void Service::stop()
{
    bool firstStop =
        (m_state.exchange(State::Stopped, std::memory_order_acq_rel) != State::Stopped);

    // Host::stop() is idempotent: external threads wait for acceptLoop exit inside it while pool
    // worker threads never block on their own executor. Close jobs posted by drop() run on socket
    // executors and are drained by ~IOServicePool before pool destruction.
    if (m_host)
    {
        m_host->stop();
    }
    if (!firstStop)
    {
        return;
    }

    if (m_timer)
    {
        m_timer->cancel();
    }

    std::vector<P2PSession::Ptr> sessions;
    {
        std::unique_lock lock(x_sessions);
        sessions.reserve(m_sessions.size());
        for (auto& entry : m_sessions)
        {
            sessions.emplace_back(entry.second);
        }
        m_sessions.clear();
    }

    std::shared_ptr<InboundChannel> channel;
    {
        std::shared_lock lock(x_inboundChannel);
        channel = m_inboundChannel;
    }
    if (channel)
    {
        channel->cancel(std::make_exception_ptr(
            NetworkException(P2PExceptionType::Disconnect, "ServiceStopped")));
    }

    for (auto const& session : sessions)
    {
        if (!session)
        {
            continue;
        }
        // P2PSession::stop() is one-shot and always disconnects its Session (whose drop() is
        // also idempotent), so no separate Session::disconnect() pass is needed here.
        try
        {
            session->stop(ClientQuit);
        }
        catch (...)
        {}
    }
}

std::shared_ptr<InboundChannel> Service::createInboundChannel()
{
    return std::make_shared<InboundChannel>(
        [weakSelf = weak_from_this()](std::function<void()> wake) {
            auto self = weakSelf.lock();
            if (self && self->m_host && self->m_host->haveNetwork())
            {
                self->m_host->asioInterface()->post(std::move(wake));
            }
            else
            {
                wake();
            }
        },
        DEFAULT_INBOUND_QUEUE_SIZE, DEFAULT_INBOUND_QUEUE_BYTES, inboundMessageBytes);
}

void Service::ensureInboundChannel()
{
    std::unique_lock lock(x_inboundChannel);
    ensureInboundChannelLocked();
}

void Service::ensureInboundChannelLocked()
{
    if (!m_inboundChannel || m_inboundChannel->closed())
    {
        m_inboundChannel = createInboundChannel();
    }
    if (m_host && m_host->sessionFactory())
    {
        m_host->sessionFactory()->setInboundChannel(m_inboundChannel);
    }
    if (m_inboundWorkerCount == 0)
    {
        auto poolWorkers =
            (m_host && m_host->asioInterface()) ? m_host->asioInterface()->ioWorkerCount() : 0;
        m_inboundWorkerCount =
            poolWorkers > 0 ? poolWorkers : std::max(1u, std::thread::hardware_concurrency());
    }
}

bcos::task::Task<void> Service::acceptPump(
    std::shared_ptr<Host> _host, std::weak_ptr<Service> _weakSelf)
{
    // Holds Host (strong) and Service (weak) while suspended; Host owns one immutable accept
    // channel for its lifetime and cancels it on stop(). Only lifecycle conditions retire pump.
    std::uint32_t backoffMs = 10;
    while (_host)
    {
        Host::AcceptedConnection accepted;
        bool receiveFailed = false;
        try
        {
            accepted = co_await _host->acceptSession();
        }
        catch (...)
        {
            if (pumpStopped(_weakSelf, _host))
            {
                co_return;
            }
            receiveFailed = true;
            SERVICE_LOG(WARNING) << LOG_DESC("accept pump receive failed; retrying")
                                 << LOG_KV(
                                        "what", boost::current_exception_diagnostic_information());
        }

        if (receiveFailed)
        {
            co_await backoffSleep(_host, backoffMs);
            backoffMs = std::min<std::uint32_t>(backoffMs * 2, 200);
            continue;
        }

        backoffMs = 10;
        if (pumpStopped(_weakSelf, _host))
        {
            safeDisconnect(accepted.session, ClientQuit);
            co_return;
        }
        try
        {
            if (auto self = _weakSelf.lock())
            {
                self->onConnect(NetworkException{}, accepted.p2pInfo, std::move(accepted.session));
            }
        }
        catch (...)
        {
            SERVICE_LOG(WARNING) << LOG_DESC("accept connection handler exception")
                                 << LOG_KV(
                                        "what", boost::current_exception_diagnostic_information());
        }
    }
}

bcos::task::Task<void> Service::workerLoop(
    std::weak_ptr<Service> _weakSelf, std::shared_ptr<InboundChannel> _channel)
{
    // Pull one item at a time (work-conserving across workers), and yield back to the pool
    // executor every budgetPerTurn items so socket IO is never starved when the queue stays full.
    // Transient scheduling/dispatch exceptions do not retire a worker; only Service stop,
    // loss of Service or channel close does.
    constexpr std::size_t budgetPerTurn = 16;
    auto yieldPoster = [_weakSelf](std::function<void()> fn) {
        if (auto self = _weakSelf.lock(); self && self->m_host && self->m_host->asioInterface())
        {
            self->m_host->asioInterface()->post(std::move(fn));
        }
    };
    while (true)
    {
        try
        {
            for (std::size_t i = 0; i < budgetPerTurn; ++i)
            {
                InboundMessage inbound = co_await _channel->recv();
                auto self = _weakSelf.lock();
                if (!self || !self->running())
                {
                    co_return;
                }
                try
                {
                    self->dispatchInbound(std::move(inbound));
                }
                catch (...)
                {
                    SERVICE_LOG(WARNING)
                        << LOG_DESC("inbound worker dispatch failed")
                        << LOG_KV("what", boost::current_exception_diagnostic_information());
                }
            }
            // Cooperative yield via FireAwaitable's proven resume protocol (symmetric transfer
            // before initiation, disarm-before-resume, destructor rescue when executor drops the
            // posted handler unexecuted). Avoids a bespoke yield state machine in Service.
            (void)co_await task::makeFireAwaitable<boost::system::error_code>(
                [yieldPoster](auto handler) mutable {
                    auto sharedHandler =
                        std::make_shared<std::decay_t<decltype(handler)>>(std::move(handler));
                    yieldPoster([sharedHandler]() mutable {
                        (*sharedHandler)(boost::system::error_code{});
                    });
                },
                boost::asio::error::operation_aborted);
        }
        catch (...)
        {
            auto self = _weakSelf.lock();
            if (!self || !self->running() || _channel->closed())
            {
                co_return;
            }
            SERVICE_LOG(WARNING) << LOG_DESC(
                                        "inbound worker iteration failed, keeping worker alive")
                                 << LOG_KV(
                                        "what", boost::current_exception_diagnostic_information());
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

void Service::dispatchInbound(InboundMessage&& _inbound)
{
    auto p2pSession = _inbound.p2pSession.lock();
    if (!p2pSession)
    {
        return;
    }
    auto session = p2pSession->session();
    if (!session || !session->active())
    {
        return;
    }
    onMessage(
        NetworkException{}, session, std::move(_inbound.message), std::move(_inbound.p2pSession));
}

void Service::onSessionClosed(NetworkException _error, P2PSession::Ptr _p2pSession)
{
    if (!_p2pSession)
    {
        return;
    }
    try
    {
        if (_error.errorCode() == 0)
        {
            _error = NetworkException(P2PExceptionType::Disconnect, "PeerDisconnected");
        }
        _p2pSession->stop(UserReason);
        onDisconnect(std::move(_error), std::move(_p2pSession));
    }
    catch (std::exception const& e)
    {
        SERVICE_LOG(WARNING) << LOG_DESC("onSessionClosed exception")
                             << LOG_KV("what", boost::diagnostic_information(e));
    }
}

void Service::heartBeat()
{
    if (!running())
    {
        return;
    }

    // FIB-186 (vector D): snapshot the static-node list under x_nodes and release it BEFORE calling
    // isConnected()/connect(), both of which take x_sessions. Holding x_nodes across an
    // x_sessions acquisition here is the reverse of the order onConnect uses (x_sessions ->
    // x_nodes, via updateStaticNodes), which deadlocks under connection churn: onConnect holds
    // x_sessions(W) waiting for x_nodes(W) while heartBeat holds x_nodes(R) waiting for
    // x_sessions(R). Copying the list then dropping x_nodes makes every path acquire x_sessions
    // before x_nodes.
    std::vector<std::pair<NodeIPEndpoint, P2pID>> staticNodes;
    {
        std::shared_lock nodeLock(x_nodes);
        staticNodes.assign(m_staticNodes.begin(), m_staticNodes.end());
    }

    // Reconnect all nodes
    for (auto& it : staticNodes)
    {
        /// exclude myself
        if (it.second == id())
        {
            continue;
        }
        if (!it.second.empty() && isConnected(it.second))
        {
            SERVICE_LOG(TRACE) << LOG_DESC("heartBeat ignore connected")
                               << LOG_KV("endpoint", it.first)
                               << LOG_KV("nodeid", printShortP2pID(it.second));
            continue;
        }
        SERVICE_LOG(DEBUG) << LOG_DESC("heartBeat try to reconnect")
                           << LOG_KV("endpoint", it.first);
        // detached: each reconnect runs in its own coroutine so a stalled connect cannot block the
        // heartBeat pass; the connection result is fed to onConnect exactly like the old callback
        // (error-only on failure; success carries the established session)
        task::wait([](std::shared_ptr<Service> _service,
                       NodeIPEndpoint _endpoint) -> task::Task<void> {
            try
            {
                auto [error, p2pInfo, session] = co_await _service->m_host->connect(_endpoint);
                if (session || error.errorCode() != 0)
                {
                    _service->onConnect(std::move(error), p2pInfo, std::move(session));
                }
            }
            catch (...)
            {
                SERVICE_LOG(WARNING)
                    << LOG_DESC("heartBeat reconnect exception") << LOG_KV("endpoint", _endpoint)
                    << LOG_KV("what", boost::current_exception_diagnostic_information());
            }
        }(shared_from_this(), it.first));
    }

    std::shared_lock sessionLock(x_sessions);
    SERVICE_LOG(INFO) << METRIC << LOG_DESC("heartBeat")
                      << LOG_KV("connected count", m_sessions.size());
    for (auto const& it : m_sessions)
    {
        auto session = it.second;
        auto queueSize = session->session()->writeQueueSize();
        if (queueSize > 0)
        {
            SERVICE_LOG(INFO) << METRIC << LOG_DESC("heartBeat")
                              << LOG_KV("endpoint", session->session()->nodeIPEndpoint())
                              << LOG_KV("write queue size", queueSize);
        }
        else
        {
            SERVICE_LOG(DEBUG) << METRIC << LOG_DESC("heartBeat")
                               << LOG_KV("endpoint", session->session()->nodeIPEndpoint())
                               << LOG_KV("write queue size", queueSize);
        }
    }
    sessionLock.unlock();

    auto self = std::weak_ptr<Service>(shared_from_this());
    m_timer.emplace(m_host->asioInterface()->newTimer(CHECK_INTERVAL));
    m_timer->async_wait([self](const boost::system::error_code& error) {
        if (error)
        {
            SERVICE_LOG(WARNING) << "timer canceled" << LOG_KV("code", error);
            return;
        }
        auto service = self.lock();
        if (service && service->host()->haveNetwork())
        {
            service->heartBeat();
        }
    });
}

/// update the staticNodes
void Service::updateStaticNodes(std::shared_ptr<SocketFace> const& _s, P2pID const& nodeID)
{
    NodeIPEndpoint endpoint(_s->nodeIPEndpoint());
    std::unique_lock nodeLock(x_nodes);
    auto it = m_staticNodes.find(endpoint);
    // modify m_staticNodes(including accept cases, namely the client endpoint)
    if (it != m_staticNodes.end())
    {
        SERVICE_LOG(DEBUG) << LOG_DESC("updateStaticNodes")
                           << LOG_KV("nodeid", printShortP2pID(nodeID))
                           << LOG_KV("endpoint", endpoint);
        it->second = nodeID;
    }
    else
    {
        SERVICE_LOG(DEBUG) << LOG_DESC("updateStaticNodes can't find endpoint")
                           << LOG_KV("nodeid", printShortP2pID(nodeID))
                           << LOG_KV("endpoint", endpoint);
    }
}

void Service::onConnect(
    NetworkException e, P2PInfo const& p2pInfo, std::shared_ptr<SessionFace> session)
{
    P2pID p2pID = p2pInfo.rawP2pID;
    std::string peer = "unknown";
    if (session)
    {
        peer = session->nodeIPEndpoint().address() + ":" +
               std::to_string(session->nodeIPEndpoint().port());
    }
    if (e.errorCode())
    {
        // DEBUG: every error path in Host::connect has already logged its cause
        // (PeerConnectFailed, rate limited per endpoint; HandshakeFailed; the session-cap
        // WARNING; the client-connect exception ERROR), and the heartbeat retries a down static
        // peer every few seconds
        SERVICE_LOG(DEBUG) << LOG_DESC("onConnect") << LOG_KV("code", e.errorCode())
                           << LOG_KV("p2pid", printShortP2pID(p2pID))
                           << LOG_KV("nodeName", p2pInfo.nodeName) << LOG_KV("endpoint", peer)
                           << LOG_KV("message", e.what());

        return;
    }

    SERVICE_LOG(DEBUG) << LOG_DESC("onConnect") << LOG_KV("p2pid", printShortP2pID(p2pID))
                       << LOG_KV("endpoint", peer);

    if (p2pID == id())
    {
        SERVICE_LOG(TRACE) << "Disconnect self";
        updateStaticNodes(session->socket(), id());
        session->disconnect(DuplicatePeer);
        return;
    }

    auto p2pSession = std::make_shared<P2PSession>();
    p2pSession->setSession(session);
    p2pSession->setP2PInfo(p2pInfo);
    p2pSession->setService(weak_from_this());
    p2pSession->setProtocolInfo(m_localProtocol);

    // x_sessions is both the session-map lock and the linearization point against Service::stop()'s
    // snapshot: stop() publishes Stopped (and never restarts) BEFORE locking x_sessions, so any
    // registration acquiring x_sessions after stop's snapshot observes Stopped and rejects.
    std::unique_lock lock(x_sessions);
    bool const staleAdmission = !running() || !m_host || !m_host->haveNetwork();
    if (staleAdmission)
    {
        lock.unlock();
        safeDisconnect(session, ClientQuit);
        return;
    }

    auto existedSession = getP2PSessionByNodeIdWithoutLock(p2pID);
    if (existedSession && existedSession->active())
    {
        SERVICE_LOG(DEBUG) << "Disconnect duplicate peer" << LOG_KV("p2pid", printShortP2pID(p2pID))
                           << LOG_KV("endpoint", peer);
        updateStaticNodes(session->socket(), p2pID);
        session->disconnect(DuplicatePeer);
        return;
    }
    // Bind pull-path context and handlers before starting the read loop (p2pSession->start()).
    // Both callbacks hold Service weakly so a retained Session cannot keep a stopped Service
    // alive or dereference a destroyed Service through raw `this`.
    session->setP2PSession(p2pSession);
    session->setBeforeMessageHandler(
        [weakService = weak_from_this()](SessionFace& _session, const Message& message,
            uint32_t wireLength) -> std::optional<bcos::Error> {
            if (auto service = weakService.lock())
            {
                return service->onBeforeMessage(_session, message, wireLength);
            }
            return bcos::Error::buildError("", P2PExceptionType::Disconnect, "ServiceStopped");
        });
    session->setCloseHandler(
        [weakService = weak_from_this(), p2pSessionWeak = std::weak_ptr<P2PSession>(p2pSession)](
            NetworkException e, SessionFace::Ptr) mutable {
            auto service = weakService.lock();
            auto p2p = p2pSessionWeak.lock();
            if (service && p2p)
            {
                service->onSessionClosed(std::move(e), std::move(p2p));
            }
        });

    bool const insertedNew = (existedSession == nullptr);
    try
    {
        p2pSession->start();
        sendProtocol(p2pSession);
        updateStaticNodes(session->socket(), p2pID);

        m_sessions[p2pID] = p2pSession;
    }
    catch (...)
    {
        // Never leave a started session outside m_sessions or untracked on exception.
        lock.unlock();
        safeDisconnect(session, ClientQuit);
        throw;
    }
    lock.unlock();
    if (insertedNew && running())
    {
        callNewSessionHandlers(p2pSession);
    }
    // accepted sockets are bound to the listen port, dialled ones to an ephemeral port
    bool inbound = session->socket()->localEndpoint().port() == m_host->listenPort();
    SERVICE_LOG(INFO) << LOG_DESC("PeerConnected") << LOG_KV("peer", printShortP2pID(p2pID))
                      << LOG_KV("endpoint", session->nodeIPEndpoint())
                      << LOG_KV("direction", inbound ? "in" : "out")
                      << LOG_KV("shortP2pid", printShortP2pID(p2pInfo.p2pID));
}

void Service::onDisconnect(NetworkException e, P2PSession::Ptr p2pSession)
{
    // handle all registered handlers
    for (const auto& handler : m_disconnectionHandlers)
    {
        handler(e, p2pSession);
    }
    auto session = getP2PSessionByNodeId(p2pSession->p2pID());
    if (session && session == p2pSession)
    {
        SERVICE_LOG(TRACE) << "Service onDisconnect and remove from sessions"
                           << LOG_KV("p2pid", p2pSession->printP2pID())
                           << LOG_KV("endpoint", p2pSession->session()->nodeIPEndpoint());
        {
            std::unique_lock l(x_sessions);
            m_sessions.erase(p2pSession->p2pID());
        }
        callDeleteSessionHandlers(p2pSession);

        if (e.errorCode() == P2PExceptionType::DuplicateSession)
        {
            return;
        }
        // Session::drop() puts the disconnectReasonTag into the exception message
        std::string_view reason = "error";
        if (e.errorCode() == P2PExceptionType::NetworkTimeout)
        {
            reason = "timeout";
        }
        else if (e.errorCode() == P2PExceptionType::Disconnect)
        {
            reason = e.what();
        }
        SERVICE_LOG(INFO) << LOG_DESC("PeerDisconnected")
                          << LOG_KV("peer", p2pSession->printP2pID())
                          << LOG_KV("endpoint", p2pSession->session()->nodeIPEndpoint())
                          << LOG_KV("reason", reason) << LOG_KV("code", e.errorCode())
                          << LOG_KV("detail", e.what());
        std::unique_lock nodeLock(x_nodes);
        for (auto& it : m_staticNodes)
        {
            if (it.second == p2pSession->p2pID())
            {
                it.second.clear();  // clear nodeid info when disconnect
                break;
            }
        }
    }
    // heartBeat();
}

void Service::sendRespMessageBySession(bytesConstRef _payload, uint32_t _requestSeq,
    std::string /*_requestSrcP2PNodeID*/, P2PSession::Ptr _p2pSession)
{
    auto self = shared_from_this();
    auto p2pid = _p2pSession->p2pID();
    // value message in frame; the (borrowed) response payload is copied into the frame because the
    // receive callback that passed it does not outlive the deferred send. The session/service are
    // passed as coroutine parameters so they are copied into the frame.
    task::wait([](std::shared_ptr<Service> _self, P2PSession::Ptr _p2pSession, bcos::bytes _payload,
                   uint32_t _seq, P2pID _p2pid) -> task::Task<void> {
        try
        {
            Message respMessage;
            respMessage.setSeq(_seq);
            respMessage.setRespPacket();
            respMessage.setPayload(std::move(_payload));
            co_await _p2pSession->fastSendP2PMessage(
                respMessage, ::ranges::views::single(respMessage.payload()), Options{});
            if (c_fileLogLevel <= TRACE) [[unlikely]]
            {
                SERVICE_LOG(TRACE) << "sendRespMessageBySession" << LOG_KV("seq", _seq)
                                   << LOG_KV("p2pid", printShortP2pID(_p2pid))
                                   << LOG_KV("payload size", respMessage.payload().size());
            }
        }
        catch (std::exception const& e)
        {
            // Same shape as ServiceV2::sendRespMessageBySession (ServiceV2 delegates V0 peers
            // here): a synchronous pre-send rejection on the response path must not propagate out
            // of the receiving handler.
            SERVICE_LOG(WARNING) << LOG_BADGE("sendRespMessageBySession")
                                 << LOG_DESC("send response failed") << LOG_KV("seq", _seq)
                                 << LOG_KV("p2pid", printShortP2pID(_p2pid))
                                 << LOG_KV("what", boost::diagnostic_information(e));
        }
    }(self, _p2pSession, bcos::bytes(_payload.begin(), _payload.end()), _requestSeq, p2pid));
}

std::optional<bcos::Error> Service::onBeforeMessage(
    SessionFace& _session, const Message& _message, uint32_t _wireLength)
{
    if (m_beforeMessageHandler)
    {
        return m_beforeMessageHandler(_session, _message, _wireLength);
    }

    return std::nullopt;
}

void Service::onMessage(NetworkException e, SessionFace::Ptr session, Message message,
    std::weak_ptr<P2PSession> p2pSessionWeakPtr)
{
    auto p2pSession = p2pSessionWeakPtr.lock();
    if (!p2pSession)
    {
        return;
    }

    try
    {
        P2pID p2pID = id();
        NodeIPEndpoint nodeIPEndpoint(boost::asio::ip::address(), 0);
        if (session && p2pSession)
        {
            p2pID = p2pSession->p2pID();
            nodeIPEndpoint = session->nodeIPEndpoint();
        }

        if (e.errorCode())
        {
            SERVICE_LOG(DEBUG) << LOG_DESC("disconnect failed in P2PSession")
                               << LOG_KV("p2pid", printShortP2pID(p2pID))
                               << LOG_KV("endpoint", nodeIPEndpoint)
                               << LOG_KV("code", e.errorCode()) << LOG_KV("message", e.what());

            if (p2pSession)
            {
                p2pSession->stop(UserReason);
                onDisconnect(e, p2pSession);
            }
            return;
        }

        if (auto result =
                (m_onMessageHandler ? m_onMessageHandler(session, message) : std::nullopt))
        {
            auto& error = result.value();
            // TODO:  For p2p basic message type, direct discard request ???
            SERVICE_LOG(TRACE) << LOG_DESC("onMessage receive message")
                               << LOG_DESC(error.errorMessage())
                               << LOG_KV("endpoint", nodeIPEndpoint) << LOG_KV("seq", message.seq())
                               << LOG_KV("version", message.version())
                               << LOG_KV("packetType", message.packetType());
            return;
        }

        if (c_fileLogLevel <= TRACE) [[unlikely]]
        {
            SERVICE_LOG(TRACE) << LOG_DESC("onMessage receive message")
                               << LOG_KV("p2pid", printShortP2pID(p2pID))
                               << LOG_KV("endpoint", nodeIPEndpoint) << LOG_KV("seq", message.seq())
                               << LOG_KV("version", message.version())
                               << LOG_KV("packetType", message.packetType());
        }

        auto packetType = message.packetType();
        auto ext = message.ext();
        auto version = message.version();
        auto handler = getMessageHandlerByMsgType(packetType);
        if (handler)
        {
            handler(e, p2pSession, std::move(message));
            return;
        }

        if (packetType == gateway::AMOPMessageType)
        {
            // AMOP May be disable by config.ini
            SERVICE_LOG(DEBUG) << LOG_DESC("Unrecognized message type")
                               << LOG_DESC(": AMOP is disabled!") << LOG_KV("seq", message.seq())
                               << LOG_KV("packetType", packetType) << LOG_KV("ext", ext)
                               << LOG_KV("version", version)
                               << LOG_KV("dst p2p", message.printDstP2PNodeID());
            return;
        }
        SERVICE_LOG(ERROR) << LOG_DESC("Unrecognized message type") << LOG_KV("seq", message.seq())
                           << LOG_KV("packetType", packetType) << LOG_KV("ext", ext)
                           << LOG_KV("version", version)
                           << LOG_KV("dstp2p", message.printDstP2PNodeID());
    }
    catch (std::exception& e)
    {
        SERVICE_LOG(ERROR) << "onMessage error" << LOG_KV("what", boost::diagnostic_information(e));
    }
}

bcos::task::Task<void> Service::broadcastMessageToAll(Message::Ptr message,
    ::ranges::any_view<bytesConstRef, ::ranges::category::forward> payloads, Options options)
{
    std::vector<P2pID> nodeIDs;
    {
        std::shared_lock lock(x_sessions);
        nodeIDs.reserve(m_sessions.size());
        for (auto const& session : m_sessions)
        {
            nodeIDs.push_back(session.first);
        }
    }
    auto self = shared_from_this();
    // Fan out one independent coroutine per peer (see broadcastMessageToNeighbors): the caller's
    // message is handed over as a shared_ptr so every per-peer task keeps it alive; each task's
    // per-session src/dst/version stamping runs synchronously before its first suspension, so no
    // race on the shared header and no head-of-line blocking on a stalled peer's socket.
    for (auto const& nodeID : nodeIDs)
    {
        task::wait([](std::shared_ptr<Service> _self, P2pID _nodeID, Message::Ptr _message,
                       ::ranges::any_view<bytesConstRef, ::ranges::category::forward> _payloads,
                       Options _options) mutable -> task::Task<void> {
            try
            {
                co_await _self->sendMessageByNodeID(
                    _nodeID, *_message, std::move(_payloads), std::move(_options));
            }
            catch (std::exception const& e)
            {
                SERVICE_LOG(WARNING) << LOG_DESC("broadcastMessageToAll failed")
                                     << LOG_KV("nodeid", printShortP2pID(_nodeID))
                                     << LOG_KV("what", boost::diagnostic_information(e));
            }
        }(self, nodeID, message, payloads, options));
    }
    co_return;
}

bcos::task::Task<void> Service::broadcastMessageToNeighbors(Message::Ptr message,
    ::ranges::any_view<bytesConstRef, ::ranges::category::forward> payloads, Options options)
{
    // Only directly connected sessions (m_sessions), unlike broadcastMessageToAll which may fan out
    // through the ServiceV2 router table. This preserves the "router table sync only between
    // neighbors, propagated hop-by-hop" gossip model used by broadcastRouterSeq.
    std::vector<P2pID> nodeIDs;
    {
        std::shared_lock lock(x_sessions);
        nodeIDs.reserve(m_sessions.size());
        for (auto const& session : m_sessions)
        {
            nodeIDs.push_back(session.first);
        }
    }
    auto self = shared_from_this();
    // Fan out one independent coroutine per peer: the caller's message
    // is handed over as a shared_ptr so every per-peer task keeps it alive; each task's
    // per-session src/dst/version stamping runs synchronously before its first suspension, so no
    // race on the shared header and no head-of-line blocking on a stalled peer's socket.
    for (auto const& nodeID : nodeIDs)
    {
        task::wait([](std::shared_ptr<Service> _self, P2pID _nodeID, Message::Ptr _message,
                       ::ranges::any_view<bytesConstRef, ::ranges::category::forward> _payloads,
                       Options _options) mutable -> task::Task<void> {
            try
            {
                co_await _self->sendMessageByNodeID(
                    _nodeID, *_message, std::move(_payloads), std::move(_options));
            }
            catch (std::exception const& e)
            {
                SERVICE_LOG(WARNING) << LOG_DESC("broadcastMessageToNeighbors failed")
                                     << LOG_KV("nodeid", printShortP2pID(_nodeID))
                                     << LOG_KV("what", boost::diagnostic_information(e));
            }
        }(self, nodeID, message, payloads, options));
    }
    co_return;
}

P2PInfos Service::sessionInfos()
{
    std::shared_lock lock(x_sessions);
    return std::ranges::views::values(m_sessions) |
           std::ranges::views::transform([](auto const& session) { return session->p2pInfo(); }) |
           std::ranges::to<P2PInfos>();
}

bool Service::isConnected(P2pID const& nodeID) const
{
    auto session = getP2PSessionByNodeId(nodeID);
    return session && session->active();
}

bcos::task::Task<void> Service::sendMessageByNodeIDs(
    uint16_t _type, const std::vector<P2pID>& _nodeIDs, bcos::bytes _payload, Options _options)
{
    // value message held by shared_ptr: fan out one independent coroutine per node, so a stalled
    // peer's socket write cannot delay delivery to the peers behind it (same head-of-line-blocking
    // reasoning as broadcastMessageToAll). Each per-peer task keeps the message alive; its
    // per-session src/dst/version stamping runs synchronously before its first suspension, so the
    // shared header stays race-free. A failed/unreachable node is logged and skipped.
    auto message = std::make_shared<Message>();
    message->setPacketType(_type);
    message->setSeq(newSeq());
    message->setPayload(std::move(_payload));
    auto self = shared_from_this();
    for (auto const& nodeID : _nodeIDs)
    {
        task::wait([](std::shared_ptr<Service> _self, P2pID _nodeID, Message::Ptr _message,
                       Options _options) -> task::Task<void> {
            try
            {
                co_await _self->sendMessageByNodeID(_nodeID, *_message,
                    ::ranges::views::single(_message->payload()), Options{_options.timeout, false});
            }
            catch (NetworkException const& e)
            {
                SERVICE_LOG(INFO) << LOG_DESC("sendMessageByNodeIDs send failed")
                                  << LOG_KV("nodeid", printShortP2pID(_nodeID))
                                  << LOG_KV("code", e.errorCode()) << LOG_KV("message", e.what());
            }
            catch (std::exception const& e)
            {
                // a non-network throw must not escape this detached fan-out task onto the io
                // thread that resumed it: log and skip the node, as for a send failure
                SERVICE_LOG(WARNING)
                    << LOG_DESC("sendMessageByNodeIDs unexpected exception, skip node")
                    << LOG_KV("nodeid", printShortP2pID(_nodeID))
                    << LOG_KV("message", boost::diagnostic_information(e));
            }
        }(self, nodeID, message, _options));
    }
    co_return;
}

// send the protocolInfo
void Service::sendProtocol(P2PSession::Ptr _session)
{
    auto self = shared_from_this();
    // value message in frame; payload owned by the frame. All state is passed as coroutine
    // parameters so it is copied into the frame and stays alive. The pre-send checks (outgoing
    // rate limit / max size) run synchronously on the caller thread inside fastSendP2PMessage and
    // may throw — catch so a handshake rejection cannot escape task::wait and abort onConnect's
    // session-registration tail (the session would stay live-but-unregistered, silently hidden
    // from the routing layer). A failed handshake is recoverable: the peer retries.
    task::wait([](std::shared_ptr<Service> _self, P2PSession::Ptr _session) -> task::Task<void> {
        try
        {
            auto payload = bytes();
            _self->m_codec->encode(_self->m_localProtocol, payload);
            Message message;
            message.setPacketType(GatewayMessageType::Handshake);
            message.setSeq(_self->newSeq());
            message.setPayload(std::move(payload));
            SERVICE_LOG(INFO) << LOG_DESC("sendProtocol")
                              << LOG_KV("payload", message.payload().size())
                              << LOG_KV("seq", message.seq());
            co_await _session->fastSendP2PMessage(
                message, ::ranges::views::single(message.payload()), Options{});
        }
        catch (std::exception const& e)
        {
            SERVICE_LOG(WARNING) << LOG_DESC("sendProtocol send exception")
                                 << LOG_KV("p2pid", printShortP2pID(_session->p2pID()))
                                 << LOG_KV("what", boost::diagnostic_information(e));
        }
    }(self, _session));
}

// receive the heartbeat msg
void Service::Service::onReceiveHeartbeat(
    NetworkException /*unused*/, std::shared_ptr<P2PSession> _session, const Message& /*unused*/)
{
    std::string endpoint = "unknown";
    if (_session)
    {
        endpoint = _session->session()->nodeIPEndpoint().address();
    }

    SERVICE_LOG(TRACE) << LOG_BADGE("onReceiveHeartbeat") << LOG_DESC("receive heartbeat message")
                       << LOG_KV("endpoint", endpoint);
}

// receive the protocolInfo
void Service::onReceiveProtocol(
    NetworkException _error, std::shared_ptr<P2PSession> _session, const Message& _message)
{
    if (_error.errorCode())
    {
        SERVICE_LOG(WARNING) << LOG_DESC("onReceiveProtocol failed")
                             << LOG_KV("code", _error.errorCode()) << LOG_KV("msg", _error.what())
                             << LOG_KV("peer", _session ? _session->printP2pID() : "unknown");
        return;
    }
    try
    {
        auto payload = _message.payload();
        auto protocolInfo = m_codec->decode(bytesConstRef(payload.data(), payload.size()));
        // negotiated version
        if (protocolInfo->minVersion() > m_localProtocol->maxVersion() ||
            protocolInfo->maxVersion() < m_localProtocol->minVersion())
        {
            logHandshakeFailed(bcos::LogLevel::WARNING, _session->session()->nodeIPEndpoint(),
                "protocol_mismatch",
                "peer=" + _session->printP2pID() + " peerVersion=[" +
                    std::to_string(protocolInfo->minVersion()) + "," +
                    std::to_string(protocolInfo->maxVersion()) + "] local=[" +
                    std::to_string(m_localProtocol->minVersion()) + "," +
                    std::to_string(m_localProtocol->maxVersion()) + "]");
            _session->session()->disconnect(DisconnectReason::NegotiateFailed);
            return;
        }
        auto version = std::min(m_localProtocol->maxVersion(), protocolInfo->maxVersion());
        protocolInfo->setVersion(version);
        _session->setProtocolInfo(protocolInfo);
        SERVICE_LOG(DEBUG) << LOG_DESC("onReceiveProtocol: protocolNegotiate success")
                           << LOG_KV("peer", _session->printP2pID())
                           << LOG_KV("minVersion", protocolInfo->minVersion())
                           << LOG_KV("maxVersion", protocolInfo->maxVersion())
                           << LOG_KV("supportMinVersion", m_localProtocol->minVersion())
                           << LOG_KV("supportMaxVersion", m_localProtocol->maxVersion())
                           << LOG_KV("negotiatedVersion", version);
    }
    catch (std::exception const& e)
    {
        SERVICE_LOG(WARNING) << LOG_DESC("onReceiveProtocol exception")
                             << LOG_KV("peer", _session ? _session->printP2pID() : "unknown")
                             << LOG_KV("packetType", _message.packetType())
                             << LOG_KV("seq", _message.seq());
    }
}

void Service::updatePeerBlacklist(const std::set<std::string>& _strList, const bool _enable)
{
    // update the config
    m_host->peerBlacklist().update(_strList, _enable);
    // disconnect nodes in the blacklist
    if (_enable)
    {
        std::shared_lock lock(x_sessions);
        for (const auto& session : m_sessions)
        {
            auto p2pIdWithoutExtInfo = session.second->p2pInfo().p2pIDWithoutExtInfo;
            if (_strList.end() == _strList.find(p2pIdWithoutExtInfo))
            {
                continue;
            }

            SERVICE_LOG(INFO) << LOG_DESC("updatePeerBlacklist, disconnect peer in blacklist")
                              << LOG_KV("peer", p2pIdWithoutExtInfo);

            updateStaticNodes(session.second->session()->socket(), session.second->p2pID());
            session.second->session()->disconnect(DisconnectReason::InBlacklistReason);
        }
    }
}

void Service::updatePeerWhitelist(const std::set<std::string>& _strList, const bool _enable)
{
    // update the config
    m_host->peerWhitelist().update(_strList, _enable);
    // disconnect nodes not in the whitelist
    if (_enable)
    {
        std::shared_lock lock(x_sessions);
        for (auto const& session : m_sessions)
        {
            auto p2pIdWithoutExtInfo = session.second->p2pInfo().p2pIDWithoutExtInfo;
            if (_strList.end() != _strList.find(p2pIdWithoutExtInfo))
            {
                continue;
            }

            SERVICE_LOG(INFO) << LOG_DESC("updatePeerWhitelist, disconnect peer not in whitelist")
                              << LOG_KV("peer", p2pIdWithoutExtInfo);

            updateStaticNodes(session.second->session()->socket(), session.second->p2pID());
            session.second->session()->disconnect(DisconnectReason::NotInWhitelistReason);
        }
    }
}

bcos::task::Task<std::optional<Message>> bcos::gateway::Service::sendMessageByNodeID(
    P2pID nodeID, Message& header, ::ranges::any_view<bytesConstRef> payloads, Options options)
{
    if (nodeID == id())
    {
        co_return {};
    }

    auto session = getP2PSessionByNodeId(nodeID);
    if (!session || !session->active())
    {
        BOOST_THROW_EXCEPTION(
            NetworkException(-1, "send message failed for no network established"));
    }
    if (header.seq() == 0)
    {
        header.setSeq(newSeq());
    }

    co_return co_await session->fastSendP2PMessage(header, std::move(payloads), options);
}
bool bcos::gateway::Service::active()
{
    return running();
}
bcos::gateway::P2pID bcos::gateway::Service::id() const
{
    return m_nodeID;
}
void bcos::gateway::Service::registerUnreachableHandler(std::function<void(std::string)> /*unused*/)
{}
std::map<NodeIPEndpoint, P2pID> bcos::gateway::Service::staticNodes()
{
    // FIB-186 (vector D): read m_staticNodes under x_nodes -- the same member heartBeat now
    // snapshots under the lock. Returning it unlocked races with onConnect's updateStaticNodes
    // writer (the exact data race this fix closes inline in heartBeat).
    std::shared_lock lock(x_nodes);
    return m_staticNodes;
}
void bcos::gateway::Service::setStaticNodes(const std::set<NodeIPEndpoint>& staticNodes)
{
    std::unique_lock nodeLock(x_nodes);
    m_staticNodes.clear();
    for (const auto& endpoint : staticNodes)
    {
        m_staticNodes.insert(std::make_pair(endpoint, ""));
    }
}
bcos::gateway::P2PInfo bcos::gateway::Service::localP2pInfo()
{
    auto p2pInfo = m_host->p2pInfo();
    p2pInfo.p2pID = m_nodeID;
    return p2pInfo;
}
bool bcos::gateway::Service::isReachable(P2pID const& _nodeID) const
{
    return isConnected(_nodeID);
}
std::shared_ptr<Host> bcos::gateway::Service::host()
{
    return m_host;
}
void bcos::gateway::Service::setHost(std::shared_ptr<Host> host)
{
    m_host = std::move(host);
    ensureInboundChannel();
}
uint32_t bcos::gateway::Service::newSeq()
{
    return m_host->newSeq();
}
std::shared_ptr<bcos::crypto::KeyFactory> bcos::gateway::Service::keyFactory()
{
    return m_keyFactory;
}
void bcos::gateway::Service::setKeyFactory(std::shared_ptr<bcos::crypto::KeyFactory> _keyFactory)
{
    m_keyFactory = std::move(_keyFactory);
}
void bcos::gateway::Service::registerDisconnectHandler(
    std::function<void(NetworkException, P2PSession::Ptr)> _handler)
{
    m_disconnectionHandlers.push_back(std::move(_handler));
}
std::shared_ptr<P2PSession> bcos::gateway::Service::getP2PSessionByNodeIdWithoutLock(
    P2pID const& _nodeID) const
{
    if (auto it = m_sessions.find(_nodeID); it != m_sessions.end())
    {
        return it->second;
    }
    return nullptr;
}


bool bcos::gateway::Service::registerHandlerByMsgType(
    uint16_t _type, MessageHandler const& _msgHandler)
{
    std::unique_lock lock(x_msgHandlers);
    if (m_msgHandlers.at(_type))
    {
        return false;
    }

    m_msgHandlers.at(_type) = _msgHandler;
    return true;
}
bcos::gateway::P2PInterface::MessageHandler bcos::gateway::Service::getMessageHandlerByMsgType(
    uint16_t _type)
{
    std::shared_lock lock(x_msgHandlers);
    return m_msgHandlers.at(_type);
}
void bcos::gateway::Service::eraseHandlerByMsgType(uint16_t _type)
{
    std::unique_lock lock(x_msgHandlers);
    m_msgHandlers.at(_type) = nullptr;
}
void bcos::gateway::Service::setBeforeMessageHandler(
    std::function<std::optional<bcos::Error>(SessionFace&, const Message&, uint32_t)> _handler)
{
    m_beforeMessageHandler = std::move(_handler);
}
void bcos::gateway::Service::setOnMessageHandler(
    std::function<std::optional<bcos::Error>(SessionFace::Ptr, const Message&)> _handler)
{
    m_onMessageHandler = std::move(_handler);
}
std::string bcos::gateway::Service::getShortP2pID(std::string const& rawP2pID) const
{
    return rawP2pID;
}
std::string bcos::gateway::Service::getRawP2pID(std::string const& shortP2pID) const
{
    return shortP2pID;
}
void bcos::gateway::Service::resetP2pID(Message&, bcos::protocol::ProtocolVersion const&) {}
void bcos::gateway::Service::registerOnNewSession(std::function<void(P2PSession::Ptr)> _handler)
{
    m_newSessionHandlers.emplace_back(std::move(_handler));
}
void bcos::gateway::Service::registerOnDeleteSession(std::function<void(P2PSession::Ptr)> _handler)
{
    m_deleteSessionHandlers.emplace_back(std::move(_handler));
}
void bcos::gateway::Service::callNewSessionHandlers(const P2PSession::Ptr& _session)
{
    try
    {
        for (auto const& handler : m_newSessionHandlers)
        {
            handler(_session);
        }
    }
    catch (std::exception const& e)
    {
        SERVICE_LOG(WARNING) << LOG_DESC("callNewSessionHandlers exception")
                             << LOG_KV("msg", boost::diagnostic_information(e));
    }
}
void bcos::gateway::Service::callDeleteSessionHandlers(const P2PSession::Ptr& _session)
{
    try
    {
        for (auto const& handler : m_deleteSessionHandlers)
        {
            handler(_session);
        }
    }
    catch (std::exception const& e)
    {
        SERVICE_LOG(WARNING) << LOG_DESC("callDeleteSessionHandlers exception")
                             << LOG_KV("msg", boost::diagnostic_information(e));
    }
}