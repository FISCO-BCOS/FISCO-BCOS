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
 * @file Web3JsonRpcImpl.h
 * @author: kyonGuo
 * @date 2024/3/21
 */
#pragma once
#include "bcos-rpc/groupmgr/GroupManager.h"
#include "bcos-rpc/web3jsonrpc/Web3Subscribe.h"
#include "bcos-rpc/web3jsonrpc/endpoints/Endpoints.h"
#include "bcos-rpc/web3jsonrpc/endpoints/EndpointsMapping.h"
#include <bcos-rpc/jwtAuth/JwtVerifier.h>
#include <bcos-task/Task.h>
#include <json/json.h>
#include <boost/beast/http/status.hpp>
#include <span>
namespace bcos::rpc
{
class Web3JsonRpcImpl : public std::enable_shared_from_this<Web3JsonRpcImpl>
{
public:
    using Ptr = std::shared_ptr<Web3JsonRpcImpl>;
    using WeakPtr = std::weak_ptr<Web3JsonRpcImpl>;
    using Sender = std::function<void(bcos::bytes, boost::beast::http::status)>;
    using WebSocketSender = std::function<bool(bcos::bytes, boost::beast::http::status)>;
    Web3JsonRpcImpl(std::string const& _groupId, uint32_t _batchRequestSizeLimit,
        bcos::rpc::GroupManager::Ptr const& _groupManager, FilterSystem::Ptr filterSystem,
        bool syncTransaction, bool _enableOPEngine, bool _enableMinerApi = false,
        bool _enableDebugApi = false, bool _enableTraceApi = false,
        uint64_t gasCap = tool::NodeConfig::DEFAULT_WEB3_RPC_GAS_CAP);
    ~Web3JsonRpcImpl() = default;

    void setJwtVerifier(bcos::rpc::JwtVerifier::Ptr _jwtVerifier)
    {
        m_jwtVerifier = std::move(_jwtVerifier);
    }

    void onRPCRequest(std::string_view _requestBody, const Sender& _sender);

    void onRPCRequest(std::string_view _requestBody,
        std::shared_ptr<boostssl::ws::WsSession> _session, const Sender& _sender);

    void onRPCRequest(const bcos::boostssl::http::HttpRequest& _request, const Sender& _sender);
    void onWebSocketRequest(std::string_view body, std::shared_ptr<boostssl::ws::WsSession> session,
        const WebSocketSender& sender);

    void setWeb3Subscribe(Web3Subscribe::Ptr _web3Subscribe)
    {
        m_web3Subscribe = std::move(_web3Subscribe);
    }
    Web3Subscribe::Ptr web3Subscribe() const { return m_web3Subscribe; }

    Endpoints& endpoints() { return m_endpoints; }

private:
    using ResponseSender =
        std::function<void(bcos::bytes, boost::beast::http::status, std::span<const std::string>)>;

    struct Response
    {
        Json::Value json;
        std::string pendingSubscriptionId;
    };

    task::Task<Response> handleRequest(
        Json::Value _request, std::shared_ptr<boostssl::ws::WsSession> _session);
    void dispatchRequest(std::string_view body, std::shared_ptr<boostssl::ws::WsSession> session,
        const ResponseSender& sender);
    void handleBatchRequest(Json::Value _request, std::shared_ptr<boostssl::ws::WsSession> _session,
        const ResponseSender& _sender);
    void sendResponse(const Json::Value& response, const ResponseSender& sender,
        std::span<const std::string> pendingSubscriptions);
    Response handleSubscribeRequest(Json::Value _request, std::string const& _method,
        std::shared_ptr<boostssl::ws::WsSession> _session);

    Endpoints m_endpoints;
    EndpointsMapping m_endpointsMapping;
    bcos::rpc::JwtVerifier::Ptr m_jwtVerifier;
    // Note: only use in one group
    Web3Subscribe::Ptr m_web3Subscribe;
    uint32_t m_batchRequestSizeLimit;
};
}  // namespace bcos::rpc
