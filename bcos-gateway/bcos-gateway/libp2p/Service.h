/** @file Service.h
 *  @author monan
 *  @modify first draft
 *  @date 20180910
 *  @author chaychen
 *  @modify realize encode and decode, add timeout, code format
 *  @date 20180911
 */

#pragma once
#include "bcos-crypto/interfaces/crypto/KeyFactory.h"
#include "bcos-framework/gateway/GatewayTypeDef.h"
#include "bcos-framework/protocol/ProtocolInfoCodec.h"
#include "bcos-gateway/libp2p/P2PInterface.h"
#include "bcos-gateway/libp2p/P2PSession.h"
#include <bcos-task/Channel.h>
#include <boost/asio/steady_timer.hpp>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <shared_mutex>


namespace bcos::gateway
{
class Host;
class Gateway;

class Service : public P2PInterface, public std::enable_shared_from_this<Service>
{
public:
    Service(P2PInfo const& _p2pInfo);
    ~Service() override;

    using Ptr = std::shared_ptr<Service>;

    void start() override;
    void stop() override;
    virtual void heartBeat();

    virtual bool active();
    P2pID id() const override;

    virtual void onConnect(
        NetworkException e, P2PInfo const& p2pInfo, std::shared_ptr<SessionFace> session);
    virtual void onDisconnect(NetworkException e, P2PSession::Ptr p2pSession);
    virtual void onMessage(NetworkException e, SessionFace::Ptr session, Message message,
        std::weak_ptr<P2PSession> p2pSessionWeakPtr);

    virtual std::optional<bcos::Error> onBeforeMessage(
        SessionFace& _session, const Message& _message, uint32_t _wireLength);

    virtual void registerUnreachableHandler(std::function<void(std::string)> /*unused*/);

    void sendRespMessageBySession(bytesConstRef _payload, uint32_t _requestSeq,
        std::string _requestSrcP2PNodeID, P2PSession::Ptr _p2pSession) override;

    task::Task<std::optional<Message>> sendMessageByNodeID(P2pID nodeID, Message& header,
        ::ranges::any_view<bytesConstRef> payloads, Options options = Options()) override;

    task::Task<void> sendMessageByNodeIDs(uint16_t _type, const std::vector<P2pID>& _nodeIDs,
        bcos::bytes _payload, Options options = Options()) override;

    /**
     * @brief: (coroutine) broadcast a message to all connected sessions. The message is handed
     *         over as a shared_ptr: broadcastMessageToAll fans out one coroutine per peer and each
     *         task keeps the message alive (the payload rides as a view, zero-copy).
     */
    task::Task<void> broadcastMessageToAll(Message::Ptr message,
        ::ranges::any_view<bytesConstRef, ::ranges::category::forward> payloads,
        Options options = Options()) override;

    /**
     * @brief: (coroutine) broadcast a message to the directly connected sessions only (m_sessions),
     *         without going through the router table. Used for router-table seq gossip which must
     *         only be exchanged between neighbors and propagated hop-by-hop. The message is handed
     *         over as a shared_ptr and kept alive by the per-peer fan-out tasks.
     */
    virtual task::Task<void> broadcastMessageToNeighbors(Message::Ptr message,
        ::ranges::any_view<bytesConstRef, ::ranges::category::forward> payloads,
        Options options = Options());

    virtual std::map<NodeIPEndpoint, P2pID> staticNodes();
    virtual void setStaticNodes(const std::set<NodeIPEndpoint>& staticNodes);

    P2PInfos sessionInfos() override;  ///< Only connected node
    P2PInfo localP2pInfo() override;
    bool isConnected(P2pID const& nodeID) const override;
    bool isReachable(P2pID const& _nodeID) const override;

    std::shared_ptr<Host> host() override;
    virtual void setHost(std::shared_ptr<Host> host);

    uint32_t newSeq() override;

    std::shared_ptr<bcos::crypto::KeyFactory> keyFactory();

    void setKeyFactory(std::shared_ptr<bcos::crypto::KeyFactory> _keyFactory);
    void updateStaticNodes(std::shared_ptr<SocketFace> const& _s, P2pID const& nodeId);

    void registerDisconnectHandler(std::function<void(NetworkException, P2PSession::Ptr)> _handler);

    std::shared_ptr<P2PSession> getP2PSessionByNodeId(P2pID const& _nodeID) const override
    {
        std::shared_lock lock(x_sessions);
        return getP2PSessionByNodeIdWithoutLock(_nodeID);
    }


    void setBeforeMessageHandler(
        std::function<std::optional<bcos::Error>(SessionFace&, const Message&, uint32_t)> _handler);

    bool registerHandlerByMsgType(uint16_t _type, MessageHandler const& _msgHandler) override;

    MessageHandler getMessageHandlerByMsgType(uint16_t _type);

    void eraseHandlerByMsgType(uint16_t _type) override;

    // Global bounded inbound ring and its fixed pool of homogeneous pull workers.
    // DEFAULT_INBOUND_QUEUE_SIZE / _BYTES bound ring occupancy only (stats().bytes). Parked
    // producers hold at most one decoded message each in their SendAwaitable (observable via
    // stats().producerWaiters / stats().parkedBytes, count bounded by Host::maxConcurrentSessions),
    // and a consumer direct handoff holds one item in that consumer's slot; each decoded payload
    // is capped at 32MiB by MAX_MESSAGE_LENGTH and ZstdCompress::MAX_UNCOMPRESSED_SIZE. Worker
    // count defaults to IOServicePool size (or hardware_concurrency). One-shot lifecycle: start()
    // runs at most once and is a no-op after stop(); to restart create a new Service instance.
    constexpr static std::size_t DEFAULT_INBOUND_QUEUE_SIZE = 16384;
    constexpr static std::size_t DEFAULT_INBOUND_QUEUE_BYTES = 256ULL * 1024 * 1024;

    std::shared_ptr<InboundChannel> inboundChannel()
    {
        std::shared_lock lock(x_inboundChannel);
        return m_inboundChannel;
    }

    void setOnMessageHandler(
        std::function<std::optional<bcos::Error>(SessionFace::Ptr, const Message&)> _handler);

    void updatePeerBlacklist(const std::set<std::string>& _strList, const bool _enable) override;
    void updatePeerWhitelist(const std::set<std::string>& _strList, const bool _enable) override;

    virtual std::string getShortP2pID(std::string const& rawP2pID) const;
    virtual std::string getRawP2pID(std::string const& shortP2pID) const;

    virtual void resetP2pID(Message&, bcos::protocol::ProtocolVersion const&);

protected:
    std::shared_ptr<P2PSession> getP2PSessionByNodeIdWithoutLock(P2pID const& _nodeID) const;

    // handshake protocol
    void sendProtocol(P2PSession::Ptr _session);
    void onReceiveProtocol(
        NetworkException _error, std::shared_ptr<P2PSession> _session, const Message& _message);
    void onReceiveHeartbeat(
        NetworkException _error, std::shared_ptr<P2PSession> _session, const Message& _message);

    // handlers called when new-session
    void registerOnNewSession(std::function<void(P2PSession::Ptr)> _handler);
    // handlers called when delete-session
    void registerOnDeleteSession(std::function<void(P2PSession::Ptr)> _handler);

    virtual void callNewSessionHandlers(const P2PSession::Ptr& _session);
    virtual void callDeleteSessionHandlers(const P2PSession::Ptr& _session);

    static task::Task<void> acceptPump(
        std::shared_ptr<Host> _host, std::weak_ptr<Service> _weakSelf);
    task::Task<void> workerLoop(
        std::weak_ptr<Service> _weakSelf, std::shared_ptr<InboundChannel> _channel);
    void dispatchInbound(InboundMessage&& _inbound);
    void onSessionClosed(NetworkException _error, P2PSession::Ptr _p2pSession);
    void ensureInboundChannel();
    void ensureInboundChannelLocked();
    std::shared_ptr<InboundChannel> createInboundChannel();

    friend class ServiceV2;

    using SessionsType = std::map<std::string, P2PSession::Ptr>;
    std::vector<std::function<void(NetworkException, P2PSession::Ptr)>> m_disconnectionHandlers;

    std::shared_ptr<bcos::crypto::KeyFactory> m_keyFactory;

    std::map<NodeIPEndpoint, P2pID> m_staticNodes;
    std::shared_mutex x_nodes;
    std::shared_ptr<Host> m_host;

    // long p2pID to session
    SessionsType m_sessions;
    mutable std::shared_mutex x_sessions;

    P2PInfo m_selfInfo;
    P2pID m_nodeID;
    std::optional<boost::asio::steady_timer> m_timer;
    // One-shot lifecycle state: Created -> Running (first start() CAS) or Created/Running ->
    // Stopped (first stop() exchange). Stopped has no outgoing edge; stop() publishes Stopped
    // before taking x_sessions so onConnect's locked re-check linearizes admission against stop.
    // No Service-level future members: Host::stop() and ~IOServicePool provide the barriers.
    enum class State
    {
        Created,
        Running,
        Stopped
    };
    std::atomic<State> m_state{State::Created};
    bool running() const { return m_state.load(std::memory_order_acquire) == State::Running; }

    std::shared_ptr<InboundChannel> m_inboundChannel;
    mutable std::shared_mutex x_inboundChannel;
    std::size_t m_inboundWorkerCount{0};

    std::array<MessageHandler, bcos::gateway::GatewayMessageType::All> m_msgHandlers{};
    mutable std::shared_mutex x_msgHandlers;

    // the local protocol
    bcos::protocol::ProtocolInfo::ConstPtr m_localProtocol;
    bcos::protocol::ProtocolInfoCodec::ConstPtr m_codec;

    // handlers called when new-session
    std::vector<std::function<void(P2PSession::Ptr)>> m_newSessionHandlers;
    // handlers called when delete-session
    std::vector<std::function<void(P2PSession::Ptr)>> m_deleteSessionHandlers;

    std::function<std::optional<bcos::Error>(SessionFace&, const Message&, uint32_t)>
        m_beforeMessageHandler;
    std::function<std::optional<bcos::Error>(SessionFace::Ptr, const Message&)> m_onMessageHandler;
};

}  // namespace bcos::gateway
