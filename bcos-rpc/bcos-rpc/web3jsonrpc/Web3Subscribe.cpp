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

using namespace bcos::rpc;

/**
 * @brief onSubscribeRequest
 */
std::string Web3Subscribe::onSubscribeRequest(
    Json::Value request, std::shared_ptr<bcos::boostssl::ws::WsSession> session)
{
    std::string method = request["params"][0].asString();
    if (method == SUBSCRIBE_TYPE_NEW_HEADS)
    {
        return onSubscribeNewHeads(std::move(request), std::move(session));
    }
    else
    {
        WEB3_LOG(INFO) << LOG_BADGE("onSubscribeRequest")
                       << LOG_DESC("Unsupported eth_subscribe method") << LOG_KV("method", method)
                       << LOG_KV("request", printJson(request));
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidRequest, "Unsupported eth_subscribe method"));
    }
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
        auto result = m_newHeads2Session.erase(subscriptionId);
        auto it = m_endpoint2SubscriptionIds.find(endpoint);
        if (it != m_endpoint2SubscriptionIds.end())
        {
            it->second.erase(subscriptionId);
            if (it->second.empty())
            {
                m_endpoint2SubscriptionIds.erase(it);
            }
        }
        unsubResult = result > 0;
    }

    WEB3_LOG(INFO) << LOG_BADGE("onUnsubscribeRequest") << LOG_KV("subscriptionId", subscriptionId)
                   << LOG_KV("session", endpoint) << LOG_KV("unsub result", unsubResult);
    return unsubResult;
}

std::string Web3Subscribe::onSubscribeNewHeads(
    Json::Value request, std::shared_ptr<bcos::boostssl::ws::WsSession> session)
{
    std::string subscriptionId = generateSubscriptionId();
    auto endpoint = session->endPoint();

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_newHeads2Session[subscriptionId] = {std::move(session)};
        m_endpoint2SubscriptionIds[endpoint].insert(subscriptionId);
    }

    WEB3_LOG(INFO) << LOG_BADGE("onSubscribeNewHeads") << LOG_KV("subscriptionId", subscriptionId)
                   << LOG_KV("session", endpoint);

    return subscriptionId;
}

void Web3Subscribe::activateNewHeadSubscriptions(std::span<const std::string> subscriptionIds)
{
    std::lock_guard lock(m_mutex);
    for (auto const& id : subscriptionIds)
    {
        auto it = m_newHeads2Session.find(id);
        if (it != m_newHeads2Session.end() && it->second.sequence == 0)
        {
            it->second.sequence = ++m_subscriptionSequence;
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
            for (const auto& subscriptionId : it->second)
            {
                m_newHeads2Session.erase(subscriptionId);
            }
            m_endpoint2SubscriptionIds.erase(it);
        }
    }

    WEB3_LOG(INFO)
        << LOG_BADGE("onRemoveSubscribeBySession")
        << LOG_DESC("remove all subscriptions on this session for the session has been inactive")
        << LOG_KV("session", endpoint);
}

Web3Subscribe::Sessions Web3Subscribe::headSessions(std::uint64_t through)
{
    std::lock_guard lock(m_mutex);
    Sessions sessions;
    sessions.reserve(m_newHeads2Session.size());
    for (const auto& [id, subscription] : m_newHeads2Session)
    {
        if (subscription.sequence != 0 && subscription.sequence <= through)
        {
            sessions.emplace_back(id, subscription.session);
        }
    }
    return sessions;
}

void Web3Subscribe::broadcastHead(const Sessions& sessions, Json::Value header)
{
    Json::Value response;
    response["jsonrpc"] = "2.0";
    response["method"] = "eth_subscription";
    response["params"]["result"] = std::move(header);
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
    if (!header)
    {
        return;
    }
    // Record the latest subscriber at publication without enumerating sessions in forkchoice.
    // The queued delivery sees only subscriptions that existed then and are still active.
    std::uint64_t subscriptionCutoff;
    {
        std::lock_guard lock(m_mutex);
        if (m_newHeads2Session.empty())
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
            auto sessions = subscriber->headSessions(subscriptionCutoff);
            if (!sessions.empty())
            {
                Json::Value result;
                combineBlockHeaderResponse(result, *header);
                broadcastHead(sessions, std::move(result));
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

void Web3Subscribe::onNewBlock(int64_t blockNumber)
{
    auto sessions = headSessions();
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

            broadcastHead(sessions, std::move(result["result"]));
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
