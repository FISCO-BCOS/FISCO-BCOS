
/** @file Session.h
 * @author Gav Wood <i@gavwood.com>
 * @author Alex Leverington <nessence@gmail.com>
 * @date 2014
 * @author toxotguo
 * @date 2018
 *
 * @author: yujiechen
 * @date: 2018-09-19
 * @modification: remove addNote interface
 */

#pragma once
#include "bcos-framework/gateway/GatewayTypeDef.h"
#include "bcos-gateway/libnetwork/Common.h"
#include "bcos-gateway/libnetwork/Message.h"
#include "bcos-gateway/libnetwork/SessionCallback.h"
#include "bcos-task/Channel.h"
#include "bcos-task/Task.h"
#include "bcos-utilities/Error.h"
#include <bcos-utilities/AnyView.h>
#include <boost/asio.hpp>
#include <optional>


namespace bcos::gateway
{
class P2PSession;
class SocketFace;

class SessionFace
{
public:
    using Ptr = std::shared_ptr<SessionFace>;

    SessionFace() = default;
    SessionFace(const SessionFace&) = delete;
    SessionFace(SessionFace&&) = delete;
    SessionFace& operator=(SessionFace&&) = delete;
    SessionFace& operator=(const SessionFace&) = delete;
    virtual ~SessionFace() noexcept = default;

    virtual void start() = 0;
    virtual void disconnect(DisconnectReason) = 0;

    virtual task::Task<std::optional<Message>> fastSendMessage(
        const Message& header, ::ranges::any_view<bytesConstRef> payloads, Options options) = 0;

    virtual std::shared_ptr<SocketFace> socket() = 0;

    // Non-pure hooks for the pull-based inbound path; default no-ops keep lightweight test
    // doubles source-compatible. setCloseHandler fires at most once from drop() on the teardown
    // executor (or inline once network is down). setP2PSession binds the owning P2PSession weak
    // reference carried in queue items.
    virtual void setCloseHandler(
        std::function<void(NetworkException, SessionFace::Ptr)> /*handler*/)
    {}
    virtual void setP2PSession(std::weak_ptr<P2PSession> /*p2pSession*/) {}


    // Outgoing pre-send check (rate limiting). _wireLength is the actual frame size including the
    // payload views — a zero-copy message does not carry its payload, so message.length() alone
    // under-counts.
    virtual void setBeforeMessageHandler(std::function<std::optional<bcos::Error>(
            SessionFace&, const Message&, uint32_t _wireLength)>
            handler) = 0;

    virtual NodeIPEndpoint nodeIPEndpoint() const = 0;

    // FIB-184: bind an opaque object to this session's lifetime (released when the session is
    // destroyed). Non-pure so existing test doubles need not implement it.
    virtual void setLifetimeGuard(std::shared_ptr<void> /*guard*/) {}

    virtual bool active() const = 0;

    virtual std::size_t writeQueueSize() = 0;
};

// Item queued into the global bounded inbound channel shared by all sessions of a Service.
// p2pSession is a weak_ptr so queued items never pin a disconnected P2PSession in memory.
struct InboundMessage
{
    std::weak_ptr<P2PSession> p2pSession;
    Message message;
};
using InboundChannel = task::Channel<InboundMessage>;

inline std::size_t inboundMessageBytes(const InboundMessage& _inbound)
{
    return sizeof(InboundMessage) + _inbound.message.ownedStorageBytes();
}
}  // namespace bcos::gateway
