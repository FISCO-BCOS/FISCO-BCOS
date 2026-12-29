
/** @file Host.cpp
 * @author Alex Leverington <nessence@gmail.com>
 * @author Gav Wood <i@gavwood.com>
 * @date 2014
 * @author toxotguo
 * @date 2018
 *
 * @ author: yujiechen
 * @ date: 2018-09-19
 * @ modifications:
 *  1. modify io_service value from 1 to 2
 * (construction of io_service is io_service(std::size_t concurrency_hint);)
 * (currenncy_hint means that "A suggestion to the implementation on how many
 * threads it should allow to run simultaneously.") (since ethereum use 2, we
 * modify io_service from 1 to 2) 2.
 */
#include "bcos-gateway/libnetwork/Host.h"
#include "bcos-gateway/libnetwork/ASIOInterface.h"
#include "bcos-gateway/libnetwork/Common.h"
#include "bcos-gateway/libnetwork/Session.h"
#include "bcos-gateway/libnetwork/SocketFace.h"
#include "bcos-utilities/IOServicePool.h"
#include <bcos-task/Deadline.h>
#include <bcos-task/Wait.h>
#include <bcos-utilities/BoostLog.h>
#include <bcos-utilities/LogStream.h>
#include <boost/algorithm/string/case_conv.hpp>
#include <boost/algorithm/string/classification.hpp>
#include <boost/algorithm/string/split.hpp>
#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <set>
#include <utility>

// windows.h defines ERROR as 0; keep BCOS_LOG(ERROR) valid under Unity builds (see Worker.cpp).
#ifdef ERROR
#undef ERROR
#endif


using namespace bcos;
using namespace bcos::gateway;
using namespace bcos::crypto;

namespace
{
// FIB-186: RAII guard bound to an in-flight TLS handshake. Constructed after a handshake slot is
// acquired; its destructor releases the slot exactly once when the frame it rides in unwinds
// (success / failure / abort) or is destroyed. Held via weak_ptr so a Host torn down before the
// handshake completes does not crash the guard.
struct HandshakeSlotGuard
{
    std::weak_ptr<Host> host;
    explicit HandshakeSlotGuard(std::weak_ptr<Host> _host) : host(std::move(_host)) {}
    HandshakeSlotGuard(const HandshakeSlotGuard&) = delete;
    HandshakeSlotGuard& operator=(const HandshakeSlotGuard&) = delete;
    ~HandshakeSlotGuard()
    {
        if (auto h = host.lock())
        {
            h->releaseHandshakeSlot();
        }
    }
};

// FIB-186: reserve an in-flight-handshake slot and return an owning guard (nullptr when the cap
// is reached). Combining the acquire with the guard construction closes the "throw between
// acquire and guard" window — a throw after the acquire but before the guard existed would leak
// the slot. Returned as shared_ptr<void> so the concrete guard type stays an implementation
// detail; the guard is handed into the serverHandshake coroutine frame, so acquire and release
// live in the same frame.
std::shared_ptr<void> tryAcquireHandshakeSlotGuard(std::weak_ptr<Host> host)
{
    auto hostPtr = host.lock();
    if (!hostPtr || !hostPtr->tryAcquireHandshakeSlot())
    {
        return nullptr;
    }
    try
    {
        return std::make_shared<HandshakeSlotGuard>(std::move(host));
    }
    catch (...)
    {
        // guard construction failed (allocation): release the just-acquired slot so it is not
        // leaked, then rethrow so the accept-loop iteration is skipped
        hostPtr->releaseHandshakeSlot();
        throw;
    }
}
}  // namespace

// FIB-186: member wrapper over the anonymous-namespace factory above, so acceptLoop and tests
// drive the exact same acquire-and-guard path.
std::shared_ptr<void> Host::acquireHandshakeSlotGuard()
{
    return tryAcquireHandshakeSlotGuard(weak_from_this());
}

/**
 * @brief: accept connection requests, maily include procedures:
 *         1. async_accept: accept connection requests
 *         2. ssl handshake: obtain node id from the certificate during ssl
 * handshake
 *         3. if ssl handshake success, call 'handshakeServer' to init client
 * socket and get caps, version of the connecting client, and startPeerSession
 *            (mainly init the caps and session, and update peer related
 * information)
 * @attention: this function is called repeatedly
 */
void Host::startAccept()
{
    /// accept the connection
    if (running())
    {
        HOST_LOG(INFO) << LOG_DESC("P2P StartAccept") << LOG_KV("Host", m_listenHost) << ":"
                       << m_listenPort;
        // fire-and-forget: the detached task owns the coroutine chain. Arm exit latch BEFORE
        // launching (under x_acceptLifecycle) so stop() cannot miss a started loop.
        m_acceptLoopStarted.store(true, std::memory_order_release);
        try
        {
            task::wait(acceptLoop());
        }
        catch (...)
        {
            // Launch failed before acceptLoop ran: transition to Stopped (one-shot, never
            // restartable), cancel accept channel so waiters wake, and satisfy the exit latch
            // so stop() waiters return immediately instead of timing out.
            m_state.store(State::Stopped, std::memory_order_release);
            if (m_acceptChannel)
            {
                m_acceptChannel->cancel(std::make_exception_ptr(
                    NetworkException(P2PExceptionType::Disconnect, "HostAcceptLaunchFailed")));
            }
            try
            {
                m_acceptLoopExitPromise.set_value();
            }
            catch (...)
            {}
            HOST_LOG(ERROR) << LOG_DESC("accept loop launch failed")
                            << LOG_KV("what", boost::current_exception_diagnostic_information());
        }
    }
}

task::Task<void> Host::acceptLoop()
{
    // Frame holds a strong Host reference until stop() cancels the acceptor, so a pending
    // async_accept can never fire on a destroyed Host. Runs at most once per Host instance.
    auto self = shared_from_this();
    // Per-iteration try/catch: a transient failure must never permanently retire the accept loop.
    while (running())
    {
        bool iterationFailed = false;
        try
        {
            auto socket = m_asioInterface->newSocket(true, NodeIPEndpoint());
            auto [ec] = co_await m_asioInterface->awaitableAccept(socket);
            /// get the endpoint information of remote client after accept the connections
            auto endpoint = socket->remoteEndpoint();
            HOST_LOG(TRACE) << LOG_DESC("P2P Recv Connect, From=") << endpoint;
            /// network accept failed or Host stopped
            if (ec || !running())
            {
                // A REAL accept error (EMFILE/ENFILE — fd exhaustion arrives here as an
                // error_code, not as a throw) must take the same retry backoff as a thrown
                // iteration below: the pending connection stays in the listen backlog, so the
                // next async_accept fails identically and an un-delayed loop would spin on the
                // acceptor's io_context thread, allocating a Socket + ssl::stream per turn and
                // starving the sessions and the shared resolver on that context.
                // operation_aborted (Host::stop()'s cancel) stays on the fast path so shutdown
                // is not delayed — and never logged at ERROR.
                if (ec && ec != boost::asio::error::operation_aborted)
                {
                    HOST_LOG(ERROR) << LOG_DESC("accept failed") << LOG_KV("message", ec.message());
                    iterationFailed = true;
                }
                socket->close();
                // NO continue here: a failed iteration must FALL THROUGH to the retry backoff
                // below (an early continue would skip it and leave iterationFailed dead).
                // Shutdown is unaffected — !running() with no ec leaves iterationFailed false, so
                // the while condition exits without the delay.
            }
            else
            {
                /// if the connected peer over the limitation, drop socket
                socket->setNodeIPEndpoint(endpoint);
                // FIB-186: DEBUG, not INFO — under connection churn this fires on every accept and
                // would flood the log, letting a low-trust peer fill the disk.
                HOST_LOG(DEBUG) << LOG_DESC("P2P Recv Connect, From=") << endpoint;
                // FIB-186: bound admission of new connections BEFORE the CPU-heavy TLS handshake,
                // so connection churn from a low-trust peer cannot flood the shared I/O pool with
                // accept / handshake / teardown work and starve inter-validator PBFT reads (the
                // FIB-184 session caps apply only AFTER the handshake completes). Reserve the
                // in-flight-handshake slot first because it is the refundable check: if the
                // accept-rate limiter below then rejects, the guard is destroyed and no rate token
                // is spent. Checking the rate token first would instead waste a token whenever the
                // handshake cap is already saturated, needlessly lowering the effective accept rate
                // for legitimate peers arriving in that window. The guard is handed into
                // serverHandshake, so the slot's acquire and release live in the same coroutine
                // frame (see tryAcquireHandshakeSlotGuard).
                std::string remoteAddress = socket->nodeIPEndpoint().address();
                auto handshakeGuard = tryAcquireHandshakeSlotGuard(weak_from_this());
                if (!handshakeGuard)
                {
                    HOST_LOG(DEBUG) << LOG_BADGE("startAccept")
                                    << LOG_DESC("pending-handshake cap reached, reject connection")
                                    << LOG_KV("address", remoteAddress)
                                    << LOG_KV("pendingHandshakes", currentPendingHandshakes())
                                    << LOG_KV("maxPendingHandshakes", m_maxPendingHandshakes);
                    socket->close();
                    continue;
                }
                // Accept-rate token bucket: drops a churn flood cheaply (accept + close) before
                // paying handshake CPU, which the concurrency cap alone does not. On rejection the
                // handshake slot reserved just above is released by the guard going out of scope.
                if (!tryAcquireConnectionToken())
                {
                    HOST_LOG(DEBUG) << LOG_BADGE("startAccept")
                                    << LOG_DESC("connection accept-rate limit reached, reject")
                                    << LOG_KV("address", remoteAddress)
                                    << LOG_KV("maxConnectionsPerSecond", m_maxConnectionsPerSecond);
                    socket->close();
                    continue;
                }
                // Run the per-connection TLS handshake in its own coroutine and keep accepting:
                // the old code re-armed accept right after arming the async handshake, and
                // awaiting the handshake here would serialize accepts (one handshake at a time),
                // defeating the concurrency-cap design. The handshake slot guard travels with the
                // coroutine frame, so the slot is released exactly when that frame unwinds.
                task::wait(serverHandshake(std::move(socket), std::move(handshakeGuard)));
            }
        }
        catch (...)
        {
            // never let an exception escape into the resuming asio handler (see FireAwaitable.h);
            // a failed iteration must not kill the accept loop, so log and continue
            iterationFailed = true;
            HOST_LOG(ERROR) << LOG_DESC("accept iteration exception")
                            << LOG_KV("what", boost::current_exception_diagnostic_information());
        }
        // Back off failed iterations (outside catch handlers since co_await is not allowed in a
        // catch block) on the ACCEPTOR's own io_context so the next running() re-check and
        // async_accept re-arm stay on that single executor thread, serialized with stop()'s
        // cancelAcceptor post.
        if (iterationFailed)
        {
            try
            {
                (void)co_await task::awaitableSleep(
                    m_asioInterface->acceptorIOContext(), ACCEPT_RETRY_INTERVAL_MS);
            }
            catch (...)
            {
                HOST_LOG(ERROR) << LOG_DESC("accept retry sleep exception")
                                << LOG_KV(
                                       "what", boost::current_exception_diagnostic_information());
            }
        }
    }
    // Satisfy the single exit latch before frame teardown releases its strong Host reference.
    try
    {
        m_acceptLoopExitPromise.set_value();
    }
    catch (...)
    {
        // promise already satisfied (e.g. launch-failure cleanup); nothing left to signal
    }
}

task::Task<void> Host::serverHandshake(
    std::shared_ptr<SocketFace> socket, std::shared_ptr<void> handshakeGuard)
{
    auto self = shared_from_this();
    // The handshakeGuard owns the reserved FIB-186 admission slot; it is destroyed exactly when
    // this frame unwinds (handshake success, failure, abort, or the completion-or-cancel rescue
    // destroying the frame), releasing the slot exactly once. Acquired in acceptLoop so the
    // slot/token admission ordering is preserved (see acceptLoop).
    try
    {
        // FIB-186: bound the handshake's lifetime. A stalled / slow TLS handshake would
        // otherwise never complete, so its admission slot would never be released and this Host
        // (kept alive by the coroutine frame's shared_from_this) could never be destroyed. On
        // timeout close the socket; that completes async_handshake with an error, so the
        // coroutine resumes, the guard is destroyed and the slot released. The timer and the
        // handshake completion run on the socket's single io_context thread, so they are
        // serialised (no race on close/cancel). Same pattern as the outbound connectTimer.
        auto handshakeTimer = std::make_shared<boost::asio::steady_timer>(
            socket->ioService(), std::chrono::milliseconds(m_handshakeTimeout));
        handshakeTimer->async_wait([socket](const boost::system::error_code& timerError) {
            if (timerError == boost::asio::error::operation_aborted)
            {
                return;
            }
            if (socket->isConnected())
            {
                HOST_LOG(WARNING) << LOG_BADGE("startAccept")
                                  << LOG_DESC("in-flight handshake timed out, close socket")
                                  << LOG_KV("endpoint", socket->nodeIPEndpoint());
                socket->close();
            }
        });
        /// register ssl callback to get the NodeID of peers
        std::shared_ptr<std::string> endpointPublicKey = std::make_shared<std::string>();
        m_asioInterface->setVerifyCallback(socket, newVerifyCallback(endpointPublicKey));
        auto [handshakeError] =
            co_await m_asioInterface->awaitableHandshake(socket, ba::ssl::stream_base::server);
        handshakeTimer->cancel();
        if (!running())
        {
            socket->close();
            co_return;
        }
        handshakeServer(handshakeError, endpointPublicKey, socket);
    }
    catch (...)
    {
        // never let an exception escape into the resuming asio handler (see FireAwaitable.h);
        // the HandshakeSlotGuard still releases the admission slot on unwind
        HOST_LOG(ERROR) << LOG_DESC("server handshake exception")
                        << LOG_KV("endpoint", socket->nodeIPEndpoint())
                        << LOG_KV("what", boost::current_exception_diagnostic_information());
    }
}

/**
 * @brief : functions called after openssl handshake,
 *          maily to get node id and verify whether the certificate has been
 * expired
 * @param nodeIDOut : also return value, pointer points to the node id string
 * @return std::function<bool(bool, boost::asio::ssl::verify_context&)>:
 *  return true: verify success
 *  return false: verify failed
 * modifications 2019.03.20: append subject name and issuer name after nodeIDOut
 * for demand of fisco-bcos-browser
 */
std::function<bool(bool, boost::asio::ssl::verify_context&)> Host::newVerifyCallback(
    std::shared_ptr<std::string> nodeIDOut)
{
    auto host = std::weak_ptr<Host>(shared_from_this());
    return [host, nodeIDOut](bool preverified, boost::asio::ssl::verify_context& ctx) {
        auto hostPtr = host.lock();
        if (!hostPtr)
        {
            return false;
        }

        try
        {
            /// return early when the certificate verify failed
            if (!preverified && hostPtr->m_enableSSLVerify)
            {
                HOST_LOG(DEBUG) << LOG_DESC("ssl handshake certificate verify failed")
                                << LOG_KV("preverified", preverified);
                return false;
            }
            /// get the object points to certificate
            X509* cert = X509_STORE_CTX_get_current_cert(ctx.native_handle());
            if (!cert)
            {
                HOST_LOG(ERROR) << LOG_DESC("Get cert failed");
                return preverified;
            }
            // For compatibility, p2p communication between nodes still uses the old public key
            // analysis method
            if (!hostPtr->sslContextPubHandler()(cert, *nodeIDOut))
            {
                return preverified;
            }
            ////  always return true when disable ssl, return preverified when enable ssl ///
            int crit = 0;
            auto* basic =
                (BASIC_CONSTRAINTS*)X509_get_ext_d2i(cert, NID_basic_constraints, &crit, NULL);
            if (!basic)
            {
                HOST_LOG(INFO) << LOG_DESC("Get ca basic failed");
                return preverified || (!hostPtr->m_enableSSLVerify);
            }

            /// ignore ca
            if (basic->ca)
            {
                // ca or agency certificate
                HOST_LOG(TRACE) << LOG_DESC("Ignore CA certificate");
                BASIC_CONSTRAINTS_free(basic);
                return preverified || (!hostPtr->m_enableSSLVerify);
            }

            BASIC_CONSTRAINTS_free(basic);

            // The new public key analysis method is used for black and white lists
            std::string nodeIDOutWithoutExtInfo;
            if (!hostPtr->sslContextPubHandlerWithoutExtInfo()(cert, nodeIDOutWithoutExtInfo))
            {
                return preverified;
            }
            nodeIDOutWithoutExtInfo = boost::to_upper_copy(nodeIDOutWithoutExtInfo);

            // If the node ID exists in the black and white lists at the same time, the black list
            // takes precedence
            if (hostPtr->peerBlacklist().has(nodeIDOutWithoutExtInfo))
            {
                HOST_LOG(INFO) << LOG_DESC("NodeID in certificate blacklist")
                               << LOG_KV("nodeID", P2PNodeID(nodeIDOutWithoutExtInfo).abridged());
                return false;
            }

            if (!hostPtr->peerWhitelist().has(nodeIDOutWithoutExtInfo))
            {
                HOST_LOG(INFO) << LOG_DESC("NodeID is not in certificate whitelist")
                               << LOG_KV("nodeID", P2PNodeID(nodeIDOutWithoutExtInfo).abridged());
                return false;
            }

            /// append cert-name and issuer name after node ID
            /// get subject name
            const char* certName = X509_NAME_oneline(X509_get_subject_name(cert), NULL, 0);
            /// get issuer name
            const char* issuerName = X509_NAME_oneline(X509_get_issuer_name(cert), NULL, 0);
            /// format: {nodeID}#{issuer-name}#{cert-name}
            nodeIDOut->append("#");
            nodeIDOut->append(nodeIDOutWithoutExtInfo);
            nodeIDOut->append("#");
            nodeIDOut->append(issuerName);
            nodeIDOut->append("#");
            nodeIDOut->append(certName);
            OPENSSL_free((void*)certName);
            OPENSSL_free((void*)issuerName);

            return preverified || (!hostPtr->m_enableSSLVerify);
        }
        catch (std::exception& e)
        {
            HOST_LOG(ERROR) << LOG_DESC("Cert verify failed") << boost::diagnostic_information(e);
            return preverified;
        }
    };
}

P2PInfo Host::p2pInfo()
{
    try
    {
        if (m_p2pInfo.p2pID.empty())
        {
            /// get certificate
            auto* sslContext = m_asioInterface->srvContext()->native_handle();
            X509* cert = SSL_CTX_get0_certificate(sslContext);

            /// get issuer name
            const char* issuer = X509_NAME_oneline(X509_get_issuer_name(cert), NULL, 0);
            std::string issuerName(issuer);

            /// get subject name
            const char* subject = X509_NAME_oneline(X509_get_subject_name(cert), NULL, 0);
            std::string subjectName(subject);

            /// get p2pID
            std::string nodeIDOut;
            if (m_sslContextPubHandler(cert, nodeIDOut))
            {
                m_p2pInfo.p2pID = boost::to_upper_copy(nodeIDOut);
                HOST_LOG(INFO) << LOG_DESC("Get node information from cert")
                               << LOG_KV("shortP2pid", printShortP2pID(m_p2pInfo.p2pID))
                               << LOG_KV("rawP2pID", printShortP2pID(m_p2pInfo.rawP2pID));
            }

            std::string nodeIDOutWithoutExtInfo;
            if (m_sslContextPubHandlerWithoutExtInfo(cert, nodeIDOutWithoutExtInfo))
            {
                m_p2pInfo.p2pIDWithoutExtInfo = boost::to_upper_copy(nodeIDOutWithoutExtInfo);
                HOST_LOG(INFO) << LOG_DESC("Get node information without ext info from cert")
                               << LOG_KV("p2pid without ext info", m_p2pInfo.p2pIDWithoutExtInfo);
            }

            /// fill in the node informations
            m_p2pInfo.agencyName = obtainCommonNameFromSubject(issuerName);
            m_p2pInfo.nodeName = obtainCommonNameFromSubject(subjectName);
            m_p2pInfo.nodeIPEndpoint = NodeIPEndpoint(m_listenHost, m_listenPort);
            /// free resources
            OPENSSL_free((void*)issuer);
            OPENSSL_free((void*)subject);
        }
    }
    catch (std::exception& e)
    {
        HOST_LOG(ERROR) << LOG_DESC("Get node information from cert failed.")
                        << boost::diagnostic_information(e);
        return m_p2pInfo;
    }
    return m_p2pInfo;
}

/**
 * @brief: obtain the common name from the subject of certificate
 *
 * @param subject : the subject of the certificat
 *   the subject format is: /CN=xx/O=xxx/OU=xxx/ commonly
 * @return std::string: the common name of the certificate
 */
std::string Host::obtainCommonNameFromSubject(std::string const& subject)
{
    std::vector<std::string> fields;
    boost::split(fields, subject, boost::is_any_of("/"), boost::token_compress_on);
    for (auto field : fields)
    {
        std::size_t pos = field.find("CN");
        if (pos != std::string::npos)
        {
            std::vector<std::string> cn_fields;
            boost::split(cn_fields, field, boost::is_any_of("="), boost::token_compress_on);
            /// use the whole fields as the common name
            if (cn_fields.size() < 2)
            {
                return field;
            }
            /// return real common name
            return cn_fields[1];
        }
    }
    return subject;
}

/// obtain p2pInfo from given vector
void Host::obtainNodeInfo(P2PInfo& info, std::string const& node_info)
{
    std::vector<std::string> node_info_vec;
    boost::split(node_info_vec, node_info, boost::is_any_of("#"), boost::token_compress_on);
    if (!node_info_vec.empty())
    {
        // raw p2pID
        info.rawP2pID = node_info_vec[0];
        HashType p2pIDHash = m_hashImpl->hash(
            bcos::bytesConstRef((bcos::byte const*)info.rawP2pID.data(), info.rawP2pID.size()));
        // the p2pID, hash(rawP2pID)
        info.p2pID = std::string(p2pIDHash.begin(), p2pIDHash.end());
    }
    if (node_info_vec.size() > 1)
    {
        info.p2pIDWithoutExtInfo = node_info_vec[1];
    }
    if (node_info_vec.size() > 2)
    {
        info.agencyName = obtainCommonNameFromSubject(node_info_vec[2]);
    }
    if (node_info_vec.size() > 3)
    {
        info.nodeName = obtainCommonNameFromSubject(node_info_vec[3]);
    }

    HOST_LOG(DEBUG) << "obtainP2pInfo " << LOG_KV("node_info", node_info)
                    << LOG_KV("p2pid", printShortP2pID(info.p2pID))
                    << LOG_KV("rawP2pID", printShortP2pID(info.rawP2pID));
}

/**
 * @brief: server calls handshakeServer to after handshake
 *         mainly calls RLPxHandshake to obtain informations(client version,
 * caps, etc), start peer session and start accepting procedure repeatedly
 * @param error: error information triggered in the procedure of ssl handshake
 * @param endpointPublicKey: public key obtained from certificate during
 * handshake
 * @param socket: socket related to the endpoint of the connected client
 */
void Host::handshakeServer(const boost::system::error_code& error,
    std::shared_ptr<std::string> endpointPublicKey, std::shared_ptr<SocketFace> socket)
{
    if (error)
    {
        // inbound ssl handshake failed: certificate verification (incl. blacklist/whitelist in
        // newVerifyCallback) or a protocol error; error.message() says which
        logHandshakeFailed(
            bcos::LogLevel::INFO, socket->nodeIPEndpoint(), "ssl_handshake", error.message());
        socket->close();
        return;
    }
    const std::string& nodeInfo = *endpointPublicKey;
    if (nodeInfo.empty())
    {
        logHandshakeFailed(bcos::LogLevel::INFO, socket->nodeIPEndpoint(), "no_node_id", "inbound");
        socket->close();
        return;
    }
    // Host never restarts: state != Running permanently rejects late handshakes after stop().
    // m_acceptChannel is immutable for the whole Host lifetime -> lock-free read, no data race.
    if (running())
    {
        /// node info splitted with #
        /// format: {nodeId}{#}{agencyName}{#}{nodeName}
        P2PInfo info;
        obtainNodeInfo(info, nodeInfo);
        HOST_LOG(DEBUG) << LOG_DESC("handshakeServer succ")
                        << LOG_KV("remote endpoint", socket->remoteEndpoint())
                        << LOG_KV("shortP2pid", printShortP2pID(info.p2pID))
                        << LOG_KV("rawP2pID", printShortP2pID(info.rawP2pID));
        auto session = startPeerSession(info, socket);
        if (!session)
        {
            return;
        }
        AcceptedConnection accepted{info, std::move(session)};
        auto acceptChannel = m_acceptChannel;
        if (!running() || !acceptChannel || !acceptChannel->push(accepted))
        {
            HOST_LOG(WARNING) << LOG_DESC("accept queue full, reject connection")
                              << LOG_KV("endpoint", socket->nodeIPEndpoint());
            accepted.session->disconnect(TooManyPeers);
        }
    }
}

/**
 * @brief: start peer sessions after handshake succeed(called by
 * RLPxHandshake), mainly include four functions:
 *         1. disconnect connecting host with invalid capability
 *         2. modify m_peers && disconnect already-connected session
 *         3. modify m_sessions and m_staticNodes
 *         4. start new session (session->start())
 * @param _pub: node id of the connecting client
 * @param _rlp: informations obtained from the client-peer during handshake
 *              now include protocolVersion, clientVersion, caps and
 * listenPort
 * @param _s : connected socket(used to init session object)
 */
// FIB-184: reserve a session slot under the global and per-IP caps. Returns false when either
// cap is reached; the caller must then close the socket without creating a session.
bool Host::tryAcquireSessionSlot(std::string const& _address)
{
    std::lock_guard<std::mutex> lock(x_sessionCountPerIP);
    if (m_sessionCount.load(std::memory_order_relaxed) >= m_maxConcurrentSessions)
    {
        return false;
    }
    auto& perIP = m_sessionCountPerIP[_address];
    if (perIP >= m_maxSessionsPerIP)
    {
        return false;
    }
    ++perIP;
    m_sessionCount.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// FIB-184: release a previously reserved slot. Runs from the session lifetime guard's
// destructor, i.e. exactly once when the session object is destroyed.
void Host::releaseSessionSlot(std::string const& _address)
{
    std::lock_guard<std::mutex> lock(x_sessionCountPerIP);
    auto it = m_sessionCountPerIP.find(_address);
    if (it != m_sessionCountPerIP.end())
    {
        if (it->second > 0 && --(it->second) == 0)
        {
            m_sessionCountPerIP.erase(it);
        }
    }
    if (m_sessionCount.load(std::memory_order_relaxed) > 0)
    {
        m_sessionCount.fetch_sub(1, std::memory_order_relaxed);
    }
}

// FIB-186: reserve an in-flight-handshake slot under the global cap. Returns false when the cap is
// reached; the caller must then close the socket and re-arm accept without starting the (CPU-heavy)
// TLS handshake. Uses a dedicated mutex so it does not contend with the session-cap path. Global
// count only -- a per-IP cap is trivially bypassed by source-IP rotation (see Host.h).
bool Host::tryAcquireHandshakeSlot()
{
    std::lock_guard<std::mutex> lock(x_pendingHandshakes);
    if (m_pendingHandshakes >= m_maxPendingHandshakes)
    {
        return false;
    }
    ++m_pendingHandshakes;
    return true;
}

// FIB-186: release a previously reserved handshake slot. Runs from the HandshakeSlotGuard riding
// the serverHandshake coroutine frame, i.e. exactly once when that frame unwinds.
void Host::releaseHandshakeSlot()
{
    std::lock_guard<std::mutex> lock(x_pendingHandshakes);
    if (m_pendingHandshakes > 0)
    {
        --m_pendingHandshakes;
    }
}

// FIB-186: token-bucket rate limiter for accepted new connections. Refills at
// m_maxConnectionsPerSecond (also the burst cap), consumes one token per accepted connection, and
// returns false once the bucket is empty so the caller drops the connection before the TLS
// handshake. 0 = unlimited. Bounds handshake CPU per unit time (the concurrency caps do not).
bool Host::tryAcquireConnectionToken()
{
    // Lock-free read: m_maxConnectionsPerSecond is set once by GatewayFactory before start() (see
    // setMaxConnectionsPerSecond), so no writer races with this fast-path check.
    if (m_maxConnectionsPerSecond == 0)
    {
        return true;
    }
    std::lock_guard<std::mutex> lock(x_connectionRate);
    auto now = std::chrono::steady_clock::now();
    double elapsed = std::chrono::duration<double>(now - m_lastTokenRefill).count();
    m_lastTokenRefill = now;
    m_connectionTokens = std::min<double>(
        m_maxConnectionsPerSecond, m_connectionTokens + elapsed * m_maxConnectionsPerSecond);
    if (m_connectionTokens >= 1.0)
    {
        m_connectionTokens -= 1.0;
        return true;
    }
    return false;
}

namespace
{
// FIB-184: RAII guard bound to a session's lifetime. Constructed after a slot is acquired and
// attached to the session via setLifetimeGuard(); its destructor (running in ~Session) releases
// the slot. Held via weak_ptr so a Host destroyed before the session does not crash the guard.
struct SessionSlotGuard
{
    std::weak_ptr<Host> host;
    std::string address;
    SessionSlotGuard(std::weak_ptr<Host> _host, std::string _address)
      : host(std::move(_host)), address(std::move(_address))
    {}
    SessionSlotGuard(const SessionSlotGuard&) = delete;
    SessionSlotGuard& operator=(const SessionSlotGuard&) = delete;
    ~SessionSlotGuard()
    {
        if (auto h = host.lock())
        {
            h->releaseSessionSlot(address);
        }
    }
};
}  // namespace

std::shared_ptr<SessionFace> Host::startPeerSession(
    P2PInfo const& p2pInfo, std::shared_ptr<SocketFace> const& socket)
{
    auto weakHost = weak_from_this();

    // FIB-184: enforce the concurrent-session and per-IP caps before creating the session.
    // Past the limit, close the socket and drop the connection so an authenticated peer cannot
    // exhaust memory by churning TLS connections.
    std::string remoteAddress = socket->nodeIPEndpoint().address();
    if (!tryAcquireSessionSlot(remoteAddress))
    {
        HOST_LOG(WARNING) << LOG_BADGE("startPeerSession")
                          << LOG_DESC("session cap reached, reject connection")
                          << LOG_KV("address", remoteAddress)
                          << LOG_KV("sessionCount", m_sessionCount.load())
                          << LOG_KV("maxConcurrentSessions", m_maxConcurrentSessions)
                          << LOG_KV("maxSessionsPerIP", m_maxSessionsPerIP);
        socket->close();
        return nullptr;
    }

    std::shared_ptr<SessionFace> session = m_sessionFactory->createSession(*this, socket);
    // Bind a slot-release guard to the session; the slot is freed when the session is destroyed.
    session->setLifetimeGuard(std::make_shared<SessionSlotGuard>(weakHost, remoteAddress));

    HOST_LOG(DEBUG) << LOG_DESC("startPeerSession, Remote=") << socket->remoteEndpoint()
                    << LOG_KV("local endpoint", socket->localEndpoint())
                    << LOG_KV("shortP2pid", printShortP2pID(p2pInfo.p2pID))
                    << LOG_KV("rawP2pID", printShortP2pID(p2pInfo.rawP2pID));
    return session;
}

/**
 * @brief: remove expired timer
 *         modify alived peers to m_peers
 *         reconnect all nodes recorded in m_staticNodes periodically
 */
void Host::start()
{
    // One-shot lifecycle: Created -> Running once; repeated start or start after stop (or after a
    // failed startAccept launch) is a permanent no-op. Lock held through startAccept() so stop()
    // cannot interleave before the first async_accept is armed (acceptLoop never takes the lock).
    std::lock_guard lifecycleLock(x_acceptLifecycle);
    State expected = State::Created;
    if (!m_state.compare_exchange_strong(expected, State::Running, std::memory_order_acq_rel))
    {
        return;
    }
    if (m_asioInterface->acceptor() != nullptr)
    {
        startAccept();
    }
}

/**
 * @brief : connect to the server
 * @param _nodeIPEndpoint : the endpoint of the connected server
 */
task::Task<std::tuple<NetworkException, P2PInfo, std::shared_ptr<SessionFace>>> Host::connect(
    NodeIPEndpoint _nodeIPEndpoint)
{
    if (!running())
    {
        co_return std::make_tuple(
            NetworkException(0, ""), P2PInfo{}, std::shared_ptr<SessionFace>());
    }
    HOST_LOG(DEBUG) << LOG_DESC("Connecting to node") << LOG_KV("endpoint", _nodeIPEndpoint);
    {
        Guard l(x_pendingConns);
        auto it = m_pendingConns.find(_nodeIPEndpoint);
        if (it != m_pendingConns.end())
        {
            BCOS_LOG(TRACE) << LOG_DESC("connected node is in the pending list")
                            << LOG_KV("endpoint", _nodeIPEndpoint);
            co_return std::make_tuple(
                NetworkException(0, ""), P2PInfo{}, std::shared_ptr<SessionFace>());
        }
    }

    std::shared_ptr<SocketFace> socket = m_asioInterface->newSocket(false, _nodeIPEndpoint);
    co_return co_await clientConnect(std::move(socket), std::move(_nodeIPEndpoint));
}

task::Task<std::tuple<NetworkException, P2PInfo, std::shared_ptr<SessionFace>>> Host::clientConnect(
    std::shared_ptr<SocketFace> socket, NodeIPEndpoint _nodeIPEndpoint)
{
    auto self = shared_from_this();
    try
    {
        /// if async connect timeout, close the socket directly
        auto connectTimer = std::make_shared<boost::asio::steady_timer>(
            socket->ioService(), std::chrono::milliseconds(m_connectTimeThre));
        connectTimer->async_wait([this, socket, _nodeIPEndpoint](
                                     const boost::system::error_code& error) {
            /// return when cancel has been called
            if (error == boost::asio::error::operation_aborted)
            {
                HOST_LOG(DEBUG) << LOG_DESC("AsyncConnect handshake handler revoke this operation");
                return;
            }
            /// connection timer error
            if (error && error != boost::asio::error::operation_aborted)
            {
                HOST_LOG(ERROR) << LOG_DESC("AsyncConnect timer failed")
                                << LOG_KV("errorValue", error.value())
                                << LOG_KV("message", error.message());
            }
            if (socket->isConnected())
            {
                recordConnectFailure(_nodeIPEndpoint, "timeout", "connect/handshake timer");
                erasePendingConns(_nodeIPEndpoint);
                socket->close();
            }
        });
        /// callback async connect
        auto [ec] = co_await m_asioInterface->awaitableResolveConnect(socket);
        if (ec)
        {
            recordConnectFailure(_nodeIPEndpoint, "tcp_connect", ec.message());
            // Settle on the SOCKET's io_context: on RESOLVE failure this coroutine resumed on
            // the resolver's context (resolveConnect invokes the handler inline from the
            // resolver completion), while connectTimer's async_wait handler runs on the
            // socket's — close()/cancel() from here would race it ("Shared objects: Unsafe").
            boost::asio::post(socket->ioService(), [socket, connectTimer]() {
                socket->close();
                connectTimer->cancel();
            });
            co_return std::make_tuple(NetworkException(ConnectError, "Connect failed"), P2PInfo{},
                std::shared_ptr<SessionFace>());
        }
        insertPendingConns(_nodeIPEndpoint);
        /// get the public key of the server during handshake
        std::shared_ptr<std::string> endpointPublicKey = std::make_shared<std::string>();
        m_asioInterface->setVerifyCallback(socket, newVerifyCallback(endpointPublicKey));
        /// call handshakeClient after handshake succeed
        auto [handshakeError] =
            co_await m_asioInterface->awaitableHandshake(socket, ba::ssl::stream_base::client);
        connectTimer->cancel();
        // Pass COPIES of socket/_nodeIPEndpoint, not moves: if handshakeClient itself throws, the
        // catch(...) below settles the operation through socket->close() and
        // erasePendingConns(_nodeIPEndpoint) — both would be moved-from here had they been moved
        // into the call.
        co_return handshakeClient(
            handshakeError, socket, std::move(endpointPublicKey), _nodeIPEndpoint);
    }
    catch (...)
    {
        // never let an exception escape into the resuming asio handler (see FireAwaitable.h)
        HOST_LOG(ERROR) << LOG_DESC("client connect exception")
                        << LOG_KV("endpoint", _nodeIPEndpoint)
                        << LOG_KV("what", boost::current_exception_diagnostic_information());
        // Total completion for the awaiting caller: an exception between insertPendingConns() and
        // handshakeClient() (bad_alloc on endpointPublicKey, setVerifyCallback, or an initiation
        // failure rethrown by await_resume) would otherwise leak the pending-connection entry —
        // permanently blocking every future reconnect to this peer — and orphan the caller's
        // co_await. Settle the operation exactly like the error paths do: erase the entry, close
        // the socket and return the error. The socket teardown is POSTED to the socket's
        // io_context — this catch is reachable on the resolver's thread (see the resolve-failure
        // branch above) as well as on a producer's stack inside an await_suspend, and close()
        // from here would race the connect timer's handler ("Shared objects: Unsafe").
        erasePendingConns(_nodeIPEndpoint);
        boost::asio::post(socket->ioService(), [socket]() { socket->close(); });
        co_return std::make_tuple(NetworkException(ConnectError, "Connect failed"), P2PInfo{},
            std::shared_ptr<SessionFace>());
    }
}

/**
 * @brief : start RLPxHandshake procedure after ssl handshake succeed
 * @param error: error returned by ssl handshake
 * @param socket : ssl socket
 * @param endpointPublicKey: public key of the server obtained from the
 * certificate
 * @param _nodeIPEndpoint : endpoint of the server to connect
 */
std::tuple<NetworkException, P2PInfo, std::shared_ptr<SessionFace>> Host::handshakeClient(
    const boost::system::error_code& error, std::shared_ptr<SocketFace> socket,
    std::shared_ptr<std::string> endpointPublicKey, NodeIPEndpoint _nodeIPEndpoint)
{
    erasePendingConns(_nodeIPEndpoint);
    if (error)
    {
        logHandshakeFailed(
            bcos::LogLevel::WARNING, _nodeIPEndpoint, "ssl_handshake", error.message());

        if (socket->isConnected())
        {
            socket->close();
        }
        return std::make_tuple(NetworkException(ConnectError, "Handshake failed"), P2PInfo{},
            std::shared_ptr<SessionFace>());
    }
    const std::string& nodeInfo = *endpointPublicKey;
    if (nodeInfo.empty())
    {
        logHandshakeFailed(bcos::LogLevel::WARNING, _nodeIPEndpoint, "no_node_id", "outbound");
        socket->close();
        return std::make_tuple(NetworkException(ConnectError, "Handshake failed"), P2PInfo{},
            std::shared_ptr<SessionFace>());
    }

    if (running())
    {
        P2PInfo info;
        obtainNodeInfo(info, nodeInfo);
        clearConnectFailures(_nodeIPEndpoint);
        HOST_LOG(DEBUG) << LOG_DESC("handshakeClient succ")
                        << LOG_KV("local endpoint", socket->localEndpoint());
        auto session = startPeerSession(info, socket);
        if (!session)
        {
            return std::make_tuple(NetworkException(ConnectError, "Session cap reached"), P2PInfo{},
                std::shared_ptr<SessionFace>());
        }
        return std::make_tuple(NetworkException(0, ""), std::move(info), std::move(session));
    }
    return std::make_tuple(NetworkException(0, ""), P2PInfo{}, std::shared_ptr<SessionFace>());
}

/// stop the network and worker thread
void Host::stop()
{
    bool initiated = false;
    std::shared_ptr<task::Channel<AcceptedConnection>> acceptChannel;
    {
        std::lock_guard lifecycleLock(x_acceptLifecycle);
        initiated = (m_state.exchange(State::Stopped, std::memory_order_acq_rel) != State::Stopped);
        if (initiated)
        {
            acceptChannel = m_acceptChannel;
        }
    }
    if (initiated && acceptChannel)
    {
        acceptChannel->cancel(
            std::make_exception_ptr(NetworkException(P2PExceptionType::Disconnect, "HostStopped")));
    }
    // Cancel the acceptor so the accept loop's pending async_accept completes with
    // operation_aborted: acceptLoop's coroutine frame holds a strong reference to this Host, and
    // only the completed accept lets the loop observe stop and exit, releasing it.
    // Posted to the acceptor's io_context (asio objects are not thread-safe, and stop() runs off
    // the pool thread); the ASIOInterface copy keeps the acceptor alive until the cancel runs.
    if (initiated)
    {
        if (auto asioInterface = m_asioInterface;
            asioInterface && asioInterface->acceptor() != nullptr)
        {
            try
            {
                // evaluate the executor BEFORE the move below: the evaluation order of post()'s
                // arguments is unspecified, so moving asioInterface into the lambda first would
                // leave a null shared_ptr for the acceptor() call
                auto executor = asioInterface->acceptor()->get_executor();
                boost::asio::post(executor, [asioInterface = std::move(asioInterface)]() {
                    asioInterface->cancelAcceptor();
                });
            }
            catch (...)
            {
                // stop() also runs from ~Host, which must not throw. Bounded wait below (off pool
                // threads) diagnoses a lost cancel instead of silently leaking the Host graph.
                HOST_LOG(WARNING) << LOG_DESC("cancel acceptor on stop failed")
                                  << LOG_KV(
                                         "what", boost::current_exception_diagnostic_information());
            }
        }
    }
    // Bounded wait on the single shared_future (multi-waiter safe). NEVER block on an I/O pool
    // thread: with 1 worker on the acceptor context, cancelAcceptor is queued behind this thread.
    if (m_acceptLoopStarted.load(std::memory_order_acquire) &&
        !(m_asioInterface && m_asioInterface->isIoPoolThread()))
    {
        try
        {
            if (m_acceptLoopExitFuture.wait_for(std::chrono::seconds(10)) !=
                std::future_status::ready)
            {
                HOST_LOG(ERROR) << LOG_DESC(
                    "accept loop did not exit within 10s of stop(); "
                    "the posted cancel was likely lost and this Host "
                    "(ASIOInterface, acceptor, teardown pool) may leak");
            }
        }
        catch (...)
        {
            HOST_LOG(WARNING) << LOG_DESC("accept loop exit wait failed")
                              << LOG_KV("what", boost::current_exception_diagnostic_information());
        }
    }
    // FIB-186 (vector D): the dedicated teardown executor is deliberately NOT stopped here.
    // Moving to Stopped above is what stops work arriving: Session::drop() checks haveNetwork() and
    // runs the teardown notification inline once it is false, so nothing new is enqueued after this
    // point. The executor is stopped and joined by ~IOServicePool when the Host is destroyed -- the
    // same io_context::stop() + join that the ThreadPool::stop() this replaces performed, so the
    // "no teardown notification outlives the Host" guarantee is unchanged. Stopping it here instead
    // would leave a live Host holding a dead executor, and any drop() racing the state store would
    // silently lose its disconnect notification.
}
std::shared_ptr<task::Channel<bcos::gateway::Host::AcceptedConnection>>
bcos::gateway::Host::makeAcceptChannel()
{
    // Poster schedules consumer wakes on the shared pool while available (inline fallback when
    // pool is gone), captures only weak ASIOInterface (never raw Host this) and never runs the
    // consumer coroutine inline on push/cancel.
    return std::make_shared<task::Channel<AcceptedConnection>>(
        [weakAsio = std::weak_ptr<ASIOInterface>(m_asioInterface)](std::function<void()> wake) {
            if (auto asio = weakAsio.lock())
            {
                try
                {
                    asio->post(std::move(wake));
                    return;
                }
                catch (...)
                {}
            }
            if (wake)
            {
                wake();
            }
        },
        MAX_ACCEPT_QUEUE_SIZE);
}

bcos::gateway::Host::Host(bcos::crypto::Hash::Ptr _hash,
    std::shared_ptr<ASIOInterface> _asioInterface, std::shared_ptr<SessionFactory> _sessionFactory)
  : m_hashImpl(std::move(_hash)),
    m_asioInterface(std::move(_asioInterface)),
    m_sessionFactory(std::move(_sessionFactory))
{
    m_acceptChannel = makeAcceptChannel();
    m_acceptLoopExitFuture = m_acceptLoopExitPromise.get_future().share();
    // FIB-186 (vector D): a single dedicated thread for session-teardown notifications, off the
    // shared IOServicePool that carries inbound-message delivery. See postTeardown / Host.h.
    // A one-worker IOServicePool is the direct replacement for the ThreadPool("p2pTeardown", 1)
    // this used to be: one owned io_context, one owned thread, stopped and joined on destruction.
    m_teardownPool = std::make_shared<bcos::IOServicePool>(1, "p2pTeardown");
}

void bcos::gateway::Host::postTeardown(std::function<void()> f)
{
    // IOServicePool::post already wraps the task in safeExecute, so a throwing teardown
    // notification cannot kill the dedicated thread and wedge every later teardown.
    m_teardownPool->post(std::move(f));
}
bcos::gateway::Host::~Host()
{
    // The accept loop's coroutine frame holds a strong Host reference, so reaching ~Host with
    // Running state still set means the loop was never started — a started-but-never-stopped Host
    // simply never gets here (see the stop() contract on the class comment). Flag the missing
    // stop() rather than letting it pass silently.
    if (running())
    {
        HOST_LOG(WARNING) << LOG_DESC("Host destroyed without stop()");
    }
    // Sessions reference this host's callback manager through std::reference_wrapper, so a
    // session outliving its host is a use-after-free precondition — flag it instead of passing
    // silently (SessionSlotGuard decrements m_sessionCount exactly when a session is destroyed).
    if (m_sessionCount.load() != 0)
    {
        HOST_LOG(WARNING) << LOG_DESC("Host destroyed with live sessions")
                          << LOG_KV("sessionCount", m_sessionCount.load());
    }
    stop();
};
uint16_t bcos::gateway::Host::listenPort() const
{
    return m_listenPort;
}
bool bcos::gateway::Host::haveNetwork() const
{
    return running();
}
std::string bcos::gateway::Host::listenHost() const
{
    return m_listenHost;
}
void bcos::gateway::Host::setHostPort(std::string host, uint16_t port)
{
    m_listenHost = std::move(host);
    m_listenPort = port;
}
bcos::task::Task<bcos::gateway::Host::AcceptedConnection> bcos::gateway::Host::acceptSession()
{
    // m_acceptChannel is created once in constructor and never reassigned by Host start/stop.
    auto acceptChannel = m_acceptChannel;
    co_return co_await acceptChannel->recv();
}

std::function<bool(X509* x509, std::string& pubHex)> bcos::gateway::Host::sslContextPubHandler()
{
    return m_sslContextPubHandler;
}
void bcos::gateway::Host::setSSLContextPubHandler(
    std::function<bool(X509* x509, std::string& pubHex)> _sslContextPubHandler)
{
    m_sslContextPubHandler = std::move(_sslContextPubHandler);
}
std::function<bool(X509* x509, std::string& pubHex)>
bcos::gateway::Host::sslContextPubHandlerWithoutExtInfo()
{
    return m_sslContextPubHandlerWithoutExtInfo;
}
void bcos::gateway::Host::setSSLContextPubHandlerWithoutExtInfo(
    std::function<bool(X509* x509, std::string& pubHex)> _sslContextPubHandlerWithoutExtInfo)
{
    m_sslContextPubHandlerWithoutExtInfo = std::move(_sslContextPubHandlerWithoutExtInfo);
}
bcos::gateway::SessionCallbackManager& bcos::gateway::Host::sessionCallbackManager()
{
    return m_sessionCallbackManager;
}
const std::shared_ptr<ASIOInterface>& bcos::gateway::Host::asioInterface() const
{
    return m_asioInterface;
}
std::shared_ptr<SessionFactory> bcos::gateway::Host::sessionFactory() const
{
    return m_sessionFactory;
}
uint32_t bcos::gateway::Host::newSeq()
{
    return ++m_seq;
}
void bcos::gateway::Host::setPeerBlacklist(PeerBlackWhitelist _peerBlacklist)
{
    m_peerBlacklist = std::move(_peerBlacklist);
}
bcos::gateway::PeerBlackWhitelist& bcos::gateway::Host::peerBlacklist()
{
    return m_peerBlacklist;
}
void bcos::gateway::Host::setPeerWhitelist(PeerBlackWhitelist _peerWhitelist)
{
    m_peerWhitelist = std::move(_peerWhitelist);
}
bcos::gateway::PeerBlackWhitelist& bcos::gateway::Host::peerWhitelist()
{
    return m_peerWhitelist;
}
void bcos::gateway::Host::setEnableSslVerify(bool _enableSSLVerify)
{
    m_enableSSLVerify = _enableSSLVerify;
    HOST_LOG(INFO) << LOG_DESC("setEnableSslVerify")
                   << LOG_KV("enableSSLVerify", m_enableSSLVerify);
}
void bcos::gateway::Host::erasePendingConns(NodeIPEndpoint const& nodeIPEndpoint)
{
    bcos::Guard lock(x_pendingConns);
    auto it = m_pendingConns.find(nodeIPEndpoint);
    if (it != m_pendingConns.end())
    {
        m_pendingConns.erase(it);
    }
}
void bcos::gateway::Host::recordConnectFailure(
    NodeIPEndpoint const& nodeIPEndpoint, std::string_view reason, std::string_view detail)
{
    uint32_t failures = 0;
    {
        bcos::Guard lock(x_connectFailures);
        failures = ++m_connectFailures[nodeIPEndpoint];
    }
    if (failures == 1 || failures % c_connectFailLogEvery == 0)
    {
        HOST_LOG(INFO) << LOG_DESC("PeerConnectFailed") << LOG_KV("endpoint", nodeIPEndpoint)
                       << LOG_KV("reason", reason) << LOG_KV("detail", detail)
                       << LOG_KV("consecutiveFailures", failures);
    }
}

void bcos::gateway::Host::clearConnectFailures(NodeIPEndpoint const& nodeIPEndpoint)
{
    bcos::Guard lock(x_connectFailures);
    m_connectFailures.erase(nodeIPEndpoint);
}

void bcos::gateway::Host::insertPendingConns(NodeIPEndpoint const& nodeIPEndpoint)
{
    bcos::Guard lock(x_pendingConns);
    auto it = m_pendingConns.lower_bound(nodeIPEndpoint);
    if (it == m_pendingConns.end() || *it != nodeIPEndpoint)
    {
        m_pendingConns.emplace_hint(it, nodeIPEndpoint);
    }
}
