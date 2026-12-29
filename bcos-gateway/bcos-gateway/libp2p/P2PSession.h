/** @file P2PSession.h
 *  @author monan
 *  @date 20181112
 */

#pragma once

#include "bcos-framework/protocol/ProtocolInfo.h"
#include "bcos-gateway/libnetwork/Common.h"
#include "bcos-gateway/libnetwork/Message.h"
#include "bcos-gateway/libnetwork/SessionFace.h"
#include <boost/asio/steady_timer.hpp>
#include <atomic>
#include <memory>
#include <utility>


namespace bcos::gateway
{
class Service;

class P2PSession : public std::enable_shared_from_this<P2PSession>
{
public:
    using Ptr = std::shared_ptr<P2PSession>;

    P2PSession();

    virtual ~P2PSession();

    virtual void start();
    virtual void stop(DisconnectReason reason);
    virtual bool active();
    virtual void heartBeat();

    virtual SessionFace::Ptr session();
    virtual void setSession(std::shared_ptr<SessionFace> session);

    virtual P2pID p2pID();
    virtual std::string printP2pID();
    // Note: the p2pInfo must be setted after session setted
    virtual void setP2PInfo(P2PInfo const& p2pInfo);
    virtual P2PInfo const& p2pInfo() const& { return *m_p2pInfo; }
    virtual std::shared_ptr<P2PInfo> mutableP2pInfo();

    virtual std::weak_ptr<Service> service();
    virtual void setService(std::weak_ptr<Service> service);

    virtual void setProtocolInfo(bcos::protocol::ProtocolInfo::ConstPtr _protocolInfo);
    // empty when negotiate failed or negotiate unfinished
    virtual bcos::protocol::ProtocolInfo::ConstPtr protocolInfo() const;

    task::Task<std::optional<Message>> fastSendP2PMessage(
        Message& message, ::ranges::any_view<bytesConstRef> payloads, Options options);

private:
    SessionFace::Ptr m_session;
    /// gateway p2p info
    std::shared_ptr<P2PInfo> m_p2pInfo;
    std::weak_ptr<Service> m_service;
    std::optional<boost::asio::steady_timer> m_timer;
    // One-shot lifecycle: Created -> Running (first start() CAS) or Created/Running -> Stopped
    // (first stop() exchange). Stopped has no outgoing edge, so start() after stop() is a no-op
    // and P2PSession::active() can never report true for a stopped session.
    enum class State
    {
        Created,
        Running,
        Stopped
    };
    std::atomic<State> m_state{State::Created};
    bool running() const { return m_state.load(std::memory_order_acquire) == State::Running; }
    const static uint32_t HEARTBEAT_INTERVEL = 5000;

    bcos::protocol::ProtocolInfo::Ptr m_protocolInfo = nullptr;
    mutable bcos::SharedMutex x_protocolInfo;
};

}  // namespace bcos::gateway
