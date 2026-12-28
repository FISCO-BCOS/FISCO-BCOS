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
 * @file EndpointsMapping.cpp
 * @author: kyonGuo
 * @date 2024/3/28
 */

#include "EndpointsMapping.h"

#include "EthMethods.h"

#include <bcos-rpc/jsonrpc/Common.h>

namespace bcos::rpc
{
std::optional<EndpointsMapping::Handler> EndpointsMapping::findHandler(
    const std::string& _method) const
{
    auto it = m_handlers.find(_method);
    if (it == m_handlers.end())
    {
        return std::nullopt;
    }
    return it->second;
}

void EndpointsMapping::addHandlers(
    bool enableOPEngine, bool enableMinerApi, bool enableDebugApi, bool enableTraceApi)
{
    if (enableOPEngine)
    {
        addEngineHandlers();
    }
    addEthHandlers();
    if (enableMinerApi)
    {
        addMinerHandlers();
    }
    addNetHandlers();
    addWeb3Handlers();
    // The debug namespace serves the fault-proof preimage oracle and is opt-in per listener
    // ([engine_rpc] / [web3_rpc] enable_debug_api), mirroring the miner-namespace gate.
    if (enableDebugApi)
    {
        addDebugHandlers();
    }
    if (enableTraceApi)
    {
        m_handlers[methodString(EthMethod::debug_traceTransaction)] = &Endpoints::traceTransaction;
    }
    for (auto& [method, _] : m_handlers)
    {
        WEB3_LOG(INFO) << LOG_BADGE("initHandler") << LOG_KV("method", method);
    }
    WEB3_LOG(INFO) << LOG_BADGE("initHandler") << LOG_KV("size", m_handlers.size());
}

void EndpointsMapping::addEngineHandlers()
{
    // clang-format off
    m_handlers[methodString(EthMethod::engine_exchangeCapabilities)] = &Endpoints::exchangeCapabilities;
    m_handlers[methodString(EthMethod::engine_forkchoiceUpdatedV1)] = &Endpoints::forkchoiceUpdatedV1;
    m_handlers[methodString(EthMethod::engine_forkchoiceUpdatedV2)] = &Endpoints::forkchoiceUpdatedV2;
    m_handlers[methodString(EthMethod::engine_forkchoiceUpdatedV3)] = &Endpoints::forkchoiceUpdatedV3;
    m_handlers[methodString(EthMethod::engine_forkchoiceUpdatedV4)] = &Endpoints::forkchoiceUpdatedV4;
    m_handlers[methodString(EthMethod::engine_getPayloadV1)] = &Endpoints::getPayloadV1;
    m_handlers[methodString(EthMethod::engine_getPayloadV2)] = &Endpoints::getPayloadV2;
    m_handlers[methodString(EthMethod::engine_getPayloadV3)] = &Endpoints::getPayloadV3;
    m_handlers[methodString(EthMethod::engine_getPayloadV4)] = &Endpoints::getPayloadV4;
    m_handlers[methodString(EthMethod::engine_getPayloadV5)] = &Endpoints::getPayloadV5;
    m_handlers[methodString(EthMethod::engine_getPayloadV6)] = &Endpoints::getPayloadV6;
    m_handlers[methodString(EthMethod::engine_newPayloadV1)] = &Endpoints::newPayloadV1;
    m_handlers[methodString(EthMethod::engine_newPayloadV2)] = &Endpoints::newPayloadV2;
    m_handlers[methodString(EthMethod::engine_newPayloadV3)] = &Endpoints::newPayloadV3;
    m_handlers[methodString(EthMethod::engine_newPayloadV4)] = &Endpoints::newPayloadV4;
    m_handlers[methodString(EthMethod::engine_newPayloadV5)] = &Endpoints::newPayloadV5;
    m_handlers[methodString(EthMethod::engine_getPayloadBodiesByHashV1)] = &Endpoints::getPayloadBodiesByHashV1;
    m_handlers[methodString(EthMethod::engine_getPayloadBodiesByRangeV1)] = &Endpoints::getPayloadBodiesByRangeV1;
    m_handlers[methodString(EthMethod::engine_getPayloadBodiesByHashV2)] = &Endpoints::getPayloadBodiesByHashV2;
    m_handlers[methodString(EthMethod::engine_getPayloadBodiesByRangeV2)] = &Endpoints::getPayloadBodiesByRangeV2;
    m_handlers[methodString(EthMethod::engine_getBlobsV1)] = &Endpoints::getBlobsV1;
    m_handlers[methodString(EthMethod::engine_getBlobsV2)] = &Endpoints::getBlobsV2;
    m_handlers[methodString(EthMethod::engine_getBlobsV3)] = &Endpoints::getBlobsV3;
    m_handlers[methodString(EthMethod::engine_getBlobsV4)] = &Endpoints::getBlobsV4;
    m_handlers[methodString(EthMethod::engine_getClientVersionV1)] = &Endpoints::getClientVersionV1;
    m_handlers[methodString(EthMethod::engine_exchangeClientVersionV1)] = &Endpoints::exchangeClientVersionV1;
    // clang-format on
}

void EndpointsMapping::addEthHandlers()
{
    // clang-format off
    m_handlers[methodString(EthMethod::eth_protocolVersion)] = &Endpoints::protocolVersion;
    m_handlers[methodString(EthMethod::eth_syncing)] = &Endpoints::syncing;
    m_handlers[methodString(EthMethod::eth_coinbase)] = &Endpoints::coinbase;
    m_handlers[methodString(EthMethod::eth_chainId)] = &Endpoints::chainId;
    m_handlers[methodString(EthMethod::eth_mining)] = &Endpoints::mining;
    m_handlers[methodString(EthMethod::eth_hashrate)] = &Endpoints::hashrate;
    m_handlers[methodString(EthMethod::eth_gasPrice)] = &Endpoints::gasPrice;
    m_handlers[methodString(EthMethod::eth_accounts)] = &Endpoints::accounts;
    m_handlers[methodString(EthMethod::eth_blockNumber)] = &Endpoints::blockNumber;
    m_handlers[methodString(EthMethod::eth_getBalance)] = &Endpoints::getBalance;
    m_handlers[methodString(EthMethod::eth_getStorageAt)] = &Endpoints::getStorageAt;
    m_handlers[methodString(EthMethod::eth_getTransactionCount)] = &Endpoints::getTransactionCount;
    m_handlers[methodString(EthMethod::eth_getBlockTransactionCountByHash)] = &Endpoints::getBlockTxCountByHash;
    m_handlers[methodString(EthMethod::eth_getBlockTransactionCountByNumber)] = &Endpoints::getBlockTxCountByNumber;
    m_handlers[methodString(EthMethod::eth_getUncleCountByBlockHash)] = &Endpoints::getUncleCountByBlockHash;
    m_handlers[methodString(EthMethod::eth_getUncleCountByBlockNumber)] = &Endpoints::getUncleCountByBlockNumber;
    m_handlers[methodString(EthMethod::eth_getCode)] = &Endpoints::getCode;
    m_handlers[methodString(EthMethod::eth_sign)] = &Endpoints::sign;
    m_handlers[methodString(EthMethod::eth_sendTransaction)] = &Endpoints::sendTransaction;
    m_handlers[methodString(EthMethod::eth_signTransaction)] = &Endpoints::signTransaction;
    m_handlers[methodString(EthMethod::eth_sendRawTransaction)] = &Endpoints::sendRawTransaction;
    m_handlers[methodString(EthMethod::eth_call)] = &Endpoints::call;
    m_handlers[methodString(EthMethod::eth_estimateGas)] = &Endpoints::estimateGas;
    m_handlers[methodString(EthMethod::eth_getBlockByHash)] = &Endpoints::getBlockByHash;
    m_handlers[methodString(EthMethod::eth_getBlockByNumber)] = &Endpoints::getBlockByNumber;
    m_handlers[methodString(EthMethod::eth_getTransactionByHash)] = &Endpoints::getTransactionByHash;
    m_handlers[methodString(EthMethod::eth_getTransactionByBlockHashAndIndex)] = &Endpoints::getTransactionByBlockHashAndIndex;
    m_handlers[methodString(EthMethod::eth_getTransactionByBlockNumberAndIndex)] = &Endpoints::getTransactionByBlockNumberAndIndex;
    m_handlers[methodString(EthMethod::eth_getTransactionReceipt)] = &Endpoints::getTransactionReceipt;
    m_handlers[methodString(EthMethod::eth_getUncleByBlockHashAndIndex)] = &Endpoints::getUncleByBlockHashAndIndex;
    m_handlers[methodString(EthMethod::eth_getUncleByBlockNumberAndIndex)] = &Endpoints::getUncleByBlockNumberAndIndex;
    m_handlers[methodString(EthMethod::eth_newFilter)] = &Endpoints::newFilter;
    m_handlers[methodString(EthMethod::eth_newBlockFilter)] = &Endpoints::newBlockFilter;
    m_handlers[methodString(EthMethod::eth_newPendingTransactionFilter)] = &Endpoints::newPendingTransactionFilter;
    m_handlers[methodString(EthMethod::eth_uninstallFilter)] = &Endpoints::uninstallFilter;
    m_handlers[methodString(EthMethod::eth_getFilterChanges)] = &Endpoints::getFilterChanges;
    m_handlers[methodString(EthMethod::eth_getFilterLogs)] = &Endpoints::getFilterLogs;
    m_handlers[methodString(EthMethod::eth_getLogs)] = &Endpoints::getLogs;
    m_handlers[methodString(EthMethod::eth_maxPriorityFeePerGas)] = &Endpoints::maxPriorityFeePerGas;
    // Ethereum/OP-lane methods served on BOTH the Ethereum lane (v2) and the OP lane (v3):
    // they answer MethodNotFound on the legacy FISCO lane only.
    m_handlers[methodString(EthMethod::eth_blobBaseFee)] = &Endpoints::blobBaseFee;
    m_handlers[methodString(EthMethod::eth_feeHistory)] = &Endpoints::feeHistory;
    m_handlers[methodString(EthMethod::eth_getBlockReceipts)] = &Endpoints::getBlockReceipts;
    m_handlers[methodString(EthMethod::txpool_status)] = &Endpoints::txpoolStatus;
    m_handlers[methodString(EthMethod::txpool_content)] = &Endpoints::txpoolContent;
    // Served on every lane, including the legacy FISCO one: EIP-1186 proofs are answered from
    // whatever state trie the block has, so there is no lane claim to make here.
    m_handlers[methodString(EthMethod::eth_getProof)] = &Endpoints::getProof;
    // clang-format on
}

void EndpointsMapping::addMinerHandlers()
{
    // clang-format off
    // OP Stack `miner` namespace. Registered only for a listener whose own
    // enable_miner_api key ([engine_rpc] or [web3_rpc]) is set — the flag is the
    // gate. The null-daCaps MethodNotFound below is the Ethereum-only-node fallback,
    // not the protection.
    m_handlers[methodString(EthMethod::miner_setMaxDASize)] = &Endpoints::setMaxDASize;
    // clang-format on
}

void EndpointsMapping::addNetHandlers()
{
    // clang-format off
    m_handlers[methodString(EthMethod::net_version)] = &Endpoints::version;
    m_handlers[methodString(EthMethod::net_peerCount)] = &Endpoints::peerCount;
    m_handlers[methodString(EthMethod::net_listening)] = &Endpoints::listening;
    // clang-format on
}

void EndpointsMapping::addWeb3Handlers()
{
    // clang-format off
    m_handlers[methodString(EthMethod::web3_clientVersion)] = &Endpoints::clientVersion;
    m_handlers[methodString(EthMethod::web3_sha3)] = &Endpoints::sha3;
    // clang-format on
}

void EndpointsMapping::addDebugHandlers()
{
    // clang-format off
    m_handlers[methodString(EthMethod::debug_dbGet)] = &Endpoints::dbGet;
    m_handlers[methodString(EthMethod::debug_getRawHeader)] = &Endpoints::getRawHeader;
    m_handlers[methodString(EthMethod::debug_getRawReceipts)] = &Endpoints::getRawReceipts;
    m_handlers[methodString(EthMethod::debug_getRawBlock)] = &Endpoints::getRawBlock;
    m_handlers[methodString(EthMethod::debug_getRawTransaction)] = &Endpoints::getRawTransaction;
    m_handlers[methodString(EthMethod::debug_executePayload)] = &Endpoints::executePayload;
    // clang-format on
}
}  // namespace bcos::rpc
