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
 * @file EthMethods.h
 * @author: kyonGuo
 * @date 2024/3/27
 */

#pragma once

#include <magic_enum/magic_enum.hpp>
#include <string>
namespace bcos::rpc
{
enum class EthMethod
{
    web3_clientVersion,
    web3_sha3,
    net_version,
    net_listening,
    net_peerCount,
    engine_exchangeCapabilities,
    engine_forkchoiceUpdatedV1,
    engine_forkchoiceUpdatedV2,
    engine_forkchoiceUpdatedV3,
    engine_forkchoiceUpdatedV4,
    engine_getPayloadV1,
    engine_getPayloadV2,
    engine_getPayloadV3,
    engine_getPayloadV4,
    engine_getPayloadV5,
    engine_getPayloadV6,
    engine_newPayloadV1,
    engine_newPayloadV2,
    engine_newPayloadV3,
    engine_newPayloadV4,
    engine_newPayloadV5,
    engine_getPayloadBodiesByHashV1,
    engine_getPayloadBodiesByRangeV1,
    engine_getPayloadBodiesByHashV2,
    engine_getPayloadBodiesByRangeV2,
    engine_getBlobsV1,
    engine_getBlobsV2,
    engine_getBlobsV3,
    engine_getBlobsV4,
    engine_getClientVersionV1,
    engine_exchangeClientVersionV1,
    eth_protocolVersion,
    eth_syncing,
    eth_coinbase,
    eth_chainId,
    eth_mining,
    eth_hashrate,
    eth_gasPrice,
    eth_accounts,
    eth_blockNumber,
    eth_getBalance,
    eth_getStorageAt,
    eth_getTransactionCount,
    eth_getBlockTransactionCountByHash,
    eth_getBlockTransactionCountByNumber,
    eth_getUncleCountByBlockHash,
    eth_getUncleCountByBlockNumber,
    eth_getCode,
    eth_sign,
    eth_sendTransaction,
    eth_signTransaction,
    eth_sendRawTransaction,
    eth_call,
    eth_estimateGas,
    eth_getBlockByHash,
    eth_getBlockByNumber,
    eth_getTransactionByHash,
    eth_getTransactionByBlockHashAndIndex,
    eth_getTransactionByBlockNumberAndIndex,
    eth_getTransactionReceipt,
    eth_getUncleByBlockHashAndIndex,
    eth_getUncleByBlockNumberAndIndex,
    eth_newFilter,
    eth_newBlockFilter,
    eth_newPendingTransactionFilter,
    eth_uninstallFilter,
    eth_getFilterChanges,
    eth_getFilterLogs,
    eth_getLogs,
    eth_maxPriorityFeePerGas,
    eth_blobBaseFee,
    eth_feeHistory,
    eth_getBlockReceipts,
    txpool_status,
    txpool_content,
    eth_getProof,
    miner_setMaxDASize,
    debug_dbGet,
    debug_getRawHeader,
    debug_getRawReceipts,
    debug_getRawBlock,
    debug_getRawTransaction,
    debug_executePayload,
    debug_traceTransaction
};

[[maybe_unused]] static std::string methodString(EthMethod _method)
{
    return std::string(magic_enum::enum_name(_method));
}

}  // namespace bcos::rpc
