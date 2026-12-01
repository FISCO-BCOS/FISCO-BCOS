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
 * @file Web3Subscribe.cpp
 * @author: octopus
 * @date 2025/08/11
 */

#include "bcos-rpc/web3jsonrpc/Web3Subscribe.h"
#include "bcos-boostssl/websocket/WsSession.h"
#include "bcos-rpc/jsonrpc/Common.h"
#include "bcos-rpc/web3jsonrpc/Web3JsonRpcImpl.h"
#include "bcos-rpc/web3jsonrpc/model/BlockResponse.h"
#include "bcos-rpc/web3jsonrpc/utils/util.h"
#include "bcos-task/Wait.h"
#include <boost/asio/post.hpp>
#include <algorithm>

using namespace bcos::rpc;

Web3Subscribe::~Web3Subscribe()
{
    if (m_pendingAdmissionCutoff)
    {
        m_pendingAdmissionCutoff->store(0, std::memory_order_release);
    }
    WEB3_LOG(INFO) << LOG_KV("[DELOBJ][Web3Subscribe]", this);
}

/**
 * @brief onSubscribeRequest
 */
std::string Web3Subscribe::onSubscribeRequest(
    Json::Value request, std::shared_ptr<bcos::boostssl::ws::WsSession> session)
{
    const auto& params = request["params"];
    if (!params.isArray() || params.empty() || !params[0U].isString())
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidRequest, "Unsupported eth_subscribe method"));
    }
    auto const method = params[0U].asString();
    if (method == SUBSCRIBE_TYPE_NEW_HEADS)
    {
        return addSubscription(SubscriptionType::NewHeads, std::move(session));
    }
    if (method == SUBSCRIBE_TYPE_PENDING_TRANSACTIONS && m_pendingAdmissionCutoff)
    {
        if (params.size() > 2 ||
            (params.size() == 2 && (!params[1U].isBool() || params[1U].asBool())))
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(
                InvalidParams, "newPendingTransactions supports only transaction hashes"));
        }
        return addSubscription(SubscriptionType::PendingTransactions, std::move(session));
    }
    WEB3_LOG(INFO) << LOG_BADGE("onSubscribeRequest")
                   << LOG_DESC("Unsupported eth_subscribe method") << LOG_KV("method", method)
                   << LOG_KV("request", printJson(request));
    BOOST_THROW_EXCEPTION(JsonRpcException(InvalidRequest, "Unsupported eth_subscribe method"));
}

/**
 * @brief onUnsubscribeRequest
 */
bool Web3Subscribe::onUnsubscribeRequest(
    Json::Value request, std::shared_ptr<bcos::boostssl::ws::WsSession> session)
{
    std::string subscriptionId = request["params"][0].asString();
    auto endpoint = session->endPoint();

    bool unsubResult = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto subscription = m_subscriptions.find(subscriptionId);
        if (subscription != m_subscriptions.end() &&
            (subscription->second.type != SubscriptionType::PendingTransactions ||
                subscription->second.session == session))
        {
            eraseSubscriptionAndEndpoint(subscription);
            unsubResult = true;
        }
    }

    WEB3_LOG(INFO) << LOG_BADGE("onUnsubscribeRequest") << LOG_KV("subscriptionId", subscriptionId)
                   << LOG_KV("session", endpoint) << LOG_KV("unsub result", unsubResult);
    return unsubResult;
}

std::string Web3Subscribe::addSubscription(
    SubscriptionType type, std::shared_ptr<bcos::boostssl::ws::WsSession> session)
{
    std::string subscriptionId = generateSubscriptionId();
    auto endpoint = session->endPoint();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (session->isClosing())
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidRequest, "WebSocket session is closed"));
        }
        m_subscriptions.emplace(subscriptionId, Subscription{type, std::move(session)});
        m_endpoint2SubscriptionIds[endpoint].insert(subscriptionId);
    }

    WEB3_LOG(INFO) << LOG_BADGE("addSubscription") << LOG_KV("subscriptionId", subscriptionId)
                   << LOG_KV("session", endpoint);

    return subscriptionId;
}

void Web3Subscribe::activateSubscriptions(std::span<const std::string> subscriptionIds)
{
    std::lock_guard lock(m_mutex);
    std::uint64_t cutoff = 0;
    for (auto const& id : subscriptionIds)
    {
        auto it = m_subscriptions.find(id);
        if (it != m_subscriptions.end() && it->second.sequence == 0 &&
            !it->second.session->isClosing())
        {
            it->second.sequence = ++m_subscriptionSequence;
            if (it->second.type == SubscriptionType::PendingTransactions)
            {
                ++m_activePendingSubscriptions;
                cutoff = it->second.sequence;
            }
            else
            {
                ++m_activeHeadSubscriptions;
            }
        }
    }
    if (cutoff != 0)
    {
        m_pendingAdmissionCutoff->store(cutoff, std::memory_order_release);
    }
}

void Web3Subscribe::eraseSubscription(Subscriptions::iterator subscription)
{
    if (subscription->second.sequence != 0)
    {
        if (subscription->second.type == SubscriptionType::NewHeads)
        {
            --m_activeHeadSubscriptions;
        }
        else if (--m_activePendingSubscriptions == 0)
        {
            m_pendingAdmissionCutoff->store(0, std::memory_order_release);
        }
    }
    m_subscriptions.erase(subscription);
}

void Web3Subscribe::eraseSubscriptionAndEndpoint(Subscriptions::iterator subscription)
{
    auto endpoint = m_endpoint2SubscriptionIds.find(subscription->second.session->endPoint());
    if (endpoint != m_endpoint2SubscriptionIds.end())
    {
        endpoint->second.erase(subscription->first);
        if (endpoint->second.empty())
        {
            m_endpoint2SubscriptionIds.erase(endpoint);
        }
    }
    eraseSubscription(subscription);
}

void Web3Subscribe::discardUnconfirmedSubscriptions(std::span<const std::string> subscriptionIds)
{
    std::lock_guard lock(m_mutex);
    for (const auto& id : subscriptionIds)
    {
        auto subscription = m_subscriptions.find(id);
        if (subscription != m_subscriptions.end() && subscription->second.sequence == 0)
        {
            eraseSubscriptionAndEndpoint(subscription);
        }
    }
}

void Web3Subscribe::onRemoveSubscribeBySession(
    std::shared_ptr<bcos::boostssl::ws::WsSession> session)
{
    auto endpoint = session->endPoint();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto it = m_endpoint2SubscriptionIds.find(endpoint);
        if (it != m_endpoint2SubscriptionIds.end())
        {
            std::erase_if(it->second, [&](const std::string& subscriptionId) {
                auto subscription = m_subscriptions.find(subscriptionId);
                if (subscription == m_subscriptions.end())
                {
                    return true;
                }
                if (subscription->second.session != session)
                {
                    return false;
                }
                eraseSubscription(subscription);
                return true;
            });
            if (it->second.empty())
            {
                m_endpoint2SubscriptionIds.erase(it);
            }
        }
    }

    WEB3_LOG(INFO)
        << LOG_BADGE("onRemoveSubscribeBySession")
        << LOG_DESC("remove all subscriptions on this session for the session has been inactive")
        << LOG_KV("session", endpoint);
}

Web3Subscribe::Sessions Web3Subscribe::activeSessions(SubscriptionType type, std::uint64_t through)
{
    std::lock_guard lock(m_mutex);
    Sessions sessions;
    sessions.reserve(type == SubscriptionType::NewHeads ? m_activeHeadSubscriptions :
                                                          m_activePendingSubscriptions);
    for (const auto& [id, subscription] : m_subscriptions)
    {
        if (subscription.type == type && subscription.sequence != 0 &&
            subscription.sequence <= through)
        {
            sessions.emplace_back(id, subscription.session);
        }
    }
    return sessions;
}

Json::Value Web3Subscribe::subscriptionResponse(Json::Value result)
{
    Json::Value response;
    response["jsonrpc"] = "2.0";
    response["method"] = "eth_subscription";
    response["params"]["result"] = std::move(result);
    return response;
}

void Web3Subscribe::broadcast(const Sessions& sessions, Json::Value result)
{
    auto response = subscriptionResponse(std::move(result));
    for (const auto& [subscriptionId, session] : sessions)
    {
        response["params"]["subscription"] = subscriptionId;
        bcos::boostssl::ws::WsMessage message(session->rawMessage());
        message.setPayload(toBytesResponse(response));
        session->asyncSendMessage(message);
    }
}

void Web3Subscribe::enqueueNewHead(
    bcos::protocol::BlockHeader::ConstPtr header, const boost::asio::any_io_executor& executor)
{
    // Record the latest subscriber at publication without enumerating sessions in forkchoice.
    // The queued delivery sees only subscriptions that existed then and are still active.
    std::uint64_t subscriptionCutoff;
    {
        std::lock_guard lock(m_mutex);
        if (m_activeHeadSubscriptions == 0)
        {
            return;
        }
        subscriptionCutoff = m_subscriptionSequence;
    }
    boost::asio::post(executor, [weak = weak_from_this(), header = std::move(header),
                                    subscriptionCutoff] {
        try
        {
            auto subscriber = weak.lock();
            if (!subscriber)
            {
                return;
            }
            auto sessions =
                subscriber->activeSessions(SubscriptionType::NewHeads, subscriptionCutoff);
            if (!sessions.empty())
            {
                Json::Value result;
                combineBlockHeaderResponse(result, *header);
                broadcast(sessions, std::move(result));
            }
        }
        catch (...)
        {
            WEB3_LOG(WARNING) << LOG_BADGE("enqueueNewHead")
                              << LOG_DESC("cannot send OP newHeads notification")
                              << LOG_KV("error", boost::current_exception_diagnostic_information());
        }
    });
}

void Web3Subscribe::enqueuePendingTransaction(const bcos::crypto::HashType& hash,
    std::uint64_t subscriptionCutoff, const boost::asio::any_io_executor& executor)
{
    std::lock_guard lock(m_pendingDispatchMutex);
    if (m_pendingOverflowCutoff != 0 || m_pendingTransactions.size() >= m_pendingDispatchLimit)
    {
        // An overflowing stream cannot deliver a complete sequence. Keep the newest affected
        // cutoff so the drain closes those sockets, and never replay the lost admissions.
        m_pendingOverflowCutoff = std::max(m_pendingOverflowCutoff, subscriptionCutoff);
        m_pendingTransactions.clear();
    }
    else
    {
        m_pendingTransactions.push_back({hash, subscriptionCutoff});
    }
    if (!m_pendingDrainScheduled)
    {
        schedulePendingDrain(executor);
    }
}

void Web3Subscribe::schedulePendingDrain(const boost::asio::any_io_executor& executor)
{
    boost::asio::post(executor, [weak = weak_from_this(), executor] {
        if (auto subscriber = weak.lock())
        {
            subscriber->drainPendingTransactions(executor);
        }
    });
    m_pendingDrainScheduled = true;
}

void Web3Subscribe::drainPendingTransactions(const boost::asio::any_io_executor& executor)
{
    try
    {
        // Yield between batches so the socket write pumps and other I/O can run.
        constexpr std::size_t batchSize = 32;
        for (std::size_t index = 0; index < batchSize; ++index)
        {
            PendingTransaction transaction;
            std::uint64_t overflowCutoff;
            {
                std::lock_guard lock(m_pendingDispatchMutex);
                overflowCutoff = std::exchange(m_pendingOverflowCutoff, 0);
                if (overflowCutoff == 0)
                {
                    if (m_pendingTransactions.empty())
                    {
                        m_pendingDrainScheduled = false;
                        return;
                    }
                    transaction = m_pendingTransactions.front();
                    m_pendingTransactions.pop_front();
                }
            }
            if (overflowCutoff != 0)
            {
                WEB3_LOG(WARNING)
                    << LOG_BADGE("drainPendingTransactions")
                    << LOG_DESC("pending notification queue full; closing affected sockets")
                    << LOG_KV("limit", m_pendingDispatchLimit);
                for (const auto& [id, session] :
                    activeSessions(SubscriptionType::PendingTransactions, overflowCutoff))
                {
                    closePendingSession(id, session, overflowCutoff);
                }
            }
            else
            {
                publishPendingTransaction(transaction);
            }
        }

        std::lock_guard lock(m_pendingDispatchMutex);
        if (m_pendingTransactions.empty() && m_pendingOverflowCutoff == 0)
        {
            m_pendingDrainScheduled = false;
            return;
        }
        schedulePendingDrain(executor);
    }
    catch (...)
    {
        {
            std::lock_guard lock(m_pendingDispatchMutex);
            m_pendingDrainScheduled = false;
        }
        WEB3_LOG(WARNING) << LOG_BADGE("drainPendingTransactions")
                          << LOG_DESC("cannot drain pending transaction notifications")
                          << LOG_KV("error", boost::current_exception_diagnostic_information());
    }
}

void Web3Subscribe::publishPendingTransaction(const PendingTransaction& transaction)
{
    auto sessions =
        activeSessions(SubscriptionType::PendingTransactions, transaction.subscriptionCutoff);
    if (sessions.empty())
    {
        return;
    }
    auto response = subscriptionResponse(transaction.hash.hexPrefixed());
    for (const auto& [id, session] : sessions)
    {
        response["params"]["subscription"] = id;
        auto payload = toBytesResponse(response);
        bool queued;
        {
            // A canceled ID cannot be appended after its unsubscribe reply. Serialize the
            // event beforehand and schedule its socket pump after releasing this lock.
            std::lock_guard lock(m_mutex);
            if (!isActivePendingSubscriptionLocked(id, session, transaction.subscriptionCutoff))
            {
                continue;
            }
            queued = session->enqueueRawNotification(std::move(payload), m_pendingWriteLimit);
        }
        if (queued)
        {
            session->scheduleBoundedWritePump();
        }
        else if (closePendingSession(id, session, transaction.subscriptionCutoff))
        {
            WEB3_LOG(WARNING) << LOG_BADGE("publishPendingTransaction")
                              << LOG_DESC("cannot enqueue pending notification; closing socket")
                              << LOG_KV("endpoint", session->endPoint())
                              << LOG_KV("writeQueueLimit", m_pendingWriteLimit);
        }
    }
}

bool Web3Subscribe::isActivePendingSubscriptionLocked(const std::string& id,
    const std::shared_ptr<bcos::boostssl::ws::WsSession>& session,
    std::uint64_t subscriptionCutoff) const
{
    auto it = m_subscriptions.find(id);
    return it != m_subscriptions.end() &&
           it->second.type == SubscriptionType::PendingTransactions &&
           it->second.session == session && it->second.sequence != 0 &&
           it->second.sequence <= subscriptionCutoff && !session->isClosing();
}

bool Web3Subscribe::closePendingSession(const std::string& id,
    const std::shared_ptr<bcos::boostssl::ws::WsSession>& session, std::uint64_t subscriptionCutoff)
{
    {
        std::lock_guard lock(m_mutex);
        if (!isActivePendingSubscriptionLocked(id, session, subscriptionCutoff))
        {
            return false;
        }
        session->asyncDrop(bcos::boostssl::ws::WsError::MessageOverflow);
    }
    onRemoveSubscribeBySession(session);
    return true;
}

void Web3Subscribe::onNewBlock(int64_t blockNumber)
{
    auto sessions = activeSessions(SubscriptionType::NewHeads);
    if (sessions.empty())
    {
        return;
    }

    task::wait([](int64_t blockNumber, std::weak_ptr<Web3JsonRpcImpl> weakWeb3JsonRpc,
                   Sessions sessions) -> task::Task<void> {
        try
        {
            auto web3JsonRpc = weakWeb3JsonRpc.lock();
            if (!web3JsonRpc)
            {
                co_return;
            }

            std::stringstream ss;
            ss << std::hex << blockNumber;

            Json::Value params(Json::arrayValue);
            params.append("0x" + ss.str());
            params.append(false);

            Json::Value result;
            co_await web3JsonRpc->endpoints().getBlockByNumber(params, result);

            if (result.isMember("result") && result["result"].isMember("transactions"))
            {
                result["result"].removeMember("transactions");
            }

            broadcast(sessions, std::move(result["result"]));
        }
        catch (...)
        {
            WEB3_LOG(ERROR) << LOG_BADGE("onNewBlock") << LOG_DESC("getBlockByNumber failed")
                            << LOG_KV("blockNumber", blockNumber)
                            << LOG_KV("error", boost::current_exception_diagnostic_information());
        }
    }(blockNumber, m_web3JsonRpcImpl, std::move(sessions)));
}

std::string Web3Subscribe::generateSubscriptionId()
{
    std::mt19937 gen{std::random_device{}()};
    std::uniform_int_distribution<uint8_t> dis(0, 255);

    std::stringstream ss;
    ss << "0x";
    for (int i = 0; i < SUBSCRIPTION_ID_LENGTH; ++i)
    {
        uint8_t byte = dis(gen);
        ss << std::hex << std::setfill('0') << std::setw(2) << static_cast<int>(byte);
    }

    return ss.str();
}
