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
 * @file EngineEndpoint.h
 * @author: GitHub Copilot
 * @date 2026/5/7
 */

#pragma once

#include "bcos-rpc/groupmgr/NodeService.h"
#include "bcos-task/Task.h"
#include <bcos-framework/engine/OpCanonicalReader.h>
#include <json/json.h>
#include <atomic>

namespace bcos::rpc
{
class EngineEndpoint
{
public:
    explicit EngineEndpoint(NodeService::Ptr nodeService);
    ~EngineEndpoint() = default;

    task::Task<void> exchangeCapabilities(const Json::Value&, Json::Value&);
    task::Task<void> forkchoiceUpdatedV1(const Json::Value&, Json::Value&);
    task::Task<void> forkchoiceUpdatedV2(const Json::Value&, Json::Value&);
    task::Task<void> forkchoiceUpdatedV3(const Json::Value&, Json::Value&);
    task::Task<void> forkchoiceUpdatedV4(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadV1(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadV2(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadV3(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadV4(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadV5(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadV6(const Json::Value&, Json::Value&);
    task::Task<void> newPayloadV1(const Json::Value&, Json::Value&);
    task::Task<void> newPayloadV2(const Json::Value&, Json::Value&);
    task::Task<void> newPayloadV3(const Json::Value&, Json::Value&);
    task::Task<void> newPayloadV4(const Json::Value&, Json::Value&);
    task::Task<void> newPayloadV5(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadBodiesByHashV1(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadBodiesByRangeV1(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadBodiesByHashV2(const Json::Value&, Json::Value&);
    task::Task<void> getPayloadBodiesByRangeV2(const Json::Value&, Json::Value&);
    task::Task<void> getBlobsV1(const Json::Value&, Json::Value&);
    task::Task<void> getBlobsV2(const Json::Value&, Json::Value&);
    task::Task<void> getBlobsV3(const Json::Value&, Json::Value&);
    task::Task<void> getBlobsV4(const Json::Value&, Json::Value&);
    // engine_getClientVersionV1 is the current spec/geth name; engine_exchangeClientVersionV1
    // is the pre-rename draft name older CLs still call. Both dispatch to the same handler.
    task::Task<void> getClientVersionV1(const Json::Value&, Json::Value&);
    task::Task<void> exchangeClientVersionV1(const Json::Value&, Json::Value&);

private:
    task::Task<void> handleForkchoiceUpdated(
        engine::ApiVersion version, const Json::Value&, Json::Value&);
    task::Task<void> handleGetPayload(engine::ApiVersion version, const Json::Value&, Json::Value&);
    task::Task<void> handleNewPayload(engine::ApiVersion version, const Json::Value&, Json::Value&);

    /// The block at `number` as an ExecutionPayloadBodyV1 JSON value (raw
    /// EIP-2718 transactions; withdrawals only for Shanghai+ blocks), or Json::nullValue
    /// when the block — or a Shanghai+ block's withdrawals sidecar row — is unavailable.
    task::Task<Json::Value> payloadBodyAtNumber(protocol::BlockNumber number,
        engine::OpCanonicalReader::HeadReadView const* view, bool bodyV2);
    /// Render a fetched block's payload body. V2 adds a null blockAccessList for
    /// pre-Amsterdam blocks.
    task::Task<Json::Value> payloadBodyOf(protocol::Block::Ptr const& block, bool bodyV2);
    task::Task<void> handleGetPayloadBodiesByHash(
        std::string_view method, bool bodyV2, const Json::Value&, Json::Value&);
    task::Task<void> handleGetPayloadBodiesByRange(
        std::string_view method, bool bodyV2, const Json::Value&, Json::Value&);

    /// The blob items for @p versionedHashes: the pool first (the spec's data source), then
    /// the recent committed blocks' sidecar rows; nullopt per hash not held.
    task::Task<std::vector<std::optional<engine::BlobItem>>> lookupBlobs(
        std::string_view method, const Json::Value& request);
    /// engine_getBlobsV2 (@p partial = false: null unless every blob is held) and V3
    /// (@p partial = true: null per missing position), both over version-1 sidecars.
    task::Task<void> handleGetBlobsCellProofs(
        std::string_view method, bool partial, const Json::Value&, Json::Value&);
    /// Whether the Osaka fork is active at the committed head's timestamp — the gate the
    /// getBlobs family switches on (geth: head.Time against the fork schedule).
    task::Task<bool> osakaActiveAtHead();

    /// Build a JSON-RPC error response when the engine service is unavailable.
    void buildEngineNotAvailableError(Json::Value& response) const;

    /// Build the -38005 answer for a method version this node does not implement.
    void buildUnimplementedVersionError(std::string_view method, Json::Value& response) const;

    /// One in-flight V4 newPayload; a concurrent second call answers SYNCING.
    std::atomic<bool> m_opPayloadBusy{false};

    NodeService::Ptr m_nodeService;
};
}  // namespace bcos::rpc
