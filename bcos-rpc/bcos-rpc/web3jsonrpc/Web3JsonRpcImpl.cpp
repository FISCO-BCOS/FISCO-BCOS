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
 * @file Web3JsonRpcImpl.cpp
 * @author: kyonGuo
 * @date 2024/3/21
 */

#include "Web3JsonRpcImpl.h"
#include "bcos-rpc/validator/JsonValidator.h"
#include "bcos-task/Wait.h"
#include "utils/util.h"
#include <boost/asio/post.hpp>

using namespace bcos;
using namespace bcos::rpc;

bcos::rpc::Web3JsonRpcImpl::Web3JsonRpcImpl(std::string const& _groupId,
    uint32_t _batchRequestSizeLimit, bcos::rpc::GroupManager::Ptr const& _groupManager,
    FilterSystem::Ptr filterSystem, bool syncTransaction, bool _enableOPEngine,
    bool _enableMinerApi, bool _enableDebugApi, bool _enableTraceApi, uint64_t gasCap)
  : m_endpoints(_groupManager->getNodeService(_groupId, ""), std::move(filterSystem),
        syncTransaction, gasCap),
    m_endpointsMapping(_enableOPEngine, _enableMinerApi, _enableDebugApi, _enableTraceApi),
    m_batchRequestSizeLimit(_batchRequestSizeLimit)
{
    RPC_LOG(INFO) << LOG_KV("[NEWOBJ][Web3JsonRpcImpl]", this);
}

task::Task<Web3JsonRpcImpl::Response> Web3JsonRpcImpl::handleRequest(
    Json::Value _request, std::shared_ptr<boostssl::ws::WsSession> _session)
{
    Json::Value response;
    try
    {
        auto startT = utcTime();
        if (c_fileLogLevel == TRACE) [[unlikely]]
        {
            WEB3_LOG(TRACE) << LOG_BADGE("handleRequest") << LOG_DESC("begin")
                            << LOG_KV("request", printJson(_request));
        }

        // check request params
        if (auto result{JsonValidator::validate(_request)}; !std::get<bool>(result))
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidRequest, std::get<std::string>(result)));
        }

        std::string method = _request["method"].asString();
        response["id"] = _request["id"];

        if (m_web3Subscribe && m_web3Subscribe->isSubscribeRequest(method))
        {
            auto result = handleSubscribeRequest(_request, method, std::move(_session));
            co_return result;
        }

        auto optHandler = m_endpointsMapping.findHandler(method);
        if (!optHandler.has_value())
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(MethodNotFound, "Method not found"));
        }

        Json::Value const& params = _request["params"];
        Json::Value result;
        auto handler = optHandler.value();
        auto task = (m_endpoints.*handler)(params, result);
        co_await std::move(task);
        result["id"] = _request["id"];
        response = std::move(result);

        if (c_fileLogLevel == TRACE) [[unlikely]]
        {
            auto endT = utcTime();
            WEB3_LOG(TRACE) << LOG_BADGE("handleRequest") << LOG_DESC("end")
                            << LOG_KV("costMs", endT - startT)
                            << LOG_KV("request", printJson(_request))
                            << LOG_KV("response", printJson(response));
        }

        co_return Response{std::move(response), {}};
    }
    catch (const JsonRpcException& e)
    {
        buildJsonError(_request, e.code(), e.msg(), response);
    }
    catch (bcos::Error const& e)
    {
        buildJsonError(_request, InternalError, e.errorMessage(), response);
    }
    catch (...)
    {
        buildJsonError(
            _request, InternalError, boost::current_exception_diagnostic_information(), response);
    }

    co_return Response{std::move(response), {}};
}

void Web3JsonRpcImpl::handleBatchRequest(Json::Value _request,
    std::shared_ptr<boostssl::ws::WsSession> _session, const ResponseSender& _sender)
{
    auto responses = std::make_shared<std::vector<Response>>(_request.size());
    auto leftRequestSize = std::make_shared<std::atomic<size_t>>(_request.size());

    auto startT = utcTime();
    if (c_fileLogLevel == TRACE) [[unlikely]]
    {
        WEB3_LOG(TRACE) << LOG_BADGE("handleBatchRequest") << LOG_DESC("begin")
                        << LOG_KV("reqSize", _request.size());
    }

    Json::ArrayIndex requestIndex{0};
    for (auto& reqItem : _request)
    {
        task::wait([](Web3JsonRpcImpl* self, Json::Value req, auto session, auto responses,
                       auto leftRequestSize, auto requestIndex, decltype(startT) startT,
                       ResponseSender send) mutable -> task::Task<void> {
            (*responses)[requestIndex] =
                co_await self->handleRequest(std::move(req), std::move(session));
            if (leftRequestSize->fetch_sub(1) > 1)
            {
                // Not the last sub-request yet; wait for others to complete.
                co_return;
            }

            Json::Value response(Json::arrayValue);
            std::vector<std::string> pendingSubscriptions;
            for (auto& item : *responses)
            {
                response.append(std::move(item.json));
                if (!item.pendingSubscriptionId.empty())
                {
                    pendingSubscriptions.push_back(std::move(item.pendingSubscriptionId));
                }
            }
            self->sendResponse(response, send, pendingSubscriptions);

            auto endT = utcTime();
            if (c_fileLogLevel == TRACE) [[unlikely]]
            {
                WEB3_LOG(TRACE) << LOG_BADGE("handleBatchRequest") << LOG_DESC("end")
                                << LOG_KV("costMs", endT - startT)
                                << LOG_KV("response", printJson(response));
            }
        }(this, std::move(reqItem), _session, responses, leftRequestSize, requestIndex, startT,
                                                        _sender));
        ++requestIndex;
    }
}

Web3JsonRpcImpl::Response Web3JsonRpcImpl::handleSubscribeRequest(Json::Value _request,
    std::string const& _method, std::shared_ptr<boostssl::ws::WsSession> _session)
{
    if (!_session)
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(InvalidRequest, "Subscribe request only support websocket protocol"));
    }

    Json::Value response;
    if (_request.isObject() && _request.isMember("id"))
    {
        response["id"] = _request["id"];
    }

    if (_method == Web3Subscribe::SUBSCRIBE_METHOD)
    {
        auto pending = m_web3Subscribe->onSubscribeRequest(std::move(_request), _session);
        Json::Value result(pending);
        buildJsonContent(result, response);
        return {std::move(response), std::move(pending)};
    }
    else if (_method == Web3Subscribe::UNSUBSCRIBE_METHOD)
    {
        Json::Value result = m_web3Subscribe->onUnsubscribeRequest(std::move(_request), _session);
        buildJsonContent(result, response);
    }
    else
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidRequest, "Invalid subscribe method"));
    }

    return {std::move(response), {}};
}

void Web3JsonRpcImpl::onRPCRequest(std::string_view _requestBody, const Sender& _sender)
{
    onRPCRequest(_requestBody, nullptr, _sender);
}

void Web3JsonRpcImpl::onRPCRequest(
    const bcos::boostssl::http::HttpRequest& _request, const Sender& _sender)
{
    // JWT verification is mandatory for the engine RPC path: the handler below is only
    // registered together with setJwtVerifier() in
    // RpcFactory::buildWeb3JsonRpc(_enableEngineRpc=true), so m_jwtVerifier is always set when this
    // overload is reachable. The assert is a zero-cost documentation of that invariant (it compiles
    // out under NDEBUG).
    assert(m_jwtVerifier && "m_jwtVerifier is not set");

    std::string authorization;
    if (auto it = _request.find(boost::beast::http::field::authorization); it != _request.end())
    {
        authorization = std::string(it->value());
    }
    auto verifyResult = m_jwtVerifier->verify(authorization);
    if (!verifyResult)
    {
        Json::Value request;
        Json::Value response;
        auto jsonRpcError = bcos::rpc::toJsonRpcJwtErrorCode(verifyResult.error);
        buildJsonError(request, jsonRpcError,
            "JWT authentication failed: " + verifyResult.errorMessage, response);
        auto httpStatus = boost::beast::http::status::unauthorized;
        if (jsonRpcError == bcos::rpc::JwtForbidden)
        {
            httpStatus = boost::beast::http::status::forbidden;
        }
        else if (jsonRpcError == bcos::rpc::InternalError)
        {
            httpStatus = boost::beast::http::status::internal_server_error;
        }
        _sender(toBytesResponse(response), httpStatus);
        return;
    }

    onRPCRequest(_request.body(), nullptr, _sender);
}

void Web3JsonRpcImpl::onRPCRequest(std::string_view _requestBody,
    std::shared_ptr<boostssl::ws::WsSession> _session, const Sender& _sender)
{
    dispatchRequest(_requestBody, std::move(_session),
        [_sender, subscriptions = m_web3Subscribe](bcos::bytes response,
            boost::beast::http::status status, std::span<const std::string> ids) {
            _sender(std::move(response), status);
            if (!ids.empty())
            {
                subscriptions->activateSubscriptions(ids);
            }
        });
}

void Web3JsonRpcImpl::onWebSocketRequest(std::string_view body,
    std::shared_ptr<boostssl::ws::WsSession> session, const WebSocketSender& sender)
{
    dispatchRequest(body, session,
        [session, sender, subscriptions = m_web3Subscribe](bcos::bytes response,
            boost::beast::http::status status, std::span<const std::string> ids) {
            if (ids.empty())
            {
                sender(std::move(response), status);
                return;
            }
            auto stream = session->wsStreamDelegate();
            if (!stream)
            {
                subscriptions->discardUnconfirmedSubscriptions(ids);
                return;
            }
            // The queue's pump and write completion run on this socket's single-worker
            // executor. Neither can consume the response before this handler activates its IDs.
            boost::asio::post(stream->tcpStream().get_executor(),
                [subscriptions, sender, response = std::move(response), status,
                    ids = std::vector<std::string>(ids.begin(), ids.end())]() mutable {
                    try
                    {
                        if (sender(std::move(response), status))
                        {
                            subscriptions->activateSubscriptions(ids);
                            return;
                        }
                    }
                    catch (...)
                    {
                        WEB3_LOG(WARNING)
                            << LOG_BADGE("onWebSocketRequest")
                            << LOG_DESC("cannot enqueue subscription response")
                            << LOG_KV("error", boost::current_exception_diagnostic_information());
                    }
                    subscriptions->discardUnconfirmedSubscriptions(ids);
                });
        });
}

void Web3JsonRpcImpl::sendResponse(const Json::Value& response, const ResponseSender& sender,
    std::span<const std::string> pendingSubscriptions)
{
    try
    {
        sender(toBytesResponse(response), boost::beast::http::status::ok, pendingSubscriptions);
    }
    catch (...)
    {
        if (!pendingSubscriptions.empty())
        {
            m_web3Subscribe->discardUnconfirmedSubscriptions(pendingSubscriptions);
        }
        throw;
    }
}

void Web3JsonRpcImpl::dispatchRequest(std::string_view _requestBody,
    std::shared_ptr<boostssl::ws::WsSession> _session, const ResponseSender& _sender)
{
    auto startT = utcTime();
    Json::Value request;
    Json::Value response;
    try
    {
        if (c_fileLogLevel == TRACE) [[unlikely]]
        {
            WEB3_LOG(TRACE) << LOG_BADGE("onRPCRequest") << LOG_DESC("begin")
                            << LOG_KV("request", _requestBody);
        }

        // parse json
        if (Json::Reader jsonReader;
            !jsonReader.parse(_requestBody.begin(), _requestBody.end(), request))
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidRequest, "Parse json failed"));
        }

        if (request.isObject() && request.isMember("id"))
        {
            response["id"] = request["id"];
        }

        if (request.isArray())
        {
            if (request.size() == 0)
            {
                BOOST_THROW_EXCEPTION(
                    JsonRpcException(InvalidRequest, "The request array is empty"));
            }

            if (request.size() > m_batchRequestSizeLimit)
            {
                BOOST_THROW_EXCEPTION(JsonRpcException(
                    InvalidRequest, "The requested array size exceeds the limit size: " +
                                        std::to_string(m_batchRequestSizeLimit)));
            }

            // JSON-RPC 2.0 §6: a batch (an Array) is answered with an Array of Response
            // objects even when it holds a single call. Unwrapping a one-element array into a
            // plain request answered with a bare object, which ethers.js v6 (whose default
            // network detection is a one-element batch) cannot match (issue #5706).
            handleBatchRequest(std::move(request), std::move(_session), _sender);
            return;
        }

        task::wait([](Web3JsonRpcImpl* self, Json::Value req, auto session,
                       ResponseSender send) mutable -> task::Task<void> {
            auto result = co_await self->handleRequest(std::move(req), std::move(session));
            std::span<const std::string> pendingSubscriptions;
            if (!result.pendingSubscriptionId.empty())
            {
                pendingSubscriptions = {&result.pendingSubscriptionId, 1};
            }
            self->sendResponse(result.json, send, pendingSubscriptions);
        }(this, std::move(request), std::move(_session), _sender));
        return;
    }
    catch (const JsonRpcException& e)
    {
        buildJsonError(request, e.code(), e.msg(), response);
    }
    catch (bcos::Error const& e)
    {
        buildJsonError(request, InternalError, e.errorMessage(), response);
    }
    catch (...)
    {
        std::stringstream msg;
        msg << "Internal error: " << boost::current_exception_diagnostic_information();
        buildJsonError(request, InternalError, msg.str(), response);
    }

    auto respBytes = toBytesResponse(response);

    auto endT = utcTime();
    if (c_fileLogLevel == DEBUG) [[unlikely]]
    {
        WEB3_LOG(DEBUG) << LOG_BADGE("onRPCRequest") << LOG_DESC("end")
                        << LOG_KV("request", _requestBody)
                        << LOG_KV("response", printJson(response))
                        << LOG_KV("costMs", endT - startT);
    }

    _sender(std::move(respBytes), boost::beast::http::status::ok, {});
}
