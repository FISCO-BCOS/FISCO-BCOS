/**
 *  Copyright (C) 2024 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 * @file Web3Subscribe.h
 * @author: octopus
 * @date 2025/08/11
 */

#pragma once
#include "bcos-boostssl/websocket/WsSession.h"
#include "bcos-rpc/jsonrpc/Common.h"
#include <bcos-framework/protocol/BlockHeader.h>
#include <boost/asio/any_io_executor.hpp>
#include <atomic>
#include <cstdint>
#include <deque>
#include <limits>
#include <span>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace bcos::rpc
{
class Web3JsonRpcImpl;
using Web3JsonRpcImplWeakPtr = std::weak_ptr<Web3JsonRpcImpl>;

/**
 * @brief Web3Subscribe is a class that handles Web3 subscriptions.
 */
class Web3Subscribe : public std::enable_shared_from_this<Web3Subscribe>
{
public:
    using Ptr = std::shared_ptr<Web3Subscribe>;

    static constexpr int32_t SUBSCRIPTION_ID_LENGTH = 16;

    static constexpr std::string_view SUBSCRIBE_METHOD = "eth_subscribe";
    static constexpr std::string_view UNSUBSCRIBE_METHOD = "eth_unsubscribe";

    static constexpr std::string_view SUBSCRIBE_TYPE_NEW_HEADS = "newHeads";
    static constexpr std::string_view SUBSCRIBE_TYPE_PENDING_TRANSACTIONS =
        "newPendingTransactions";
    static constexpr std::string_view SUBSCRIBE_LOGS = "logs";


    explicit Web3Subscribe(std::weak_ptr<Web3JsonRpcImpl> web3JsonRpcImpl,
        std::shared_ptr<std::atomic<std::uint64_t>> pendingAdmissionCutoff = nullptr,
        std::size_t pendingDispatchLimit = 4096, std::size_t pendingWriteLimit = 256)
      : m_web3JsonRpcImpl(std::move(web3JsonRpcImpl)),
        m_pendingAdmissionCutoff(std::move(pendingAdmissionCutoff)),
        m_pendingDispatchLimit(pendingDispatchLimit),
        m_pendingWriteLimit(pendingWriteLimit)
    {
        WEB3_LOG(INFO) << LOG_KV("[NEWOBJ][Web3Subscribe]", this);
    }
    Web3Subscribe(const Web3Subscribe&) = delete;
    Web3Subscribe& operator=(const Web3Subscribe&) = delete;
    Web3Subscribe(Web3Subscribe&&) = delete;
    Web3Subscribe& operator=(Web3Subscribe&&) = delete;
    ~Web3Subscribe();

    bool isSubscribeRequest(const std::string& method)
    {
        return method == SUBSCRIBE_METHOD || method == UNSUBSCRIBE_METHOD;
    }

    /**
     * @brief onSubscribeRequest
     */
    std::string onSubscribeRequest(
        Json::Value request, std::shared_ptr<bcos::boostssl::ws::WsSession> session);
    /**
     * @brief onUnsubscribeRequest
     */
    bool onUnsubscribeRequest(
        Json::Value request, std::shared_ptr<bcos::boostssl::ws::WsSession> session);

    // Activate subscription IDs after their response has been queued for the socket.
    void activateSubscriptions(std::span<const std::string> subscriptionIds);
    void discardUnconfirmedSubscriptions(std::span<const std::string> subscriptionIds);

    /**
     * @brief onRemoveSubscribeBySession
     */
    void onRemoveSubscribeBySession(std::shared_ptr<bcos::boostssl::ws::WsSession> session);

    /**
     * @brief generateSubscriptionId
     */
    std::string generateSubscriptionId();

    /**
     * @brief onNewBlock
     */
    void onNewBlock(int64_t blockNumber);
    void enqueueNewHead(
        bcos::protocol::BlockHeader::ConstPtr header, const boost::asio::any_io_executor& executor);
    void enqueuePendingTransaction(const bcos::crypto::HashType& hash,
        std::uint64_t subscriptionCutoff, const boost::asio::any_io_executor& executor);

public:
    //
    bool isSubscriptionIdExists(const std::string& subscriptionId)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_subscriptions.contains(subscriptionId);
    }

    const auto& endpoint2SubscriptionIds() const { return m_endpoint2SubscriptionIds; }
    const auto& subscriptions() const { return m_subscriptions; }

private:
    using Sessions =
        std::vector<std::pair<std::string, std::shared_ptr<bcos::boostssl::ws::WsSession>>>;
    enum class SubscriptionType
    {
        NewHeads,
        PendingTransactions,
    };
    struct Subscription
    {
        SubscriptionType type;
        std::shared_ptr<bcos::boostssl::ws::WsSession> session;
        std::uint64_t sequence = 0;  // Pending until its subscribe response is queued.
    };
    using Subscriptions = std::unordered_map<std::string, Subscription>;

    std::string addSubscription(
        SubscriptionType type, std::shared_ptr<bcos::boostssl::ws::WsSession> session);
    void eraseSubscription(Subscriptions::iterator subscription);
    void eraseSubscriptionAndEndpoint(Subscriptions::iterator subscription);
    Sessions activeSessions(
        SubscriptionType type, std::uint64_t through = std::numeric_limits<std::uint64_t>::max());
    static void broadcast(const Sessions& sessions, Json::Value result);
    static Json::Value subscriptionResponse(Json::Value result);

    struct PendingTransaction
    {
        bcos::crypto::HashType hash;
        std::uint64_t subscriptionCutoff = 0;
    };
    void schedulePendingDrain(const boost::asio::any_io_executor& executor);
    void drainPendingTransactions(const boost::asio::any_io_executor& executor);
    void publishPendingTransaction(const PendingTransaction& transaction);
    bool isActivePendingSubscriptionLocked(const std::string& id,
        const std::shared_ptr<bcos::boostssl::ws::WsSession>& session,
        std::uint64_t subscriptionCutoff) const;
    bool closePendingSession(const std::string& id,
        const std::shared_ptr<bcos::boostssl::ws::WsSession>& session,
        std::uint64_t subscriptionCutoff);

    std::mutex m_mutex;

    // WsSession endpoint -> subscription id
    std::unordered_map<std::string, std::unordered_set<std::string>> m_endpoint2SubscriptionIds;

    Subscriptions m_subscriptions;
    std::uint64_t m_subscriptionSequence = 0;
    std::size_t m_activeHeadSubscriptions = 0;
    std::size_t m_activePendingSubscriptions = 0;

    std::weak_ptr<Web3JsonRpcImpl> m_web3JsonRpcImpl;
    std::shared_ptr<std::atomic<std::uint64_t>> m_pendingAdmissionCutoff;

    // The dispatch lock only protects the FIFO and its single scheduled drain. No subscription
    // lookup, serialization or socket operation runs with this lock held.
    const std::size_t m_pendingDispatchLimit;
    const std::size_t m_pendingWriteLimit;
    std::mutex m_pendingDispatchMutex;
    std::deque<PendingTransaction> m_pendingTransactions;
    std::uint64_t m_pendingOverflowCutoff = 0;
    bool m_pendingDrainScheduled = false;
};
}  // namespace bcos::rpc
