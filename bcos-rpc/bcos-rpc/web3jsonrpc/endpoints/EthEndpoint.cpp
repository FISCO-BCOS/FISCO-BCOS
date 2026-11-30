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
 * @file EthEndpoint.cpp
 * @author: kyonGuo
 * @date 2024/3/21
 */

#include "EthEndpoint.h"
#include "bcos-framework/engine/RawTransactionDispatch.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/Features.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerTypeDef.h"
#include "bcos-framework/protocol/ReceiptBlockPosition.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-mempool/MemPoolImpl.h"
#include "bcos-protocol/TransactionStatus.h"
#include "bcos-rpc/web3jsonrpc/utils/CanonicalReads.h"
#include "bcos-rpc/web3jsonrpc/utils/FeeHistory.h"
#include "bcos-rpc/web3jsonrpc/utils/RpcChainPolicy.h"
#include <bcos-codec/abi/RevertReason.h>
#include <bcos-codec/rlp/RLPDecode.h>
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/kzg/Kzg4844.h>
#include <bcos-executor/src/Common.h>
#include <bcos-executor/src/precompiled/common/Utilities.h>  // trimHexPrefix
#include <bcos-framework/executor/PrecompiledTypeDef.h>
#include <bcos-framework/storage/LegacyStorageMethods.h>
#include <bcos-framework/storage2/Storage.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-ledger/mpt/Constants.h>
#include <bcos-ledger/mpt/MPTReadView.h>
#include <bcos-ledger/mpt/Proof.h>
#include <bcos-ledger/mpt/StorageValueCodec.h>
#include <bcos-rlp-protocol/BlockHeaderHash.h>
#include <bcos-rlp-protocol/EthPoSHeaderValidation.h>
#include <bcos-rlp-protocol/Web3BlobTxWrapper.h>
#include <bcos-rlp-protocol/Web3Transaction.h>
#include <bcos-rpc/Common.h>
#include <bcos-rpc/util.h>
#include <bcos-rpc/web3jsonrpc/model/BlockResponse.h>
#include <bcos-rpc/web3jsonrpc/model/CallRequest.h>
#include <bcos-rpc/web3jsonrpc/model/ReceiptResponse.h>
#include <bcos-rpc/web3jsonrpc/model/TransactionResponse.h>
#include <bcos-rpc/web3jsonrpc/utils/AdmissionError.h>
#include <bcos-rpc/web3jsonrpc/utils/util.h>
#include <bcos-tars-protocol/protocol/TransactionImpl.h>
#include <bcos-tx-validator/TxValidator.h>
#include <boost/algorithm/string.hpp>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/lexical_cast.hpp>
#include <boost/throw_exception.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "bcos-protocol/TransactionStatus.h"
#include <bcos-utilities/DataConvertUtility.h>

using namespace bcos;
using namespace bcos::rpc;

namespace
{
/// The message the shared block-tag resolver uses for "this node does not have that block".
/// Endpoints whose geth contract is a JSON null (eth_getBlockReceipts,
/// eth_getBlockTransactionCountBy*) match on it; everything else lets it propagate as -32602.
inline constexpr std::string_view c_blockNotFoundMessage = "Block not found";

/// Whether @p e is the shared block resolver's "well-formed identifier, no such block" refusal.
/// One predicate rather than the same message comparison copied into every endpoint that turns
/// that refusal into a JSON null, so a change of wording (or, later, a dedicated exception type)
/// is a one-line change instead of an audit. Everything else the resolver throws -- bad hex,
/// unsupported tag -- keeps propagating as the error it is.
bool isBlockNotFound(JsonRpcException const& e) noexcept
{
    return e.msg() == c_blockNotFoundMessage;
}

void requireExecutionStateBlock(
    NodeService const& nodeService, protocol::BlockNumber blockNumber, protocol::BlockNumber head)
{
    if (nodeService.executorVersion() >= ledger::ETHEREUM_EXECUTOR_VERSION && blockNumber > head)
    {
        // A well-formed height beyond the head has the same contract as an unknown hash.
        // Reject it before the ledger or scheduler can turn the missing block into an I/O error.
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, std::string(c_blockNotFoundMessage)));
    }
}

Json::Value pendingTransactionJson(protocol::Transaction const& transaction)
{
    Json::Value result(Json::objectValue);
    combineTxResponse(result, transaction, 0, 0, crypto::HashType{});
    result["blockHash"] = Json::nullValue;
    result["blockNumber"] = Json::nullValue;
    result["transactionIndex"] = Json::nullValue;
    // With no inclusion block, geth exposes the signed fee cap for dynamic-fee transactions.
    // The formatter already writes the signed gas price for legacy and access-list transactions.
    result["gasPrice"] = toQuantity(txpool::feeCapKey(transaction));
    return result;
}

/// op-geth's default `--rpc.gascap`: the gas budget an `eth_call` uses when the request omits
/// `gas`. geth / op-geth fall back to this cap (or MaxUint64/2 when the cap is disabled) and
/// never execute a call with a zero budget — a raw `gas=0` is rejected as "intrinsic gas too
/// low". The target block's own gasLimit bounds it further when it is readable and non-zero.
///
/// On the estimate path this is also the ceiling: eth_estimateGas will not report a budget this
/// node refuses to execute, so a transaction that needs more than this is answered with an
/// out-of-gas error naming the allowance rather than with a number. That makes the constant a
/// functional limit on what the method can estimate, not only a bound on how much work one
/// request may cost; geth exposes the same number as `--rpc.gascap`, and making it configurable
/// here is a follow-up, not something this PR changes silently.
constexpr uint64_t c_ethCallGasCap = 50'000'000;

/// The intrinsic-gas floor of a transaction: the Yellow Paper's G_transaction base cost (21,000),
/// paid before the EVM runs. Named because eth_estimateGas floors its search here, and an unnamed
/// literal in that expression is indistinguishable from a magic number. EIP-2028 is NOT part of
/// it: that EIP repriced calldata bytes (68 → 16 gas per non-zero byte), which is added on top of
/// G_transaction and is zero for empty calldata.
constexpr uint64_t c_intrinsicGasFloor = 21'000;

/// Above this many dry runs, eth_estimateGas reports its probe count at INFO. The dry runs are
/// the entire cost of the method, so an operator needs to be able to see a request that needed
/// many of them at the log level a production node actually runs; below the threshold the line
/// would be noise on every request.
constexpr uint32_t c_estimateGasProbeLogThreshold = 8;

/// How many 10% steps eth_estimateGas is allowed to take before it switches to bisecting.
///
/// The two ends of the interval want opposite strategies, so neither alone is right. Close to the
/// measurement -- the common case, because a shallow nested call needs only a small multiple of
/// what it consumed -- a 10% ladder lands in two or three probes, where bisecting the whole
/// interval would spend ~25. Far from it (a deep call chain, which is also the most expensive shape
/// to run), the ladder takes 77 steps. So the ladder gets a small fixed number of steps and
/// whatever is left is bisected down to the tolerance below: a request costs at most
/// 2 + this + ceil(log2(ceiling / tolerance)) probes instead of ~83, and still two when the answer
/// is just above the measurement.
constexpr uint32_t c_estimateGasLadderSteps = 8;

/// How close is close enough, for the bisection phase: it stops once the remaining interval is
/// within 1/c_estimateGasTolerance of the current upper bound, instead of narrowing to a single
/// gas.
///
/// Stopping at one gas made the phase's cost a function of the answer's *magnitude* rather than of
/// how uncertain it was. The 8 ladder steps only reach 1.1^8 = 2.14x the measurement, and past
/// that cliff every request paid a full-range bisection: measured against a 50M ceiling, a 1.15x
/// answer costs 4 probes, a 2.5x answer (an ordinary two-or-three-level nested call) cost 35, and a
/// 120x answer cost 35 too -- the same price for a 50x difference in what was uncertain. With the
/// tolerance the worst case over the whole configuration space drops from 36 to 27, 2.5x from 35 to
/// 23 and 120x from 35 to 19.
///
/// The price is the returned budget: `high` may sit up to 1/64 (1.56%) above the least budget that
/// executes. No caller needs the estimate to the gas -- it is a limit -- so paying 1.5% of headroom
/// for a quarter of the dry runs is the right side of that trade. `high` is still only ever set
/// from a probe that ran, so the answer remains a budget this node executed.
constexpr uint64_t c_estimateGasTolerance = 64;

/// The budget an omitted `gas` is given, from the target header's `gasLimit()`.
///
/// The RPC gas cap applies on both of `call()`'s arms, but they differ in exactly one way and it is
/// a decision rather than an accident: eth_estimateGas fails closed (nullopt -- the caller refuses
/// the request), because an estimate sized against a guessed ceiling is a wrong answer that a
/// wallet would submit; eth_call falls back to the cap, because refusing a call for want of a
/// default is a regression on a path that has always worked. Naming that difference in one
/// signature is the point: two look-alike `min()` expressions forty lines apart read as an
/// oversight, and the "missing" zero-guard is exactly the thing a later reader adds to a
/// fail-closed arm to make it symmetric.
///
/// `headerLimit` is only meaningful when `headerLimitFits` is true.
std::optional<uint64_t> defaultGasFromHeader(
    bool isEstimate, bool headerReadable, bool headerLimitFits, uint64_t headerLimit)
{
    if (!headerReadable || !headerLimitFits)
    {
        // Nothing usable in the header: refuse on the estimate arm, keep the cap on the call arm.
        return isEstimate ? std::nullopt : std::optional<uint64_t>(c_ethCallGasCap);
    }
    if (!isEstimate && headerLimit == 0)
    {
        // A zero header limit cannot size a dry run -- a zero budget is rejected downstream as
        // "intrinsic gas too low" -- so a plain call keeps the cap. The estimate arm deliberately
        // does not take this fallback: it lets the 0 through and the run then fails, which is the
        // fail-closed behaviour estimateGasMissingParentBlockFailsClosed pins.
        return c_ethCallGasCap;
    }
    // Capped on both arms. For the estimate arm this is load-bearing: the value becomes the budget
    // a dry run is executed with, and every retry re-enters call() through the caller-facing `gas`
    // field, which is clamped to the same cap. An uncapped ceiling let the search scan an interval
    // no probe could reach -- a 100M block limit with 60M required ran every retry at 50M and
    // answered the whole 100M.
    return std::min(c_ethCallGasCap, headerLimit);
}

/// The JSON-RPC `error` object for an eth_call / eth_estimateGas whose execution did not
/// succeed (issue #5709). Code and sentence come from the status table shared with
/// eth_sendRawTransaction (AdmissionError.cpp): a REVERT is code 3 "execution reverted", every
/// other execution fault -32000 with geth's words or the status name. viem and ethers.js key on
/// exactly these codes to recognise a revert and decode `data` — the internal TransactionStatus
/// value (16, 19, ...) with an empty message left them showing an empty error with no reason.
/// Like geth, a REVERT gets its decoded reason appended. When no reason decodes, the receipt's
/// own message is the fallback for any status (precompiled and FISCO-native reverts carry text
/// there). @p output is the raw return data, @p outputHex its 0x-prefixed form for `data`.
Json::Value callFailureError(protocol::TransactionStatus status, std::string_view receiptMessage,
    bytesConstRef output, std::string outputHex)
{
    auto const base = admissionError(status);
    auto message = base.msg();
    auto hasDecodedReason = false;
    if (status == protocol::TransactionStatus::RevertInstruction)
    {
        if (auto reason = codec::abi::decodeRevertReason(output); reason && !reason->empty())
        {
            message += ": " + *reason;
            hasDecodedReason = true;
        }
    }
    if (!hasDecodedReason && !receiptMessage.empty())
    {
        message += ": ";
        message += receiptMessage;
    }
    Json::Value error = Json::objectValue;
    error["code"] = base.code();
    error["message"] = std::move(message);
    error["data"] = std::move(outputHex);
    return error;
}

}  // namespace

task::Task<void> EthEndpoint::protocolVersion(const Json::Value&, Json::Value& response)
{
    auto const version = m_nodeService->devp2pProtocolVersion();
    if (!version)
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(MethodNotFound, "This API has not been implemented yet!"));
    }
    Json::Value result(toQuantity(*version));
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::syncing(const Json::Value&, Json::Value& response)
{
    Json::Value result;
    auto const& engine = m_nodeService->engineService();
    if (engine && *engine && isOpStackLane(co_await readExecutorVersion(*m_nodeService->ledger())))
    {
        // OP lane: op-node drives the chain through forkchoiceUpdated and the PBFT BlockSync
        // is dormant. Report local progress until the first forkchoice lands. Afterwards
        // payloads arriving between forkchoice updates do not change the syncing status.
        auto const head = engine->getHeadBlockNumber();
        if (head.has_value())
        {
            result = false;
        }
        else
        {
            auto const tip = co_await canonicalLatestNumber(*m_nodeService);
            result = Json::objectValue;
            result["startingBlock"] = "0x0";
            result["currentBlock"] = toQuantity(tip);
            result["highestBlock"] = toQuantity(tip);
        }
        buildJsonContent(result, response);
        co_return;
    }
    auto const sync = m_nodeService->sync();
    auto status = sync->getSyncStatus();
    if (!status.has_value())
    {
        result = false;
    }
    else
    {
        result = Json::objectValue;
        auto [currentBlock, highestBlock] = status.value();
        result["startingBlock"] = "0x0";
        result["currentBlock"] = toQuantity(currentBlock);
        result["highestBlock"] = toQuantity(highestBlock);
    }
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::coinbase(const Json::Value&, Json::Value& response)
{
    auto const nodeId = m_nodeService->consensus()->consensusConfig()->nodeID();
    auto const address = right160(crypto::keccak256Hash(ref(nodeId->data())));
    Json::Value result = address.hexPrefixed();
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::chainId(const Json::Value&, Json::Value& response)
{
    // Reads via LedgerConfig (not a raw SYS_CONFIG single-key read) so every lane's chain id
    // flows through one path (getLedgerConfig -> fetchAllSystemConfigs). getLedgerConfig
    // over-fetches (~5 storage reads) per call; a per-request cache is a follow-up.
    auto const ledger = m_nodeService->ledger();
    auto const ledgerConfig = co_await ledger::getLedgerConfig(*ledger);
    Json::Value result;
    if (ledgerConfig->chainId().has_value())
    {
        result = toQuantity(fromEvmC(ledgerConfig->chainId().value()));
    }
    else
    {
        result = "0x0";  // 0 for default
    }
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::mining(const Json::Value&, Json::Value& response)
{
    Json::Value result = false;
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::hashrate(const Json::Value&, Json::Value& response)
{
    Json::Value result = "0x0";
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::gasPrice(const Json::Value&, Json::Value& response)
{
    // result: gasPrice(QTY)
    auto const ledger = m_nodeService->ledger();
    if (!ledger)
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(JsonRpcError::InternalError, "Ledger not available for eth_gasPrice"));
    }
    auto const ledgerConfig = co_await ledger::getLedgerConfig(*ledger);
    Json::Value result;
    if (usesEthereumFeeSemantics(ledgerConfig->executorVersion()))
    {
        // Ethereum / OP lane: geth's eth_gasPrice = head.baseFee + suggested tip — never below
        // the base fee, never 0 (a legacy tx signed at a suggested price below the base fee is
        // silently evicted). OP floors the tip at 1e6 wei (op-geth --gpo.minsuggestedpriorityfee).
        // The head block's base fee: on the OP lane the canonical head (an unfinalized window
        // block), which the ledger config — republished on finalize — is behind.
        protocol::Block::Ptr block;
        if (auto const& reader = m_nodeService->opCanonicalReader())
        {
            auto view = co_await reader->captureHeadView();
            block = co_await blockInView(view, view.head, ledger::HEADER);
        }
        else
        {
            auto const latest = co_await canonicalLatestNumber(*m_nodeService);
            block = co_await canonicalBlockByNumber(*m_nodeService, latest, ledger::HEADER);
        }
        auto const baseFee = block ? protocol::blockBaseFee(*block->blockHeader()) : u256(0);
        auto const tip = suggestedPriorityFeeWei(ledgerConfig->executorVersion());
        result = toQuantity(baseFee + u256(tip));
    }
    else
    {
        // Legacy FISCO lane: echo the ledger tx_gas_price as before.
        auto config = co_await ledger::getSystemConfig(*ledger, ledger::SYSTEM_KEY_TX_GAS_PRICE);
        if (config.has_value())
        {
            auto [gasPrice, _] = config.value();
            result = toQuantity(std::stoull(gasPrice, nullptr, 16));
        }
        else
        {
            result = "0x0";
        }
    }
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::accounts(const Json::Value&, Json::Value& response)
{
    Json::Value result = Json::arrayValue;
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::blockNumber(const Json::Value&, Json::Value& response)
{
    // The ledger's current number, or on the OP Engine lane the tracker head (D1 §10.2).
    auto number = co_await canonicalLatestNumber(*m_nodeService);
    Json::Value result = toQuantity(number);
    buildJsonContent(result, response);
}

/// Historical state-read error code (eth_getStorageAt / getBalance / getTransactionCount /
/// getCode): a historical block whose MPT state root is not available on this node (MPT never
/// enabled, or the block predates MPT activation), or — scenario A — a dormant account absent
/// from the incomplete trie.
constexpr int32_t EthHistoricalStateUnavailable = -32004;

/// Historical MPT read context: the block's committed state root plus whether the chain's
/// storage tries are complete. getProof reads the same executor_version lane
/// (>= ETHEREUM_EXECUTOR_VERSION) to
/// distinguish "exclusion provably means zero" (scenario B, complete tries) from "cold slot
/// absent from an incomplete trie" (scenario A, mid-chain MPT activation).
struct HistoricalMptContext
{
    bcos::h256 stateRoot;
    bool fullTrie = false;
};

/// The -32004 message for a missing stateRoot. @p mptActive tells whether the block's header
/// stateRoot was ever expected to be an MPT root (mptStateRootExpectedAt): a pre-activation
/// block commits a legacy XOR root, which ALWAYS misses the /mpt/ probe — claiming "State
/// pruned" for a root the chain never had would be a misreport, so say predates-activation
/// instead. With MPT pruning configured (mptPruneWindow > 0) a post-activation root older
/// than the retention window is EXPECTED to be gone, so say so explicitly; anything else
/// stays the generic miss message. @p head is the chain head the CALLER already resolved for
/// the request (getBlockNumberAndHeadByTag) — re-reading the ledger here would add a
/// round-trip to a cold error path for a message-only decision.
std::string stateRootMissingMessage(bcos::protocol::BlockNumber blockNumber,
    bcos::protocol::BlockNumber head, std::int64_t mptPruneWindow, bool mptActive)
{
    if (!mptActive)
    {
        return "Block predates MPT activation: stateRoot is not an MPT root";
    }
    if (mptPruneWindow > 0 && blockNumber < head - mptPruneWindow)
    {
        return fmt::format("State pruned: beyond MPT retention window (N={})", mptPruneWindow);
    }
    return "Block stateRoot not in MPT node storage";
}

/// executor_version effective at @p blockNumber, degrading to 0 (consortium lane) on a read
/// failure — the same honest default as getFeature's empty-set fallback. The lane is
/// genesis-fixed (SystemConfigPrecompiled refuses governance writes crossing
/// ETHEREUM_EXECUTOR_VERSION), so any block number resolves it correctly; the per-block read
/// only defends a row a pre-3.18 binary could have written mid-chain.
bcos::task::Task<int64_t> executorVersionAt(
    bcos::ledger::LedgerInterface& ledger, bcos::protocol::BlockNumber blockNumber)
{
    try
    {
        co_return co_await ledger.fetchExecutorVersionAt(blockNumber);
    }
    catch (...)
    {
        co_return 0;
    }
}

/// Was this block's header stateRoot ever expected to be an MPT root? Scenario B (the
/// Ethereum lane, executor_version >= ETHEREUM_EXECUTOR_VERSION) builds the MPT from genesis;
/// scenario A
/// (feature_mpt_state_root) starts at the flag's activation block + 1 — the activation block
/// itself still commits a legacy XOR root (shouldBuildMPT's strictly-greater, mirrored by
/// MPTPruner's activation+1), reproduced here by querying the flag at blockNumber - 1 through
/// the same single-row SYS_CONFIG read as the fullTrie lane check below. Called ONLY on the
/// historical-read error paths to pick the -32004 wording; a fetch failure degrades to false
/// (predates-MPT wording), the honest non-pruned default.
bcos::task::Task<bool> mptStateRootExpectedAt(
    bcos::ledger::LedgerInterface& ledger, bcos::protocol::BlockNumber blockNumber)
{
    using Flag = bcos::ledger::Features::Flag;
    if (co_await executorVersionAt(ledger, blockNumber) >= bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        co_return true;
    }
    if (blockNumber <= 0)
    {
        co_return false;
    }
    co_return co_await ledger::getFeature(ledger, Flag::feature_mpt_state_root, blockNumber - 1);
}

task::Task<bool> canReadFlatStateAtHead(
    NodeService& node, protocol::BlockNumber blockNumber, h256 stateRoot)
{
    // On a Fisco block that predates MPT activation, flat state is only available at the
    // committed tip. Objects for MPT blocks retain the selected root even at the same height.
    if (node.executorVersion() >= ledger::ETHEREUM_EXECUTOR_VERSION || node.opCanonicalReader() ||
        co_await mptStateRootExpectedAt(*node.ledger(), blockNumber))
    {
        co_return false;
    }
    // A root present in MPT storage also identifies an MPT block when the activation
    // config is absent or could not be read.
    auto const mptReader = node.mptNodeReader();
    // Keep the null-reader guard separate from the awaited lookup for GCC 16.
    if (!mptReader || stateRoot == ledger::mpt::emptyRootHash())
    {
        co_return true;
    }
    auto const root = co_await storage2::readOne(*mptReader, stateRoot);
    co_return !root;
}

task::Task<void> requireFlatStateAtBlock(NodeService& node, protocol::BlockNumber blockNumber)
{
    // Fisco's committed height only moves forward. If it moved while serving an object
    // selector through the flat path, we can no longer attribute the value to that block.
    if (co_await ledger::getCurrentBlockNumber(*node.ledger()) != blockNumber)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(
            EthHistoricalStateUnavailable, "Flat state no longer available at selected block"));
    }
}

/// Resolve a block's committed MPT state root and scenario flag, applying the same checks as
/// getProof (generateProof's BlockNotCommitted): the block must exist, the node must have a
/// local MPT node reader, and — for historical tags — the state root must be present in MPT
/// node storage. `requireRootInStorage` is false only for the latest/pending tags: a
/// flat-storage chain's tip header still carries a non-empty root that is NOT an MPT root,
/// and such a request must fall back to the flat state read instead of failing, so the core
/// answers std::nullopt for a missing reader/root there and the caller decides. Historical
/// tags keep the strict contract: a committed historical root that cannot be read is a
/// -32004 — worded by stateRootMissingMessage with pruning-window awareness (#5552) — never
/// a silent serve from the latest state. The empty root is a legal "no accounts" root
/// (genesis / pre-MPT / empty blocks): the empty trie has no node rows, so it is NOT a "root
/// not committed" error — the scenario flag below still governs how absence at it reads.
/// @p block is the block's header row and @p mptReader the trie the CALLER resolved for the
/// request (EthEndpoint::stateReadContext: the ledger and the committed plane, or on the OP
/// lane an unfinalized window block and its chain view); @p head is the chain head the caller
/// resolved (getBlockNumberAndHeadByTag); @p mptPruneWindow is the node's configured
/// retention window (NodeService::mptPruneWindow, <=0 disables pruning) — head and window
/// feed the -32004 wording only. @p ledger serves the SYS_CONFIG lane reads, which are
/// genesis-fixed and so valid for any height.
task::Task<std::optional<HistoricalMptContext>> tryResolveMptContext(
    bcos::ledger::LedgerInterface& ledger, bcos::protocol::Block::Ptr const& block,
    bcos::protocol::BlockNumber blockNumber, bcos::protocol::BlockNumber head,
    std::shared_ptr<rpc::NodeService::MPTNodeReader> const& mptReader, bool requireRootInStorage,
    std::int64_t mptPruneWindow)
{
    if (!block || !block->blockHeader()) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Block not found"));
    }
    auto const stateRoot = block->blockHeader()->stateRoot();
    if (!mptReader) [[unlikely]]
    {
        if (requireRootInStorage) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InternalError, "MPT not enabled on this node"));
        }
        co_return std::nullopt;
    }
    // An empty state root (block 0 / empty blocks / pre-MPT blocks) is a
    // legal "no accounts" root, not a missing node row — skip the root-presence check and let
    // MPTReadView (which handles emptyRootHash as "no accounts") plus the scenario flag decide
    // how absence reads: scenario B -> zero; scenario A -> honest dormant-account error.
    if (stateRoot != bcos::ledger::mpt::emptyRootHash()) [[likely]]
    {
        if (!co_await bcos::storage2::readOne(*mptReader, stateRoot)) [[unlikely]]
        {
            if (!requireRootInStorage)
            {
                // The tip header's root is not an MPT root (flat-storage chain): the
                // caller falls back to the flat state read.
                co_return std::nullopt;
            }
            // Error path only: read whether MPT was this block's root scheme before choosing
            // the wording — a pre-activation block's legacy XOR root ALWAYS misses this
            // probe, and "State pruned" would claim pruned a root the chain never had.
            auto const mptActive = co_await mptStateRootExpectedAt(ledger, blockNumber);
            BOOST_THROW_EXCEPTION(JsonRpcException(EthHistoricalStateUnavailable,
                stateRootMissingMessage(blockNumber, head, mptPruneWindow, mptActive)));
        }
    }
    // The chain's lane decides how absence at this root is read (getProof's fullTrie).
    // Single-row read (executor_version SYS_CONFIG entry): one row instead of
    // fetchAllFeatures' ~60-key scan; degrades to false (scenario A) on read failure, the
    // same honest default as getFeatures' empty-set fallback.
    auto const fullTrie =
        co_await executorVersionAt(ledger, blockNumber) >= bcos::ledger::ETHEREUM_EXECUTOR_VERSION;
    co_return HistoricalMptContext{stateRoot, fullTrie};
}

/// Historical-tag entry: strict — a missing reader or a root absent from MPT node storage
/// throws (see tryResolveMptContext).
bcos::task::Task<HistoricalMptContext> resolveHistoricalMptContext(
    bcos::ledger::LedgerInterface& ledger, bcos::protocol::Block::Ptr const& block,
    bcos::protocol::BlockNumber blockNumber, bcos::protocol::BlockNumber head,
    std::shared_ptr<rpc::NodeService::MPTNodeReader> const& mptReader, std::int64_t mptPruneWindow)
{
    auto const ctx = co_await tryResolveMptContext(ledger, block, blockNumber, head, mptReader,
        /*requireRootInStorage=*/true, mptPruneWindow);
    co_return *ctx;
}

/// latest/pending entry: lenient — a missing reader or a tip root absent from MPT node
/// storage yields std::nullopt so the caller serves the request from the flat state instead
/// of failing the tag every client sends by default.
task::Task<std::optional<HistoricalMptContext>> tryResolveLatestMptContext(
    bcos::ledger::LedgerInterface& ledger, bcos::protocol::Block::Ptr const& block,
    bcos::protocol::BlockNumber blockNumber, bcos::protocol::BlockNumber head,
    std::shared_ptr<rpc::NodeService::MPTNodeReader> const& mptReader, std::int64_t mptPruneWindow)
{
    co_return co_await tryResolveMptContext(ledger, block, blockNumber, head, mptReader,
        /*requireRootInStorage=*/false, mptPruneWindow);
}

/// Run a historical MPT walk (@p walk), mapping a missing INTERNAL node to the same -32004 the
/// root-presence probe answers with: resolveHistoricalMptContext checks only the root row, and
/// on the pruning window boundary an internal node can be gone while the root still resolves —
/// the trie walk then throws MPTInvariantViolation (Proof.h / Trie.h), which would otherwise
/// surface as a generic internal error. Only the historical read paths below use this: an
/// MPTInvariantViolation on a write/execution path is a genuine storage inconsistency and must
/// keep surfacing as-is.
template <typename T>
task::Task<T> mapPrunedMptWalk(task::Task<T> walk, bcos::protocol::BlockNumber blockNumber,
    bcos::protocol::BlockNumber head, std::int64_t mptPruneWindow)
{
    try
    {
        co_return co_await std::move(walk);
    }
    catch (bcos::ledger::mpt::MPTInvariantViolation const&)
    {
        // mptActive is certainly true here: a mid-walk invariant violation means the walk's
        // NON-EMPTY root row WAS read from MPT node storage (an empty root walks nothing),
        // so the block's root provably was a committed MPT root.
        BOOST_THROW_EXCEPTION(JsonRpcException(EthHistoricalStateUnavailable,
            stateRootMissingMessage(blockNumber, head, mptPruneWindow, /*mptActive=*/true)));
    }
}

task::Task<void> EthEndpoint::getBalance(const Json::Value& request, Json::Value& response)
{
    // params: address(DATA), block selector (QTY|TAG|HASH|OBJECT)
    // result: balance(QTY)
    auto address = toView(request[0U]);
    if (address.starts_with("0x") || address.starts_with("0X"))
    {
        address.remove_prefix(2);
    }
    std::string addressStr(address);
    boost::algorithm::to_lower(addressStr);
    auto const& selector = request[1U];
    auto const [blockNumber, head, context] = co_await selectStateBlock(selector);
    auto const isLatest =
        head == blockNumber &&
        (!selector.isObject() || co_await canReadFlatStateAtHead(*m_nodeService, blockNumber,
                                     context.block->blockHeader()->stateRoot()));
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << "eth_getBalance" << LOG_KV("address", address)
                        << LOG_KV("blockTag", printJson(selector))
                        << LOG_KV("blockNumber", blockNumber) << LOG_KV("isLatest", isLatest);
    }
    auto const ledger = m_nodeService->ledger();
    u256 balance = 0;
    auto const& [block, mptReader, _] = context;
    if (isLatest)
    {
        // OP / scenario-B chains commit account state in MPT only; the flat ACCOUNT_BALANCE
        // row is absent, so "latest" reads the tip block's committed state root when it IS an
        // MPT root. A flat-storage chain's tip root is not (its state lives in the flat
        // rows), so tryResolveLatestMptContext answers nullopt there and the flat read below
        // serves the request.
        if (!selector.isObject() && mptReader)
        {
            auto const ctx = co_await tryResolveLatestMptContext(
                *ledger, block, blockNumber, head, mptReader, m_nodeService->mptPruneWindow());
            if (ctx && ctx->fullTrie)
            {
                bcos::ledger::mpt::MPTReadView view{*mptReader, ctx->stateRoot};
                auto const account = co_await view.readAccount(
                    bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight});
                if (account)
                {
                    balance = account->balance;
                }
                Json::Value result = toQuantity(std::move(balance));
                buildJsonContent(result, response);
                co_return;
            }
        }
        if (auto const entry =
                co_await latestAccountField(context, addressStr, bcos::executor::ACCOUNT_BALANCE);
            entry.has_value())
        {
            auto const balanceStr = std::string(entry.value().get());
            balance = u256(balanceStr);
        }
        else
        {
            WEB3_LOG(TRACE) << LOG_DESC("getBalance failed, return 0 by defualt")
                            << LOG_KV("address", address);
        }
        if (selector.isObject())
        {
            co_await requireFlatStateAtBlock(*m_nodeService, blockNumber);
        }
    }
    else
    {
        // Historical state: the account's balance from the block's committed MPT root.
        // Absence semantics are scenario-driven, same rule as getProof: scenario B (complete
        // tries) reads a missing account as zero; scenario A cannot distinguish a dormant
        // account from a non-existent one, so it errors explicitly.
        auto const ctx = co_await resolveHistoricalMptContext(
            *ledger, block, blockNumber, head, mptReader, m_nodeService->mptPruneWindow());
        bcos::ledger::mpt::MPTReadView view{*mptReader, ctx.stateRoot};
        auto const account = co_await mapPrunedMptWalk(
            view.readAccount(
                bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight}),
            blockNumber, head, m_nodeService->mptPruneWindow());
        if (account)
        {
            balance = account->balance;
        }
        else if (!ctx.fullTrie) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(
                EthHistoricalStateUnavailable, "Account not in trie (dormant in scenario A)"));
        }
    }
    Json::Value result = toQuantity(std::move(balance));
    buildJsonContent(result, response);
}
/// Render a stored slot value (raw big-endian bytes in the account table) as the spec's
/// fixed-width 32-byte DATA: left-padded with zeros to a full word, exactly like geth's
/// common.BytesToHash(value).Hex(). Storage rows carry the 32-byte value in practice
/// (EVMAccount::setStorage), but this keeps the RPC output deterministic at 32 bytes even
/// if a row was written narrower. A value wider than 32 bytes is corrupt; the low 32 bytes
/// (the numeric value) are kept, never a wider-than-spec output.
static std::string storageValueToData(std::string_view value)
{
    bcos::bytes word(32, 0);
    auto const copyLen = (std::min)(value.size(), word.size());
    std::copy_n(value.data(), copyLen, word.end() - static_cast<std::ptrdiff_t>(copyLen));
    return toHex(word, "0x");
}

task::Task<void> EthEndpoint::getStorageAt(const Json::Value& request, Json::Value& response)
{
    // params: address(DATA), position(QTY), block selector (QTY|TAG|HASH|OBJECT)
    // result: value(DATA)
    auto address = toView(request[0U]);
    if (address.starts_with("0x") || address.starts_with("0X"))
    {
        address.remove_prefix(2);
    }
    std::string addressStr(address);
    boost::algorithm::to_lower(addressStr);
    auto position = toView(request[1u]);
    std::string positionStr = std::string(
        (position.starts_with("0x") || position.starts_with("0X")) ? position.substr(2) : position);
    if (position.size() % 2 != 0)
    {
        positionStr.insert(0, "0");
    }
    // A QUANTITY position is at most 256 bits (32 bytes = 64 hex digits); anything wider is
    // an invalid param per the spec. Note the std::string FixedBytes overload silently
    // truncates wider input via fromHex, so reject explicitly before decoding.
    FixedBytes<32> positionBytes;
    try
    {
        if (positionStr.size() > 64) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid storage position"));
        }
        positionBytes = FixedBytes<32>(positionStr, FixedBytes<32>::FromHex);
    }
    catch (...)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid storage position"));
    }

    auto const& selector = request[2U];
    std::optional<HeadReadView> legacyLatest;
    auto const [blockNumber, head, context] = co_await selectStateBlock(selector, &legacyLatest);
    auto const isLatest =
        head == blockNumber &&
        (!selector.isObject() || co_await canReadFlatStateAtHead(*m_nodeService, blockNumber,
                                     context.block->blockHeader()->stateRoot()));
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << "eth_getStorageAt" << LOG_KV("address", address)
                        << LOG_KV("pos", positionStr) << LOG_KV("blockTag", printJson(selector))
                        << LOG_KV("blockNumber", blockNumber) << LOG_KV("isLatest", isLatest);
    }
    auto const ledger = m_nodeService->ledger();

    // The empty-slot value: a 32-byte zero, matching the flat read's padded rendering.
    constexpr const char* c_emptyStorageValue =
        "0x0000000000000000000000000000000000000000000000000000000000000000";

    if (isLatest)
    {
        // One lane rule governs a lane end to end: the genesis alloc import, the executor,
        // and this flat reader all derive the account table name through
        // ledger::account::ethLaneAccountTableName on the Ethereum lane
        // (executor_version >= ETHEREUM_EXECUTOR_VERSION) —
        // on an Ethereum-compatible chain the 8 system-tx addresses are ordinary accounts
        // living under /apps/ — and through ledger::account::accountTableName otherwise
        // (only the v1 lane keeps the /sys/ routing). The lane is genesis-fixed, so the
        // boot-time executorVersion is authoritative; the historical path below reads the
        // MPT, not the flat KV, and resolves the lane per block instead.
        auto const contractTableName =
            m_nodeService->executorVersion() >= bcos::ledger::ETHEREUM_EXECUTOR_VERSION ?
                ledger::account::ethLaneAccountTableName(
                    bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight}) :
                ledger::account::accountTableName(addressStr);
        // Latest state: fork a fresh view of GlobalStateStorage's COMMITTED plane and read
        // the flat KV — a consistent point-in-time snapshot of the last committed block
        // (cache -> committed backend, no in-flight pending layers). NOTE this is the FLAT
        // read; getBalance / getTransactionCount branch first: on an MPT-committed chain
        // (OP / scenario-B) they read the tip block's committed state root through the MPT
        // reader and never touch this plane — the flat rows are the fallback there, and
        // getCode has its own path. "latest" means the last committed block, per Ethereum
        // semantics, on all of them. Operators who want the pending window (in-flight
        // executed, not yet committed layers) visible can wire a provider that forks
        // GlobalStateStorage::fork() instead — the default wiring (AirNodeInitializer) is
        // committed-only. The provider is unset on nodes with no local state storage
        // (tars-built NodeService); those fall back to the ledger, which serves the same
        // committed plane. On the OP Engine lane latestStateStorage is the head chain's view.
        auto const stateStorage =
            legacyLatest ? legacyLatest->window->takeStateStorage() : co_await latestStateStorage();
        std::optional<storage::Entry> entry;
        if (stateStorage)
        {
            entry = co_await bcos::storage2::readOne(*stateStorage,
                executor_v1::StateKey{contractTableName, positionBytes.toRawString()});
        }
        else
        {
            entry =
                co_await ledger::getStorageAt(*ledger, addressStr, positionBytes.toRawString(), 0);
        }
        if (selector.isObject())
        {
            co_await requireFlatStateAtBlock(*m_nodeService, blockNumber);
        }
        Json::Value result = entry ? storageValueToData(entry->get()) : c_emptyStorageValue;
        buildJsonContent(result, response);
        co_return;
    }

    // Historical state: served from the MPT at the block's committed state root (same checks
    // as getProof / getBalance / getTransactionCount / getCode).
    auto const& [block, mptReader, _] = context;
    auto const ctx = co_await resolveHistoricalMptContext(
        *ledger, block, blockNumber, head, mptReader, m_nodeService->mptPruneWindow());

    // Query the slot through the MPT at that root: account leaf -> storageRoot -> slot leaf
    // (slotKeyHash(slot)). Absence semantics are scenario-driven, exactly like getProof:
    // - scenario B (ctx.fullTrie): the trie is complete, so absent account / empty storage
    // trie / absent slot all read zero — Ethereum semantics at a committed root;
    // - scenario A (mid-chain activation): a dormant account absent from the trie is
    // indistinguishable from a non-existent one → explicit error; a slot absent from the
    // (incomplete) storage trie — whether the account has no storage in the trie yet
    // (storageRoot == emptyRootHash(), first touch wrote only nonce/balance/code) or the
    // storage trie has no leaf for this slot — → fall back to the flat KV. The flat value
    // is authoritative when the slot was never written after activation; if it was written
    // *after* the requested block the fallback returns that later value, since
    // ledger::getStorageAt ignores blockNumber today (the same limitation as getProof's
    // SlotNotInMPT fallback). Still strictly better than reporting zero.
    std::optional<std::string> flatFallback;  // scenario-A dormant-slot fallback rendering
    bcos::u256 value = 0;
    {
        bcos::ledger::mpt::MPTReadView view{*mptReader, ctx.stateRoot};
        auto const account = co_await mapPrunedMptWalk(
            view.readAccount(
                bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight}),
            blockNumber, head, m_nodeService->mptPruneWindow());
        if (!account)
        {
            if (!ctx.fullTrie) [[unlikely]]
            {
                BOOST_THROW_EXCEPTION(JsonRpcException(
                    EthHistoricalStateUnavailable, "Account not in trie (dormant in scenario A)"));
            }
        }
        else
        {
            // The slot may be absent two ways: the account has no storage in the trie yet
            // (storageRoot == emptyRootHash — first touch wrote only nonce/balance/code,
            // MPTBuilder.h:307-310), or the storage trie has no leaf for this slot. Both mean
            // "unknown at this root", not "zero", on a scenario-A chain — so the flat fallback
            // below covers both.
            bool slotInTrie = false;
            if (account->storageRoot != bcos::ledger::mpt::emptyRootHash())
            {
                bcos::ledger::mpt::Trie trie{*mptReader, account->storageRoot};
                if (auto const slot = co_await mapPrunedMptWalk(
                        trie.get(bcos::ledger::mpt::slotKeyHash(positionBytes)), blockNumber, head,
                        m_nodeService->mptPruneWindow()))
                {
                    value = bcos::ledger::mpt::decodeStorageValue(bcos::ref(*slot));
                    slotInTrie = true;
                }
            }
            if (!slotInTrie && !ctx.fullTrie) [[unlikely]]
            {
                if (selector.isObject())
                {
                    // A flat read can return a later slot value than the selected block.
                    BOOST_THROW_EXCEPTION(JsonRpcException(
                        EthHistoricalStateUnavailable, "Slot not in trie (dormant in scenario A)"));
                }
                if (auto const flat = co_await ledger::getStorageAt(
                        *ledger, addressStr, positionBytes.toRawString(), blockNumber);
                    flat.has_value())
                {
                    flatFallback = storageValueToData(flat.value().get());
                }
            }
        }
    }
    // Render like the flat path: a fixed-width 32-byte hex value.
    Json::Value result;
    if (flatFallback)
    {
        result = *flatFallback;
    }
    else
    {
        result = toHex(bcos::h256{value}.ref(), "0x");
    }
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getTransactionCount(const Json::Value& request, Json::Value& response)
{
    // params: address(DATA), block selector (QTY|TAG|HASH|OBJECT)
    // result: nonce(QTY)
    auto address = toView(request[0u]);
    if (address.starts_with("0x") || address.starts_with("0X"))
    {
        address.remove_prefix(2);
    }
    std::string addressStr(address);
    boost::algorithm::to_lower(addressStr);
    auto const& selector = request[1U];
    auto const blockTag = toView(selector);
    std::optional<HeadReadView> legacyLatest;
    auto [blockNumber, head, context] = co_await selectStateBlock(selector, &legacyLatest);
    auto const isLatest =
        head == blockNumber &&
        (!selector.isObject() || co_await canReadFlatStateAtHead(*m_nodeService, blockNumber,
                                     context.block->blockHeader()->stateRoot()));
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << "eth_getTransactionCount" << LOG_KV("address", address)
                        << LOG_KV("blockTag", printJson(selector))
                        << LOG_KV("blockNumber", blockNumber) << LOG_KV("isLatest", isLatest);
    }
    auto const opPending = blockTag == PendingBlock && m_nodeService->opCanonicalReader();
    if (blockTag == PendingBlock && !opPending)
    {
        // try to fetch in txpool first
        auto const txpool = m_nodeService->txpool();
        if (auto const nonce = co_await txpool->getWeb3PendingNonce(address))
        {
            WEB3_LOG(TRACE) << "eth_getTransactionCount pending tx from txpool"
                            << LOG_KV("address", address) << LOG_KV("blockTag", blockTag)
                            << LOG_KV("nonce", nonce.value());
            Json::Value result = toQuantity(nonce.value());
            buildJsonContent(result, response);
            co_return;
        }
    }

    auto const ledger = m_nodeService->ledger();
    u256 nonce = 0;
    if (isLatest && !selector.isObject())
    {
        context = co_await stateReadContext(blockNumber, &legacyLatest);
    }
    auto const& [block, mptReader, _] = context;
    if (isLatest)
    {
        // Same latest semantics as getBalance: an MPT-committed tip is read through its
        // root; a flat-storage tip root answers nullopt and the flat NONCE row below
        // serves the request.
        auto const ctx = !selector.isObject() && mptReader ?
                             co_await tryResolveLatestMptContext(*ledger, block, blockNumber, head,
                                 mptReader, m_nodeService->mptPruneWindow()) :
                             std::nullopt;
        if (ctx && ctx->fullTrie)
        {
            bcos::ledger::mpt::MPTReadView view{*mptReader, ctx->stateRoot};
            auto const account = co_await view.readAccount(
                bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight});
            if (account)
            {
                nonce = account->nonce;
            }
        }
        else if (auto const entry = co_await latestAccountField(
                     context, addressStr, bcos::ledger::ACCOUNT_TABLE_FIELDS::NONCE))
        {
            nonce = u256(entry.value().get());
        }
        if (selector.isObject())
        {
            co_await requireFlatStateAtBlock(*m_nodeService, blockNumber);
        }
    }
    else
    {
        // Historical state: the account's nonce from the block's committed MPT root.
        // Scenario-driven absence semantics, same rule as getBalance / getProof: scenario B
        // reads a missing account as zero; scenario A errors for a dormant account.
        auto const ctx = co_await resolveHistoricalMptContext(
            *ledger, block, blockNumber, head, mptReader, m_nodeService->mptPruneWindow());
        bcos::ledger::mpt::MPTReadView view{*mptReader, ctx.stateRoot};
        auto const account = co_await mapPrunedMptWalk(
            view.readAccount(
                bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight}),
            blockNumber, head, m_nodeService->mptPruneWindow());
        if (account)
        {
            nonce = account->nonce;
        }
        else if (!ctx.fullTrie) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(
                EthHistoricalStateUnavailable, "Account not in trie (dormant in scenario A)"));
        }
    }
    if (auto* pool = m_nodeService->memPool(); opPending && pool)
    {
        auto const sender =
            bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight};
        nonce = pool->pendingNonce(sender.toRawString(), nonce);
    }
    Json::Value result = toQuantity(nonce);
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getBlockTxCountByHash(
    const Json::Value& request, Json::Value& response)
{
    // params: blockHash(DATA)
    // result: transactionCount(QTY); null for a block this node does not have (geth), matching
    // the number/tag sibling.
    auto const hashStr = toView(request[0U]);
    if (hashStr.size() != 66 || !hashStr.starts_with("0x") ||
        !bcos::isHexString(std::string(hashStr)))
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid block hash"));
    }
    auto const hash = crypto::HashType(hashStr, crypto::HashType::FromHex);
    Json::Value result = Json::nullValue;
    try
    {
        if (auto const block =
                co_await canonicalBlockByHash(*m_nodeService, hash, ledger::TRANSACTIONS_HASH))
        {
            result = toQuantity(block->transactionsHashSize());
        }
    }
    catch (bcos::Error const& e)
    {
        if (e.errorCode() != ledger::LedgerError::GetStorageError ||
            boost::get_error_info<bcos::Error::STDError>(e) != nullptr)
        {
            throw;
        }
    }
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getBlockTxCountByNumber(
    const Json::Value& request, Json::Value& response)
{
    // params: blockNumber(QTY|TAG)
    // result: transactionCount(QTY); null for a block this node does not have (geth).
    // Resolve the tag through the shared resolver (like eth_getBlockByNumber) so "latest" /
    // "safe" / "finalized" work and an invalid tag surfaces as JSON null rather than a -32603
    // internal error from a bare fromQuantity(std::invalid_argument).
    auto const blockTag = toView(request[0U]);
    Json::Value result = Json::nullValue;
    try
    {
        std::optional<HeadReadView> selected;
        auto [number, head] = co_await getBlockNumberAndHeadByTag(blockTag, &selected);
        if (number >= 0 && number <= head)
        {
            auto const block =
                selected ? co_await blockInView(*selected, number, ledger::TRANSACTIONS_HASH) :
                           co_await canonicalBlockByNumber(
                               *m_nodeService, number, ledger::TRANSACTIONS_HASH);
            if (block)
            {
                result = toQuantity(block->transactionsHashSize());
            }
        }
    }
    catch (JsonRpcException const& e)
    {
        // "66 characters but not hexadecimal" is client input, not a missing block: the siblings
        // (eth_getBalance, eth_getTransactionCount, ...) answer -32602 for it and geth answers
        // invalid argument. Only "this node does not have that block" is a null result here.
        if (!isBlockNotFound(e))
        {
            throw;
        }
    }
    catch (std::exception const& e)
    {
        WEB3_LOG(DEBUG) << "getBlockTxCountByNumber failed: " << boost::diagnostic_information(e);
        result = Json::nullValue;
    }
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::getUncleCountByBlockHash(const Json::Value&, Json::Value& response)
{
    Json::Value result = "0x0";
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::getUncleCountByBlockNumber(const Json::Value&, Json::Value& response)
{
    Json::Value result = "0x0";
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::getCode(const Json::Value& request, Json::Value& response)
{
    // params: address(DATA), block selector (QTY|TAG|HASH|OBJECT)
    // result: code(DATA)
    auto address = toView(request[0U]);
    if (address.starts_with("0x") || address.starts_with("0X"))
    {
        address.remove_prefix(2);
    }
    std::string addressStr(address);
    boost::algorithm::to_lower(addressStr);
    auto const& selector = request[1U];
    std::optional<HeadReadView> legacyLatest;
    auto const [blockNumber, head, context] = co_await selectStateBlock(selector, &legacyLatest);
    auto const isLatest =
        head == blockNumber &&
        (!selector.isObject() || co_await canReadFlatStateAtHead(*m_nodeService, blockNumber,
                                     context.block->blockHeader()->stateRoot()));
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << "eth_getCode" << LOG_KV("address", address)
                        << LOG_KV("blockTag", printJson(selector))
                        << LOG_KV("blockNumber", blockNumber) << LOG_KV("isLatest", isLatest);
    }

    bcos::bytes code;
    if (legacyLatest)
    {
        auto decoded =
            address.size() == 2 * bcos::Address::SIZE ? bcos::safeFromHex(address) : std::nullopt;
        if (!decoded || decoded->size() != bcos::Address::SIZE)
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid address"));
        }
        auto state = legacyLatest->window->takeStateStorage();
        if (state)
        {
            ledger::account::EVMAccount account(*state, ledger::account::FromTableName{},
                ledger::account::ethLaneAccountTableName(bcos::Address{*decoded}));
            if (auto entry = co_await account.code())
            {
                auto const value = entry->get();
                code.assign(value.begin(), value.end());
            }
        }
    }
    else if (isLatest)
    {
        auto const scheduler = m_nodeService->scheduler();
        struct Awaitable
        {
            bcos::scheduler::SchedulerInterface::Ptr m_scheduler;
            std::string& m_address;
            bcos::bytes& m_code;
            Error::Ptr m_error = nullptr;
            constexpr static bool await_ready() noexcept { return false; }
            void await_suspend(std::coroutine_handle<> handle) noexcept
            {
                m_scheduler->getCode(m_address, [this, handle](auto&& error, auto&& code) {
                    if (error)
                    {
                        m_error = std::move(error);
                    }
                    else
                    {
                        m_code = std::move(code);
                    }
                    handle.resume();
                });
            }
            void await_resume()
            {
                if (m_error)
                {
                    BOOST_THROW_EXCEPTION(*m_error);
                }
            }
        };
        // Note: Awaitable must be declared as a local variable,
        // and then co_await the local variable,
        // otherwise the object managed by the Awaitable variable will become invalid.
        Awaitable awaitable{
            .m_scheduler = scheduler,
            .m_address = addressStr,
            .m_code = code,
        };
        co_await awaitable;
        if (selector.isObject())
        {
            co_await requireFlatStateAtBlock(*m_nodeService, blockNumber);
        }
    }
    else
    {
        // The historical account's codeHash identifies immutable bytes in s_code_binary.
        // Eth rollback can remove rows written only on the old branch. OP reads the trie
        // and code row from the same captured view.
        auto const ledger = m_nodeService->ledger();
        auto const& [block, mptReader, stateStorage] = context;
        auto const ctx = co_await resolveHistoricalMptContext(
            *ledger, block, blockNumber, head, mptReader, m_nodeService->mptPruneWindow());
        bcos::ledger::mpt::MPTReadView view{*mptReader, ctx.stateRoot};
        auto const account = co_await mapPrunedMptWalk(
            view.readAccount(
                bcos::Address{addressStr, bcos::Address::FromHex, bcos::Address::AlignRight}),
            blockNumber, head, m_nodeService->mptPruneWindow());
        if (account)
        {
            if (account->codeHash != bcos::ledger::mpt::emptyCodeHash())
            {
                std::optional<bcos::bytes> codeBytes;
                if (stateStorage)
                {
                    std::string const codeHashStr = account->codeHash.toRawString();
                    if (auto const entry = co_await bcos::storage2::readOne(*stateStorage,
                            executor_v1::StateKey{bcos::ledger::SYS_CODE_BINARY, codeHashStr}))
                    {
                        auto const value = entry->get();
                        codeBytes.emplace(value.begin(), value.end());
                    }
                }
                else
                {
                    auto const stateStorage = ledger->getStateStorage();
                    codeBytes = co_await readCodeByHash(*stateStorage, account->codeHash);
                }
                if (codeBytes && (!selector.isObject() || !codeBytes->empty()))
                {
                    code = std::move(*codeBytes);
                }
                else if (selector.isObject())
                {
                    // The selected account commits to nonempty code. A missing or empty
                    // content row cannot supply those bytes, for example after Eth rollback.
                    BOOST_THROW_EXCEPTION(JsonRpcException(
                        EthHistoricalStateUnavailable, "Code not available at selected block"));
                }
            }
        }
        else if (!ctx.fullTrie) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(
                EthHistoricalStateUnavailable, "Account not in trie (dormant in scenario A)"));
        }
    }
    Json::Value result = toHexStringWithPrefix(code);
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::sign(const Json::Value&, Json::Value& response)
{
    // params: address(DATA), message(DATA)
    // result: signature(DATA)
    Json::Value result = "0x00";
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::signTransaction(const Json::Value&, Json::Value& response)
{
    // params: transaction(TX), address(DATA)
    // result: signedTransaction(DATA)
    Json::Value result = "0x00";
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::sendTransaction(const Json::Value&, Json::Value& response)
{
    // params: transaction(TX)
    // result: transactionHash(DATA)
    Json::Value result = "0x0000000000000000000000000000000000000000000000000000000000000000";
    buildJsonContent(result, response);
    co_return;
}

task::Task<void> EthEndpoint::sendRawTransaction(const Json::Value& request, Json::Value& response)
{
    // params: signedTransaction(DATA)
    // result: transactionHash(DATA)
    auto rawTx = toView(request[0U]);
    auto rawTxBytes = fromHexWithPrefix(rawTx);
    auto bytesRef = bcos::ref(rawTxBytes);
    // Reject blob txs at the RPC gate on every lane but the pure-Ethereum executor
    // (executor_version==2); deposits (0x7e) enter only via Engine API. Both answer as the
    // type refusal verify() would give (AdmissionError.h), with the type named. The gate keys
    // on executor_version, not on EL mode: an executor_version==2 chain sealed by consensus
    // (single-node EEST replay, for one) admits blobs without being an EL. verify() does the
    // full validation downstream.
    switch (engine::dispatchRawTransaction(bytesRef))
    {
    case engine::RawTransactionKind::Blob:
        if (!admitsBlobTransactions(m_nodeService->executorVersion()))
        {
            BOOST_THROW_EXCEPTION(
                admissionError(protocol::TransactionStatus::BlobTxNotAllowed, "blob"));
        }
        break;
    case engine::RawTransactionKind::Deposit:
        BOOST_THROW_EXCEPTION(admissionError(
            protocol::TransactionStatus::TxTypeNotSupported, "deposit, Engine API only"));
    default:
        break;
    }
    Web3Transaction web3Tx;
    // EIP-4844: a blob transaction reaches the EL through its network wrapper
    // (0x03 || rlp([tx_body, blobs, commitments, proofs])) — the stripped form carries no
    // blob bodies and could never be assembled into a blobsBundle. The sidecar is
    // KZG-checked here (versioned hashes match the commitments, proofs verify) and
    // registered with the pool atomically at admission below.
    std::optional<engine::BlobTxSidecar> blobSidecar;
    // The sidecar decode keys on the SAME predicate as the admission gate above
    // (admitsBlobTransactions == executor_version 2), not on ethereumELMode: a
    // executor_version==2 chain sealed by the built-in single-node consensus admits blob
    // transactions without being an EL self-sync node, so the wrapper must be decoded here
    // for it too. The EL-mode-only concerns (devp2p sidecar gossip) live elsewhere.
    if (admitsBlobTransactions(m_nodeService->executorVersion()) &&
        engine::dispatchRawTransaction(bytesRef) == engine::RawTransactionKind::Blob)
    {
        if (!isBlobTxNetworkWrapper(bcos::bytesConstRef(rawTxBytes.data(), rawTxBytes.size())))
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams,
                "blob transaction must be submitted in the EIP-4844 network wrapper form"));
        }
        try
        {
            decodeBlobTxNetworkWrapper(bcos::bytesConstRef(rawTxBytes.data(), rawTxBytes.size()),
                web3Tx, blobSidecar.emplace());
        }
        catch (codec::rlp::RlpDecodeException const& e)
        {
            BOOST_THROW_EXCEPTION(
                JsonRpcException(InvalidParams, std::string("RLP decode failed: ") + e.what()));
        }
        for (std::size_t i = 0; i < blobSidecar->commitments.size(); ++i)
        {
            if (crypto::kzg::versionedHashFromCommitment(bcos::ref(blobSidecar->commitments[i])) !=
                web3Tx.blobVersionedHashes[i])
            {
                BOOST_THROW_EXCEPTION(admissionError(protocol::TransactionStatus::Malformed,
                    "blob sidecar commitment does not match its versioned hash"));
            }
        }
        // Cheap bound before the expensive KZG batch verify: the pool refuses a
        // transaction outside [1, maxBlobsPerTransaction] blobs at admission
        // (MemPoolImpl::insertLocked), so a wrapper that can never be admitted is
        // rejected here without spending proof verifications on it. Same verdict the
        // pool's gate maps to.
        if (auto const* memPool = m_nodeService->memPool(); memPool != nullptr)
        {
            auto const blobCount = web3Tx.blobVersionedHashes.size();
            auto const maxBlobs = memPool->maxBlobsPerTransaction();
            if (blobCount == 0 || blobCount > maxBlobs) [[unlikely]]
            {
                BOOST_THROW_EXCEPTION(admissionError(protocol::TransactionStatus::Malformed,
                    fmt::format("blob transaction carries {} blobs, outside [1, {}]", blobCount,
                        maxBlobs)));
            }
        }
        if (!crypto::kzg::verifyBlobKzgProofBatch(
                blobSidecar->blobs, blobSidecar->commitments, blobSidecar->proofs))
        {
            BOOST_THROW_EXCEPTION(admissionError(
                protocol::TransactionStatus::Malformed, "blob sidecar KZG proof invalid"));
        }
    }
    else if (auto const result = web3Tx.tryDecode(bytesRef); !result.has_value())
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams,
            result.error().message.empty() ? "RLP decode failed" : result.error().message));
    }
    // Defense-in-depth: the first-byte dispatch above already rejects 0x7e, and decode cannot
    // produce type==Deposit from any other first byte. op-geth likewise rejects Deposit from
    // eth_sendRawTransaction (ErrTxTypeNotSupported); deposits only enter via the
    // derivation/engine path, never from a client RPC submission.
    if (web3Tx.type == TransactionType::Deposit) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(admissionError(
            protocol::TransactionStatus::TxTypeNotSupported, "deposit, Engine API only"));
    }
    auto encodeTxHash = web3Tx.txHash();

    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>(
        [m_tx = web3Tx.takeToTarsTransaction()]() mutable { return &m_tx; });

// for web3.eth.sendRawTransaction, return the hash of raw transaction
#if 0
    if (auto web3TxHash = bcos::crypto::keccak256Hash(bcos::ref(rawTxBytes));
        web3TxHash != encodeTxHash) [[unlikely]]
    {
        bytes web3Encoded;
        codec::rlp::encode(web3Encoded, web3Tx);
        WEB3_LOG(WARNING) << "sendRawTransaction hash not match"
                          << LOG_KV("inputHash", web3TxHash.hexPrefixed())
                          << LOG_KV("encodedHash", encodeTxHash.hexPrefixed())
                          << " payload: " << web3Tx.toString() << " origin: " << toHex(rawTxBytes)
                          << " encoded: " << toHex(web3Encoded);
    }
#endif
    tx->mutableInner().extraTransactionHash.assign(encodeTxHash.begin(), encodeTxHash.end());

    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << LOG_DESC("sendRawTransaction") << web3Tx.toString();
    }

    // Single-node consensus mode: route directly to the in-process mempool, bypassing
    // txpool and P2P broadcast. EngineService seals these txs into blocks on a timer.
    if (auto* memPool = m_nodeService->memPool()) [[unlikely]]
    {
        auto validator = m_nodeService->admissionValidator();
        if (!validator) [[unlikely]]
        {
            // The wiring that set the mempool sets this too. Refuse rather than admit
            // unchecked: this branch used to carry its own chainId and signature checks, and
            // silently dropping them is how a node ends up accepting transactions signed for
            // another chain.
            BOOST_THROW_EXCEPTION(
                JsonRpcException(JsonRpcError::InternalError, "admission validator not available"));
        }
        // Required, always: this transaction was built directly above, so m_tainted is still
        // true and no signature has been verified. tryAdd refuses a tainted transaction, and
        // the Signature check is what clears it.
        auto status = protocol::TransactionStatus::None;
        try
        {
            status = co_await validator->verify(
                *tx, m_nodeService->admissionContext(), txvalidator::SignaturePolicy::Required);
        }
        catch (...)
        {
            // verify() throws, by contract, when the data it needs cannot be read
            // (TxValidator.h). A storage fault is the node's fault, not a verdict on the
            // transaction, and its diagnostic is for the log: the client gets the same answer
            // the txpool branch gives, where verifyAndSubmitTransaction catches this and
            // refuses with Unknown.
            WEB3_LOG(ERROR) << LOG_DESC("sendRawTransaction: admission could not be decided")
                            << LOG_KV("txHash", encodeTxHash.hexPrefixed())
                            << LOG_KV("reason", boost::current_exception_diagnostic_information());
            BOOST_THROW_EXCEPTION(admissionError(protocol::TransactionStatus::Unknown));
        }
        if (status != protocol::TransactionStatus::None)
        {
            BOOST_THROW_EXCEPTION(admissionError(status));
        }
        // tryAdd, not add: add() returns void and ends four different ways without saying so,
        // and this method answers with a transaction hash as soon as it returns. It is also
        // what reserves the (sender, nonce) pair -- checking first and adding second would let
        // two concurrent submissions through the gap between the two calls. The blob sidecar
        // (when this is a wrapper blob transaction) registers atomically with the admission.
        if (auto const taken = memPool->tryAdd(std::move(tx), std::move(blobSidecar));
            taken != protocol::TransactionStatus::None)
        {
            BOOST_THROW_EXCEPTION(admissionError(taken));
        }
        // EL-mode transaction gossip ([ethereum] tx_gossip): announce the freshly admitted
        // transaction to the devp2p peers. Best-effort by design — the announcement must
        // never turn an admitted transaction into an RPC error.
        if (auto const& announcer = m_nodeService->txGossipAnnouncer())
        {
            try
            {
                announcer(
                    encodeTxHash, static_cast<uint8_t>(web3Tx.type), rawTxBytes.size(), rawTxBytes);
            }
            catch (...)
            {
                WEB3_LOG(WARNING) << LOG_DESC("sendRawTransaction: gossip announce failed")
                                  << LOG_KV("txHash", encodeTxHash.hexPrefixed())
                                  << LOG_KV("reason",
                                         boost::current_exception_diagnostic_information());
            }
        }
        Json::Value result = encodeTxHash.hexPrefixed();
        buildJsonContent(result, response);
        co_return;
    }

    auto txpool = m_nodeService->txpool();
    if (!txpool) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(JsonRpcError::InternalError, "TXPool not available!"));
    }
    co_await txpool->broadcastTransaction(*tx);
    protocol::TransactionSubmitResult::Ptr txResult;
    try
    {
        txResult = co_await txpool->submitTransaction(std::move(tx), m_syncTransaction);
    }
    catch (bcos::Error const& e)
    {
        // The pool's refusal arrives as an Error whose code is the TransactionStatus
        // (MemoryStorage::submitTransaction's await_resume); left alone it reaches the
        // catch-all above this method, which answers -32603 with the status name. Same table as
        // the mempool branch instead, so both pools refuse the same transaction the same way.
        //
        // Only for a code that is a verdict. This interface also carries faults that are the
        // node's own -- a MAX/TARS deployment's TxPoolServiceClient throws "No value!" and TARS
        // transport codes through it -- and those keep going to the catch-all, which answers
        // -32603 with the message they came with, as they did before this table existed.
        // bcos::Error only, where the mempool branch catches everything: an in-process pool has
        // already turned verify()'s throw into Unknown (verifyAndSubmitTransaction), so
        // anything that is not an Error is not a verdict either.
        if (!isAdmissionVerdict(e.errorCode())) [[unlikely]]
        {
            WEB3_LOG(WARNING) << LOG_DESC("sendRawTransaction: pool fault, not a verdict")
                              << LOG_KV("code", e.errorCode())
                              << LOG_KV("message", e.errorMessage());
            throw;
        }
        BOOST_THROW_EXCEPTION(
            admissionError(static_cast<protocol::TransactionStatus>(e.errorCode())));
    }
    if (txResult->status() == 0)
    {
        Json::Value result = encodeTxHash.hexPrefixed();
        buildJsonContent(result, response);
    }
    else
    {
        auto status = static_cast<protocol::TransactionStatus>(txResult->status());
        Json::Value errorData = Json::objectValue;
        errorData["txHash"] = encodeTxHash.hexPrefixed();
        auto output = toHex(txResult->transactionReceipt()->output(), "0x");
        auto msg = fmt::format("VM Exception while processing transaction, reason: {}, msg: {}",
            protocol::toString(status), output);
        errorData["message"] = msg;
        errorData["data"] = output;
        buildJsonErrorWithData(errorData, InternalError, std::move(msg), response);
    }
    if (c_fileLogLevel == TRACE) [[unlikely]]
    {
        WEB3_LOG(TRACE) << LOG_DESC("sendRawTransaction finished")
                        << LOG_KV("status", txResult->status())
                        << LOG_KV("hash", encodeTxHash.hexPrefixed())
                        << LOG_KV("rsp", printJson(response));
    }
}

task::Task<void> EthEndpoint::call(const Json::Value& request, Json::Value& response)
{
    co_await call(request, response, nullptr, false);
}
task::Task<void> EthEndpoint::call(const Json::Value& request, Json::Value& response, u256* gasUsed,
    bool isEstimate, uint64_t* budgetUsed)
{
    // params: transaction(TX), blockNumber(QTY|TAG)
    // result: data(DATA)
    auto scheduler = m_nodeService->scheduler();
    if (!scheduler)
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(JsonRpcError::InternalError, "Scheduler not available!"));
    }
    // eth_estimateGas sizes its gas cap from the target block's header, so it cannot run
    // without the ledger. Fail closed here rather than later substituting a constant cap that
    // has nothing to do with this chain's configuration.
    auto ledger = m_nodeService->ledger();
    if (isEstimate && !ledger)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(
            JsonRpcError::InternalError, "Ledger not available for eth_estimateGas"));
    }
    auto [valid, call] = decodeCallRequest(request[0U]);
    if (!valid)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid call request!"));
    }
    // geth clamps caller-supplied gas to the RPC gas cap (rpc.gascap) on both the call
    // and estimate paths (TransactionArgs::CallDefaults); without this an explicit
    // gas up to 2^64-1 bypasses the cap and sizes execution for an unauthenticated caller.
    if (call.gas.has_value() && call.gas.value() > c_ethCallGasCap)
    {
        call.gas = c_ethCallGasCap;
    }
    auto const blockTag = toView(request[1U]);
    auto const [blockNumber, head] = co_await getBlockNumberAndHeadByTag(blockTag);
    if (!isEstimate)
    {
        requireExecutionStateBlock(*m_nodeService, blockNumber, head);
    }
    auto const isLatest = std::cmp_equal(head, blockNumber);
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << LOG_DESC("eth_call") << LOG_KV("call", call)
                        << LOG_KV("blockTag", blockTag) << LOG_KV("blockNumber", blockNumber);
    }
    bool const needsGasDefault = !call.gas.has_value() || call.gas.value() == 0;
    std::optional<uint64_t> chainBlockGasLimit;
    if (isEstimate)
    {
        bcos::protocol::Block::Ptr block;
        try
        {
            block = co_await canonicalBlockByNumber(*m_nodeService, blockNumber, ledger::HEADER);
        }
        catch (bcos::Error const& e)
        {
            // Some ledger implementations report a missing block as an error rather than a
            // null block: keep the refusal below as the caller's answer instead of leaking the
            // raw ledger exception as a bare -32603. Logged because that refusal is generic —
            // without this line a storage fault and a genuinely absent block look identical to
            // an operator, and the error object is the only place the cause exists.
            WEB3_LOG(WARNING) << LOG_DESC("eth_estimateGas: reading the target block failed")
                              << LOG_KV("blockNumber", blockNumber)
                              << LOG_KV("error", e.errorMessage());
        }
        auto headerLimitFits = false;
        uint64_t headerLimit = 0;
        if (block)
        {
            auto const limit = block->blockHeader()->gasLimit();
            headerLimitFits = bcos::u256FitsUint64(limit);
            if (headerLimitFits)
            {
                headerLimit = static_cast<uint64_t>(limit);
            }
        }
        // fail-closed: an unreadable header or an over-wide gasLimit must fail the request with a
        // diagnosable message, not silently size the estimate against a constant.
        chainBlockGasLimit =
            defaultGasFromHeader(true, block != nullptr, headerLimitFits, headerLimit);
        if (needsGasDefault && !chainBlockGasLimit.has_value())
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(JsonRpcError::InternalError,
                "Unable to read parent block gas limit for eth_estimateGas"));
        }
    }
    else if (needsGasDefault)
    {
        // Plain eth_call: geth / op-geth size an omitted gas against the RPC gas cap, never 0
        // (a zero budget is rejected downstream as "intrinsic gas too low"). Bound the default by
        // the target block's gasLimit when its header is readable and non-zero; otherwise
        // (unreadable / genesis / zero gasLimit) keep the cap so a call is never run with gas 0.
        auto headerReadable = false;
        auto headerLimitFits = false;
        uint64_t headerLimit = 0;
        if (ledger)
        {
            if (auto block =
                    co_await canonicalBlockByNumber(*m_nodeService, blockNumber, ledger::HEADER))
            {
                headerReadable = true;
                auto const limit = block->blockHeader()->gasLimit();
                headerLimitFits = bcos::u256FitsUint64(limit);
                if (headerLimitFits)
                {
                    headerLimit = static_cast<uint64_t>(limit);
                }
            }
        }
        chainBlockGasLimit =
            defaultGasFromHeader(false, headerReadable, headerLimitFits, headerLimit);
    }
    // Await the sender's committed nonce HERE (a coroutine suspension) instead of blocking
    // the handler thread with task::syncWait inside takeToTransaction. Needed so validation
    // does not reject with NONCE_TOO_LOW; on OP chains this read itself costs several storage
    // round-trips, so it stays off the synchronous path.
    std::optional<std::string> pendingNonce;
    if (scheduler && call.from.has_value())
    {
        // Validate the sender here, at the RPC boundary: a malformed `from` must be
        // InvalidParams, not a silently empty pending nonce. Downstream the value becomes a
        // storage table name (EVMAccount) and the scheduler swallows its decode error, so the
        // request would otherwise proceed with the sender's stale state nonce and a WARNING
        // log line per call.
        auto const fromBytes = bcos::safeFromHexWithPrefix(call.from.value());
        if (!fromBytes.has_value() || fromBytes->size() != bcos::Address::SIZE)
        {
            BOOST_THROW_EXCEPTION(
                JsonRpcException(InvalidParams, "invalid `from` address in call request"));
        }
        // The account row key is the lowercase hex text on hex-layout nodes (the default),
        // and clients (ethers/viem) send an EIP-55 mixed-case `from` — normalize the lookup key
        // the same way every other address lookup in this file does, or the read misses and the
        // call falls back to the state nonce (NONCE_TOO_LOW for an in-flight sender).
        auto lookupAddress = std::string(bcos::precompiled::trimHexPrefix(call.from.value()));
        boost::algorithm::to_lower(lookupAddress);
        pendingNonce = CallRequest::nonceFromPendingEntry(
            co_await scheduler->getPendingStorageAt(lookupAddress, "nonce", 0));
    }
    auto tx = call.takeToTransaction(m_nodeService->blockFactory()->transactionFactory(),
        std::move(pendingNonce), chainBlockGasLimit);
    if (budgetUsed != nullptr)
    {
        // The budget rule is decided above; report what it produced instead of letting a caller
        // re-implement it. tx->gasLimit() is exactly the value the probe runs with.
        *budgetUsed = static_cast<uint64_t>(tx->gasLimit());
    }
    struct Awaitable
    {
        bcos::scheduler::SchedulerInterface& m_scheduler;
        bcos::protocol::Transaction::Ptr& m_tx;
        // Engaged for a non-latest tag: route through callAtBlock (M13.2) so the scheduler
        // executes against that block's state; disengaged keeps the latest-state call().
        std::optional<protocol::BlockNumber> m_historicalBlock;
        Error::Ptr m_error;
        Json::Value& m_response;
        u256* m_gasUsed;

        constexpr static bool await_ready() noexcept { return false; }
        void await_suspend(std::coroutine_handle<> handle)
        {
            auto callback = [this, handle](Error::Ptr&& error, auto&& result) {
                if (error)
                {
                    m_error = std::move(error);
                }
                else
                {
                    auto output = toHexStringWithPrefix(result->output());
                    if (result->status() == static_cast<int32_t>(protocol::TransactionStatus::None))
                    {
                        m_response["jsonrpc"] = "2.0";
                        m_response["result"] = output;
                    }
                    else
                    {
                        m_response["jsonrpc"] = "2.0";
                        m_response["error"] = callFailureError(
                            static_cast<protocol::TransactionStatus>(result->status()),
                            result->message(), result->output(), std::move(output));
                    }

                    if (m_gasUsed)
                    {
                        *m_gasUsed = result->gasUsed();
                    }
                }

                handle.resume();
            };
            if (m_historicalBlock)
            {
                m_scheduler.callAtBlock(m_tx, *m_historicalBlock, std::move(callback));
            }
            else
            {
                m_scheduler.call(m_tx, std::move(callback));
            }
        }
        void await_resume()
        {
            if (m_error)
            {
                BOOST_THROW_EXCEPTION(*m_error);
            }
        }
    } awaitable{.m_scheduler = *scheduler,
        .m_tx = tx,
        .m_historicalBlock = isLatest ? std::nullopt : std::make_optional(blockNumber),
        .m_error = {},
        .m_response = response,
        .m_gasUsed = gasUsed};
    try
    {
        co_await awaitable;
    }
    catch (bcos::Error const& e)
    {
        // callAtBlock maps a pruned historical walk (missing root or internal node) to
        // MPTStateUnavailable; answer the same -32004 the five direct historical endpoints
        // produce. mptActive is certainly true — the same argument as mapPrunedMptWalk: the
        // walk only runs against a committed MPT root, so the block's root provably was one.
        if (e.errorCode() == scheduler::SchedulerError::MPTStateUnavailable && !isLatest)
            [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(EthHistoricalStateUnavailable,
                stateRootMissingMessage(
                    blockNumber, head, m_nodeService->mptPruneWindow(), /*mptActive=*/true)));
        }
        throw;
    }
}
task::Task<void> EthEndpoint::estimateGas(const Json::Value& request, Json::Value& response)
{
    // params: transaction(TX), blockNumber(QTY|TAG)
    // result: gas(QTY)
    // Resolving the block tag and sizing the gas cap both need the ledger: refuse up front
    // instead of dereferencing a null ledger, or silently substituting a constant gas cap.
    if (!m_nodeService->ledger())
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(
            JsonRpcError::InternalError, "Ledger not available for eth_estimateGas"));
    }
    auto const& tx = request[0U];
    auto const blockTag = toView(request[1U]);
    auto [blockNumber, _] = co_await getBlockNumberByTag(blockTag);
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << LOG_DESC("eth_estimateGas") << LOG_KV("tx", printJson(tx))
                        << LOG_KV("blockTag", blockTag) << LOG_KV("blockNumber", blockNumber);
    }

    u256 gasUsed;
    uint64_t ceiling = c_ethCallGasCap;
    // Pin the resolved block on EVERY probe, this one included. Re-resolving the caller's tag per
    // attempt would let the probes straddle a block boundary, and the loop's whole premise -- a
    // failure at or below the ceiling failed because of the budget -- holds only within one state.
    // Pinning the number the endpoint already resolved cannot change which block is targeted; it
    // only stops call() re-resolving the tag.
    //
    // This probe starts on the live scheduler path (`isLatest` holds while the pinned number is
    // still the head), and moves to the historical one as soon as the chain advances past it -- see
    // the catch below, which is what handles that. The route change is real, not hypothetical: it
    // is why every in-loop probe is wrapped.
    Json::Value pinnedRequest = request;
    pinnedRequest[1U] = toQuantity(blockNumber);
    Json::Value probe;
    co_await call(pinnedRequest, probe, std::addressof(gasUsed), true, std::addressof(ceiling));

    // A probe at the ceiling that fails is the caller's answer: it had the whole budget this node
    // is willing to execute for one request (the RPC gas cap bounds both paths), so more gas would
    // not change the outcome -- a revert, a transaction that does not validate, or a requirement
    // above the cap.
    if (probe.isMember("error"))
    {
        // When the cap is what sized the ceiling and the run still ran out of gas, say so the way
        // geth does. Without this the caller cannot tell "this transaction needs more gas than
        // this node will dry-run" apart from "this transaction reverted" -- both arrive as a bare
        // out-of-gas, and the number the node was actually willing to spend appears nowhere.
        auto const& message = probe["error"]["message"];
        auto const outOfGas = admissionError(protocol::TransactionStatus::OutOfGas).msg();
        if (ceiling == c_ethCallGasCap && message.isString() &&
            std::string_view(message.asString()).starts_with(outOfGas))
        {
            probe["error"]["message"] = std::string(outOfGas) +
                                        ": gas required exceeds allowance (" +
                                        std::to_string(ceiling) + ")";
        }
        response = std::move(probe);
        co_return;
    }

    uint64_t measured = bcos::u256FitsUint64(gasUsed) ? static_cast<uint64_t>(gasUsed) : ceiling;
    measured = std::min<uint64_t>(std::max<uint64_t>(c_intrinsicGasFloor, measured), ceiling);
    if (measured >= ceiling)
    {
        // The measurement already fills the budget this request may use; there is nothing to
        // tighten, and the ceiling probe above proved it runs.
        Json::Value result = toQuantity(ceiling);
        buildJsonContent(result, response);
        co_return;
    }

    // Find the least budget that executes, in two phases.
    //
    // The cost profile is asymmetric, so one strategy does not fit both ends. A 10% ladder is the
    // right first move: a nested call usually needs a small multiple of what it consumes (EIP-150
    // forwards 63/64 per level, so a shallow chain lands just above the measurement), and there
    // the ladder settles in two or three probes -- 1.1x, 1.21x -- where bisecting the whole
    // interval would spend ~25 probes narrowing to the same gas. Its weakness is the far end: from
    // the 21,000 floor to a 50M ceiling the ladder is 83 steps, on exactly the deep-call shape
    // that is the most expensive to execute.
    //
    // So the ladder gets a fixed number of steps and the remainder is bisected -- down to
    // c_estimateGasTolerance, not to a single gas. Narrowing to one gas made the phase cost
    // ceil(log2(high - low)), which is a function of the answer's magnitude: the ladder reaches
    // 2.14x, so every answer past that cliff paid the same full-range bisection (~35 probes for a
    // 2.5x nested call, ~35 for a 120x one). Stopping at 1/64 of the upper bound costs at most
    // 1.56% of headroom in the answer; measured against a 50M ceiling the worst case goes 36 -> 27,
    // a 2.5x answer 35 -> 23, and a 120x answer 35 -> 19.
    //
    // The loop rests on one premise, stated as a premise and not as a fact: within one block
    // state, a budget at or below the ceiling that fails failed because of the budget -- the dry
    // run is free (no balance check, no base fee), so a larger budget cannot newly fail anything
    // else. Every probe pins the same resolved block number, including the ceiling one above, so
    // the premise holds across the probes even when the caller passed `latest`; it cannot hold for
    // state that moves between them, which is why the answer is the least budget this endpoint
    // *observed* succeeding rather than a guarantee about later blocks.
    uint64_t low = measured;  // highest budget known to fail; starts at the unprobed measurement
    uint64_t high = ceiling;  // lowest budget known to succeed (the ceiling probe above)
    bool lowFailed = false;
    uint32_t probes = 1;  // the ceiling probe above
    uint32_t ladderSteps = 0;
    bool probeFailedOutright = false;
    while (high - low > std::max<uint64_t>(1, high / c_estimateGasTolerance))
    {
        uint64_t budget;
        if (!lowFailed)
        {
            // First probe: the measurement itself, so a call that needs exactly what it consumed
            // costs two dry runs.
            budget = low;
        }
        else if (ladderSteps < c_estimateGasLadderSteps)
        {
            ++ladderSteps;
            auto const grown = low + low / 10 + 1;  // +1: never stall on a rounding zero
            if (grown >= high)
            {
                // The ladder has reached a budget already known to succeed; that IS the answer,
                // and probing it again would be a wasted dry run.
                break;
            }
            budget = grown;
        }
        else
        {
            budget = low + (high - low) / 2;  // remainder: bisect the ratio, not the gas
        }
        Json::Value attempt = pinnedRequest;
        attempt[0U]["gas"] = toQuantity(budget);
        Json::Value attemptResponse;
        try
        {
            co_await call(attempt, attemptResponse, nullptr, true);
        }
        catch (std::exception const& e)
        {
            // A probe after the ceiling one can fail for a reason other than the budget: pinning
            // the block means an advancing chain eventually resolves this number below the new
            // head, which routes through callAtBlock -- and a historical read on a lane without a
            // complete MPT (or one whose nodes were pruned) is refused.
            //
            // Two different answers, because `high` means two different things here. If a tighter
            // budget has already been proven (high < ceiling), answer with it: it ran, so
            // discarding it on a transient refusal to tighten further would turn a usable result
            // into a failed request. If nothing tighter has been proven (high == ceiling, i.e. the
            // throw landed on the very first in-loop probe), `high` is only the untightened cap --
            // reporting it would answer 50,000,000 for a transfer that needs 21,000, and a wallet
            // would take that as the gasLimit and fail its balance check. Refuse instead, letting
            // the probe's own diagnosable failure through.
            if (high == ceiling)
            {
                WEB3_LOG(DEBUG) << LOG_DESC(
                                       "eth_estimateGas: first probe failed, refusing rather than "
                                       "reporting the untightened ceiling")
                                << LOG_KV("budget", budget) << LOG_KV("ceiling", ceiling)
                                << LOG_KV("block", blockNumber)
                                << LOG_KV("error", boost::diagnostic_information(e));
                throw;
            }
            WEB3_LOG(DEBUG) << LOG_DESC(
                                   "eth_estimateGas: probe failed, keeping the last proven "
                                   "budget")
                            << LOG_KV("budget", budget) << LOG_KV("proven", high)
                            << LOG_KV("block", blockNumber)
                            << LOG_KV("error", boost::diagnostic_information(e));
            probeFailedOutright = true;
            break;
        }
        ++probes;
        if (attemptResponse.isMember("error"))
        {
            low = budget;
            lowFailed = true;
        }
        else
        {
            high = budget;
        }
    }

    // The dry runs are the entire cost of this method, so report how many it took at a level an
    // operator runs. `high` is a budget this request ran the call with and saw succeed: it starts
    // at the ceiling probe's budget (which the check above proved), and only ever moves to a budget
    // a probe observed succeeding -- so a probe that threw either leaves a proven answer in place
    // (high < ceiling, `truncated`) or refuses above, never reports the raw cap.
    if (probes > c_estimateGasProbeLogThreshold)
    {
        WEB3_LOG(INFO) << LOG_DESC("eth_estimateGas: settled") << LOG_KV("gas", high)
                       << LOG_KV("measured", measured) << LOG_KV("ceiling", ceiling)
                       << LOG_KV("probes", probes) << LOG_KV("truncated", probeFailedOutright)
                       << LOG_KV("block", blockNumber);
    }
    else if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << LOG_DESC("eth_estimateGas: settled") << LOG_KV("gas", high)
                        << LOG_KV("measured", measured) << LOG_KV("ceiling", ceiling)
                        << LOG_KV("probes", probes) << LOG_KV("truncated", probeFailedOutright)
                        << LOG_KV("block", blockNumber);
    }
    Json::Value result = toQuantity(high);
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getBlockByHash(const Json::Value& request, Json::Value& response)
{
    // params: blockHash(DATA), fullTransaction(Boolean)
    // result: block(BLOCK)
    auto const blockHash = toView(request[0U]);
    auto const fullTransaction = request[1U].asBool();
    Json::Value result = Json::objectValue;
    try
    {
        auto flag = bcos::ledger::HEADER | bcos::ledger::RECEIPTS;
        flag |= fullTransaction ? bcos::ledger::TRANSACTIONS : bcos::ledger::TRANSACTIONS_HASH;
        // By hash, ANY branch: a replaced sibling in the OP window still answers (op-node's
        // backup-unsafe restore walks it, D1 §11.3); the ledger for finalized blocks.
        auto block = co_await canonicalBlockByHash(
            *m_nodeService, crypto::HashType(blockHash, crypto::HashType::FromHex), flag);
        combineBlockResponse(result, *block, fullTransaction);
    }
    catch (std::exception const& e)
    {
        WEB3_LOG(DEBUG) << "getBlockByHash failed: " << boost::diagnostic_information(e);
        result = Json::nullValue;
    }
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::getBlockByNumber(const Json::Value& request, Json::Value& response)
{
    // params: blockNumber(QTY|TAG), fullTransaction(Boolean)
    // result: block(BLOCK)
    auto const blockTag = toView(request[0U]);
    auto const fullTransaction = request[1U].asBool();
    Json::Value result = Json::objectValue;
    try
    {
        std::optional<HeadReadView> selected;
        auto [blockNumber, _] = co_await getBlockNumberAndHeadByTag(blockTag, &selected);
        auto flag = bcos::ledger::HEADER | bcos::ledger::RECEIPTS;
        flag |= fullTransaction ? bcos::ledger::TRANSACTIONS : bcos::ledger::TRANSACTIONS_HASH;
        // By number: the canonical chain only — an unfinalized height answers the HEAD
        // chain's block, never a side branch's (D1 §10.2).
        auto block = selected ? co_await blockInView(*selected, blockNumber, flag) :
                                co_await canonicalBlockByNumber(*m_nodeService, blockNumber, flag);
        combineBlockResponse(result, *block, fullTransaction);
    }
    catch (std::exception const& e)
    {
        WEB3_LOG(DEBUG) << "getBlockByNumber failed: " << boost::diagnostic_information(e);
        result = Json::nullValue;
    }
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::getTransactionByHash(
    const Json::Value& request, Json::Value& response)
{
    // params: transactionHash(DATA)
    // result: transaction(TX)
    auto const txHash = toView(request[0U]);
    auto const hash = crypto::HashType(txHash, crypto::HashType::FromHex);
    Json::Value result = Json::objectValue;
    try
    {
        const auto* pool = m_nodeService->memPool();
        const auto candidate = pool && usesEthereumFeeSemantics(m_nodeService->executorVersion()) ?
                                   pool->findTransaction(hash) :
                                   std::nullopt;
        // Capture the fallback before looking at the chain. A concurrently included transaction
        // can disappear from the live pool during the ledger reads. Canonical inclusion wins
        // whenever the ledger observes it, even if the copied pool entry still exists.
        auto const pendingState = candidate ? co_await latestStateStorage() : nullptr;
        auto const found = co_await lookupTransaction(hash, ledger::TRANSACTIONS_HASH);
        if (!found)
        {
            result = candidate && pendingState &&
                             txpool::MemPoolImpl::isUnconfirmed(*candidate, *pendingState) ?
                         pendingTransactionJson(*candidate->m_transaction) :
                         Json::nullValue;
            buildJsonContent(result, response);
            co_return;
        }
        auto const& receipt = found->receipt;
        // The position is derived from the block, not read from the stored row: history written
        // before the field meant anything stays 0, and every node must answer the same way. Only
        // the index is needed here (combineTxResponse publishes transactionIndex and blockNumber,
        // never logIndex), so this reads the transaction list and not the receipts: N receipt
        // decodes and a block-wide bloom recomputation per request would otherwise be paid to
        // compute a log base nobody reads.
        auto block = found->block;
        if (!block && !m_nodeService->opCanonicalReader())
        {
            block = co_await ledger::getBlockData(
                *m_nodeService->ledger(), receipt->blockNumber(), ledger::TRANSACTIONS_HASH);
        }
        if (!block) [[unlikely]]
        {
            result = Json::nullValue;
            buildJsonContent(result, response);
            co_return;
        }
        auto const transactionIndex = protocol::findTransactionIndex(*block, hash);
        if (!transactionIndex.has_value()) [[unlikely]]
        {
            // The block lists its transactions in the order its receipts were written, so a miss
            // means the stored rows disagree with the block; answer null rather than a position
            // taken from a different transaction.
            WEB3_LOG(WARNING) << LOG_DESC("eth_getTransactionByHash: receipt is not in its block")
                              << LOG_KV("hash", hash.hexPrefixed())
                              << LOG_KV("block", receipt->blockNumber())
                              << LOG_KV("transactions", block->transactionsMetaDataSize());
            result = Json::nullValue;
            buildJsonContent(result, response);
            co_return;
        }
        receipt->setTransactionIndex(*transactionIndex);
        combineTxResponse(result, *found->transaction, *receipt, found->blockHash);
    }
    catch (std::exception const& e)
    {
        WEB3_LOG(DEBUG) << "getTransactionByHash failed: " << boost::diagnostic_information(e);
        result = Json::nullValue;
    }
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getTransactionByBlockHashAndIndex(
    const Json::Value& request, Json::Value& response)
{
    // params: blockHash(DATA), transactionIndex(QTY)
    // result: transaction(TX)
    auto const blockHash = toView(request[0U]);
    auto const transactionIndex = fromQuantity(std::string(toView(request[1U])));
    auto const hash = crypto::HashType(blockHash, crypto::HashType::FromHex);
    Json::Value result = Json::objectValue;
    // An OP window block (any branch) answers from its own rows — its receipts are THAT
    // branch's, which no by-hash receipt lookup on the head chain would find.
    if (auto window = co_await unfinalizedBlockByHash(
            hash, bcos::ledger::TRANSACTIONS | bcos::ledger::RECEIPTS | bcos::ledger::HEADER))
    {
        result = transactionAtIndex(*window, transactionIndex, hash);
        buildJsonContent(result, response);
        co_return;
    }
    auto const ledger = m_nodeService->ledger();
    auto const number = co_await ledger::getBlockNumber(*ledger, hash);
    // will not throw exception in getBlockNumber if not found
    if (number <= 0) [[unlikely]]
    {
        result = Json::nullValue;
        buildJsonContent(result, response);
        co_return;
    }
    // TRANSACTIONS only: the request already names the index, so the position is that argument --
    // deriving it here would write the caller's own value back. No RECEIPTS (nothing reads
    // logIndex on this response) and no HEADER (the block hash comes from the request).
    auto block = co_await ledger::getBlockData(*ledger, number, bcos::ledger::TRANSACTIONS);
    if (!block || transactionIndex >= block->transactionsSize()) [[unlikely]]
    {
        result = Json::nullValue;
        buildJsonContent(result, response);
        co_return;
    }
    auto transactions = block->transactions();
    auto tx = transactions.at(transactionIndex);
    auto receipt = co_await ledger::getReceipt(*ledger, tx->hash());
    if (!receipt) [[unlikely]]
    {
        result = Json::nullValue;
        buildJsonContent(result, response);
        co_return;
    }
    receipt->setTransactionIndex(transactionIndex);
    combineTxResponse(result, *tx, *receipt, hash);
    buildJsonContent(result, response);
}

task::Task<void> EthEndpoint::getTransactionByBlockNumberAndIndex(
    const Json::Value& request, Json::Value& response)
{
    // params: blockNumber(QTY|TAG), transactionIndex(QTY)
    // result: transaction(TX)
    auto const blockTag = toView(request[0U]);
    auto const transactionIndex = fromQuantity(std::string(toView(request[1U])));
    std::optional<HeadReadView> selected;
    auto [blockNumber, _] = co_await getBlockNumberAndHeadByTag(blockTag, &selected);
    auto const ledger = m_nodeService->ledger();
    Json::Value result = Json::objectValue;
    try
    {
        if (selected && blockNumber > selected->finalized)
        {
            auto window = co_await blockInView(*selected, blockNumber,
                bcos::ledger::TRANSACTIONS | bcos::ledger::RECEIPTS | bcos::ledger::HEADER);
            result = transactionAtIndex(*window, transactionIndex,
                bcos::protocol::canonicalBlockHash(*window->blockHeader()));
            if (result.isNull())
            {
                BOOST_THROW_EXCEPTION(
                    JsonRpcException(InvalidParams, "Invalid transaction index!"));
            }
            buildJsonContent(result, response);
            co_return;
        }
        // TRANSACTIONS_HASH | HEADER only: the request already names the index, so the position is
        // that argument (deriving it would write the caller's own value back), and this endpoint is
        // the one that does need the header -- for canonicalBlockHash. No RECEIPTS: nothing on a
        // _getTransactionBy_ response reads logIndex.
        auto block = co_await ledger::getBlockData(
            *ledger, blockNumber, bcos::ledger::TRANSACTIONS_HASH | bcos::ledger::HEADER);
        if (!block || transactionIndex >= block->transactionsMetaDataSize()) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid transaction index!"));
        }
        auto txHashes = block->transactionMetaDatas();
        auto txHash = txHashes[transactionIndex]->hash();
        auto txList = std::make_shared<crypto::HashList>();
        txList->emplace_back(txHash);
        auto tx = co_await ledger::getTransactions(*ledger, std::move(txList));
        if (tx->empty())
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid transaction index!"));
        }
        auto receipt = co_await ledger::getReceipt(*ledger, txHash);
        if (!receipt) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid transaction index!"));
        }
        receipt->setTransactionIndex(transactionIndex);
        auto blockHash = bcos::protocol::canonicalBlockHash(*block->blockHeader());
        combineTxResponse(result, *(*tx)[0], *receipt, blockHash);
    }
    catch (std::exception const& e)
    {
        WEB3_LOG(DEBUG) << "getTransactionByBlockNumberAndIndex failed: "
                        << boost::diagnostic_information(e);
        result = Json::nullValue;
    }
    buildJsonContent(result, response);
}

task::Task<void> EthEndpoint::getTransactionReceipt(
    const Json::Value& request, Json::Value& response)
{
    // params: transactionHash(DATA)
    // result: transactionReceipt(RECEIPT)
    auto const hashStr = toView(request[0U]);
    auto const hash = crypto::HashType(hashStr, crypto::HashType::FromHex);
    Json::Value result = Json::objectValue;
    try
    {
        result = co_await receiptJson(hash);
    }
    catch (std::exception const& e)
    {
        WEB3_LOG(DEBUG) << "getTransactionReceipt failed: " << boost::diagnostic_information(e);
        result = Json::nullValue;
        buildJsonContent(result, response);
    }
    buildJsonContent(result, response);
}
task::Task<Json::Value> EthEndpoint::receiptJson(crypto::HashType const& hash)
{
    constexpr auto flags = ledger::TRANSACTIONS_HASH | ledger::RECEIPTS;
    auto const found = co_await lookupTransaction(hash, flags);
    if (!found)
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(InvalidParams, "Invalid transaction hash: " + hash.hexPrefixed()));
    }
    auto receipt = found->receipt;
    auto const ledger = m_nodeService->ledger();
    auto const isEthereum = m_nodeService->executorVersion() == ledger::ETHEREUM_EXECUTOR_VERSION;
    // The stored rows are not repaired and their position field is not authoritative (it is
    // producer-dependent: BaselineScheduler writes real indices, the serial driver and a resync
    // write 0). Deriving from the block gives every node one answer for the same historical
    // block without rewriting a single stored row.
    //
    // RECEIPTS is what makes this the one endpoint that needs the whole receipt list: logIndex is
    // the count of logs in every preceding receipt, so its predecessors cannot be skipped.
    // An Ethereum receipt without a stored price also needs the block's base fee from HEADER.
    auto block = found->block;
    if (!block && !m_nodeService->opCanonicalReader())
    {
        block = co_await ledger::getBlockData(
            *ledger, receipt->blockNumber(), isEthereum ? flags | ledger::HEADER : flags);
    }
    if (!block) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InternalError,
            "Missing block " + std::to_string(receipt->blockNumber()) + " for a stored receipt"));
    }
    auto const position = protocol::findReceiptPosition(*block, hash);
    if (!position.has_value()) [[unlikely]]
    {
        // The block lists its transactions in the same order the receipts were written, so a miss
        // means the stored rows disagree with the block -- fail closed instead of answering with
        // a position from a different transaction.
        WEB3_LOG(WARNING) << LOG_DESC("eth_getTransactionReceipt: receipt is not in its block")
                          << LOG_KV("hash", hash.hexPrefixed())
                          << LOG_KV("block", receipt->blockNumber())
                          << LOG_KV("receipts", block->receiptsSize())
                          << LOG_KV("transactions", block->transactionsMetaDataSize());
        BOOST_THROW_EXCEPTION(JsonRpcException(InternalError,
            "Transaction " + hash.hexPrefixed() + " is not in the block its receipt names"));
    }
    std::optional<u256> ethBlockBaseFee;
    if (isEthereum)
    {
        auto const header = block->blockHeader();
        if (!header || protocol::canonicalBlockHash(*header) != found->blockHash ||
            co_await ledger::getBlockHash(*ledger, receipt->blockNumber()) != found->blockHash)
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(
                InternalError, "Missing matching block header for a stored Ethereum receipt"));
        }
        ethBlockBaseFee = protocol::blockBaseFee(*header);
        // A transaction can appear in the replacement block at the same height. Use the
        // receipt from the block whose header supplied the base fee.
        receipt = block->receipts()[position->transactionIndex].toShared();
    }
    protocol::applyReceiptBlockPosition(*receipt, *position);
    Json::Value result = Json::objectValue;
    combineReceiptResponse(result, *receipt, *found->transaction, found->blockHash,
        m_nodeService->executorVersion() == ledger::ETHEREUM_EXECUTOR_VERSION, ethBlockBaseFee);
    co_return result;
}

task::Task<std::optional<bcos::engine::OpCanonicalReader::ChainTransaction>>
EthEndpoint::lookupTransaction(crypto::HashType const& hash, int32_t blockFlags)
{
    if (auto const& reader = m_nodeService->opCanonicalReader())
    {
        co_return co_await reader->transactionOnHeadChain(hash, blockFlags);
    }
    auto const ledger = m_nodeService->ledger();
    try
    {
        auto hashList = std::make_shared<crypto::HashList>();
        hashList->push_back(hash);
        auto txs = co_await ledger::getTransactions(*ledger, std::move(hashList));
        auto receipt = co_await ledger::getReceipt(*ledger, hash);
        if (receipt && txs && !txs->empty())
        {
            auto blockHash = co_await ledger::getBlockHash(*ledger, receipt->blockNumber());
            co_return bcos::engine::OpCanonicalReader::ChainTransaction{.transaction = txs->at(0),
                .receipt = std::move(receipt),
                .blockHash = blockHash,
                .block = {}};
        }
    }
    catch (bcos::Error const& e)
    {
        // The ledger reports an absent row as GetStorageError; the callers render it as null.
        WEB3_LOG(TRACE) << LOG_DESC("transaction not in the ledger") << LOG_KV("hash", hash)
                        << LOG_KV("error", e.errorMessage());
    }
    co_return std::nullopt;
}

task::Task<void> EthEndpoint::getUncleByBlockHashAndIndex(const Json::Value&, Json::Value& response)
{
    Json::Value result = "null";
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::getUncleByBlockNumberAndIndex(
    const Json::Value&, Json::Value& response)
{
    Json::Value result = "null";
    buildJsonContent(result, response);
    co_return;
}
task::Task<void> EthEndpoint::newFilter(const Json::Value& request, Json::Value& response)
{
    // params: filter(FILTER)
    // result: filterId(QTY)
    const Json::Value& jParams = request[0U];
    auto params = m_filterSystem->requestFactory()->create();
    auto const context = co_await tagContext();
    params->fromJson(jParams, context.latest, context.safeDepth, context.finalizedDepth,
        context.safe, context.finalized, context.failClosedOnMissingForkchoice);
    Json::Value result = co_await m_filterSystem->newFilter(params);
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::newBlockFilter(const Json::Value&, Json::Value& response)
{
    // result: filterId(QTY)
    Json::Value result = co_await m_filterSystem->newBlockFilter();
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::newPendingTransactionFilter(const Json::Value&, Json::Value& response)
{
    // result: filterId(QTY)
    Json::Value result = co_await m_filterSystem->newPendingTxFilter();
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::uninstallFilter(const Json::Value& request, Json::Value& response)
{
    // params: filterId(QTY)
    // result: success(Boolean)
    auto const id = fromBigQuantity(toView(request[0U]));
    Json::Value result = co_await m_filterSystem->uninstallFilter(id);
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getFilterChanges(const Json::Value& request, Json::Value& response)
{
    // params: filterId(QTY)
    // result: logs(ARRAY)
    auto const id = fromBigQuantity(toView(request[0U]));
    Json::Value result = co_await m_filterSystem->getFilterChanges(id);
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getFilterLogs(const Json::Value& request, Json::Value& response)
{
    // params: filterId(QTY)
    // result: logs(ARRAY)
    auto const id = fromBigQuantity(toView(request[0U]));
    Json::Value result = co_await m_filterSystem->getFilterLogs(id);
    buildJsonContent(result, response);
}
task::Task<void> EthEndpoint::getLogs(const Json::Value& request, Json::Value& response)
{
    // params: filter(FILTER)
    // result: logs(ARRAY)
    const Json::Value& jParams = request[0U];
    auto params = m_filterSystem->requestFactory()->create();
    std::optional<HeadReadView> view;
    if (auto const& reader = m_nodeService->opCanonicalReader();
        reader && !FilterRequest::blockHashSelector(jParams))
    {
        view = co_await reader->captureHeadView();
        params->fromJson(jParams, view->head, 0, 0, view->safe, view->finalized, false);
    }
    else
    {
        auto const context = co_await tagContext();
        params->fromJson(jParams, context.latest, context.safeDepth, context.finalizedDepth,
            context.safe, context.finalized, context.failClosedOnMissingForkchoice);
    }
    auto result = co_await m_filterSystem->getLogs(std::move(params), std::move(view));
    buildJsonContent(result, response);
}
/// The block number for @p blockTag plus whether it IS the current head. Delegates to
/// getBlockNumberAndHeadByTag and compares against the head it resolved against.
task::Task<std::tuple<protocol::BlockNumber, bool>> EthEndpoint::getBlockNumberByTag(
    std::string_view blockTag)
{
    auto [number, head] = co_await getBlockNumberAndHeadByTag(blockTag);
    co_return std::make_tuple(number, std::cmp_equal(head, number));
}

/// The block number for @p blockTag plus the head it was resolved against. Historical-state
/// paths (resolveHistoricalMptContext, getProof) pass the head to stateRootMissingMessage so
/// the pruned-vs-missing distinction needs no second ledger read on the error path.
task::Task<std::tuple<protocol::BlockNumber, protocol::BlockNumber>>
EthEndpoint::getBlockNumberAndHeadByTag(
    std::string_view blockTag, std::optional<HeadReadView>* selected)
{
    if (selected && m_nodeService->opCanonicalReader())
    {
        selected->emplace(co_await m_nodeService->opCanonicalReader()->captureHeadView());
        auto const number = co_await blockNumberInView(blockTag, **selected);
        co_return std::make_tuple(number, (*selected)->head);
    }
    // The tag matching itself lives in the shared bcos::rpc::getBlockNumberByTag resolver so
    // eth_getBlockByNumber and eth_getLogs/eth_newFilter cannot diverge; tagContext decides
    // per lane what latest/safe/finalized are.
    auto const context = co_await tagContext();
    // geth's rpc.BlockNumberOrHash semantics: a 66-char hex string (0x + 32 bytes) is a block
    // HASH, not a quantity. op-deployer's fork-mode state reader (op-chain-ops/script/forking)
    // passes the block hash verbatim to eth_getTransactionCount / eth_getBalance / eth_getCode /
    // eth_getStorageAt, so a bare hash must resolve to that block's number — without this the
    // shared getBlockNumberByTag below throws "Invalid Block Number" and the deploy hangs.
    if (isBlockHashString(blockTag))
    {
        // Validate before constructing the hash: HashType(FromHex) throws BadHexCharacter on a
        // 66-character string that is not valid hex, and that would surface as -32603 (an
        // internal error) for what is plainly bad client input. geth answers invalid argument
        // (-32602) for the same input.
        if (!bcos::isHexString(std::string(blockTag)))
        {
            BOOST_THROW_EXCEPTION(
                JsonRpcException(InvalidParams, "Invalid block hash: not hexadecimal"));
        }
        // One place decides what an unknown-but-well-formed hash means, so the endpoints that
        // accept a bare hash cannot answer three different things for the same input.
        //
        // An unknown hash throws rather than resolving to a sentinel: the state-read endpoints
        // (eth_getBalance / eth_getStorageAt / eth_getTransactionCount / eth_getCode) use the
        // returned number directly, so a sentinel would be read as a real height and serve the
        // request from the wrong state. Endpoints whose contract is JSON null instead
        // (eth_getBlockReceipts, eth_getBlockTransactionCountBy*) catch this one message.
        auto const hash = crypto::HashType(blockTag, crypto::HashType::FromHex);
        if (auto const& reader = m_nodeService->opCanonicalReader())
        {
            if (auto const number = reader->unfinalizedNumberOf(hash))
            {
                if ((co_await reader->canonicalHashAt(*number)) == hash)
                {
                    co_return std::make_tuple(*number, context.latest);
                }
                BOOST_THROW_EXCEPTION(
                    JsonRpcException(InvalidParams, std::string(c_blockNotFoundMessage)));
            }
        }
        auto const number = co_await ledgerBlockNumberByHash(hash, InvalidParams);
        co_return std::make_tuple(number, context.latest);
    }
    auto [number, _] = bcos::rpc::getBlockNumberByTag(context.latest, blockTag, context.safeDepth,
        context.finalizedDepth, context.safe, context.finalized,
        context.failClosedOnMissingForkchoice);
    // Record which branch answered safe/finalized: an operator diagnosing op-node "defaulting
    // to genesis" or a -32000 after a co-restart needs to know whether the tracker was empty,
    // the engine was absent, or the static-depth fallback fired.
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << LOG_DESC("getBlockNumberAndHeadByTag resolved")
                        << LOG_KV("tag", blockTag)
                        << LOG_KV("failClosed", context.failClosedOnMissingForkchoice)
                        << LOG_KV("forkchoiceSafeSet", context.safe.has_value())
                        << LOG_KV("forkchoiceFinalizedSet", context.finalized.has_value())
                        << LOG_KV("resolved", number) << LOG_KV("latest", context.latest);
    }
    // The head a caller resolved against is the current chain tip, whatever the resolved height
    // is — stateRootMissingMessage compares the requested height against it to decide
    // "pruned" vs "missing".
    co_return std::make_tuple(number, context.latest);
}

task::Task<protocol::BlockNumber> EthEndpoint::ledgerBlockNumberByHash(
    crypto::HashType hash, int32_t notFoundCode)
{
    try
    {
        co_return co_await ledger::getBlockNumber(*m_nodeService->ledger(), hash);
    }
    catch (bcos::Error const& e)
    {
        // GetStorageError without a chained cause is "no such hash"; a storage fault
        // carries one and must keep propagating as an internal error.
        if (e.errorCode() != bcos::ledger::LedgerError::GetStorageError ||
            boost::get_error_info<bcos::Error::STDError>(e) != nullptr)
        {
            throw;
        }
        BOOST_THROW_EXCEPTION(JsonRpcException(notFoundCode, std::string(c_blockNotFoundMessage)));
    }
}

task::Task<protocol::BlockNumber> EthEndpoint::blockNumberInView(
    std::string_view blockTag, HeadReadView const& view)
{
    if (!isBlockHashString(blockTag))
    {
        co_return std::get<0>(
            bcos::rpc::getBlockNumberByTag(view.head, blockTag, 0, 0, view.safe, view.finalized));
    }
    if (!bcos::isHexString(std::string(blockTag)))
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(InvalidParams, "Invalid block hash: not hexadecimal"));
    }
    auto const hash = crypto::HashType(blockTag, crypto::HashType::FromHex);
    auto const number = co_await view.window->blockNumber(hash);
    if (number && *number >= 0 && *number <= view.head)
    {
        auto block = co_await blockInView(view, *number, ledger::HEADER);
        if (block && block->blockHeader() &&
            protocol::canonicalBlockHash(*block->blockHeader()) == hash)
        {
            co_return *number;
        }
    }
    BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, std::string(c_blockNotFoundMessage)));
}

task::Task<EthEndpoint::TagContext> EthEndpoint::tagContext()
{
    TagContext context;
    if (auto const& reader = m_nodeService->opCanonicalReader())
    {
        // OP Engine lane (D1 §10.2): latest = tracker head (finalized tip after a restart),
        // safe = tracker safe or finalized, finalized = backend tip. The tags are always
        // resolvable, so nothing fails closed, and [web3_rpc] depths do not apply.
        auto const captured = co_await reader->captureHeadView();
        context.latest = captured.head;
        context.safe = captured.safe;
        context.finalized = captured.finalized;
        co_return context;
    }
    context.latest = co_await ledger::getCurrentBlockNumber(*m_nodeService->ledger());
    context.safeDepth = m_nodeService->safeBlockDepth();
    context.finalizedDepth = m_nodeService->finalizedBlockDepth();
    // On the Eth engine lane (a CL drives forkchoice, every block is committed) the tracker
    // values are preferred for "safe"/"finalized"; an unset value must fail closed (not-found)
    // rather than fall back to the static depth, which with the default 0 would report the
    // unsafe tip as immutable.
    if (auto const& engine = m_nodeService->engineService(); engine && *engine)
    {
        context.safe = engine->getSafeBlockNumber();
        context.finalized = engine->getFinalizedBlockNumber();
        context.failClosedOnMissingForkchoice = true;
    }
    co_return context;
}

task::Task<EthEndpoint::StateReadContext> EthEndpoint::stateReadContext(
    protocol::BlockNumber blockNumber, std::optional<HeadReadView>* selected,
    BlockReadPurpose purpose)
{
    if (selected && *selected)
    {
        auto& view = **selected;
        if (blockNumber > view.head)
        {
            co_return StateReadContext{};
        }
        auto block = co_await blockInView(view, blockNumber, blockReadFlags(purpose));
        if (purpose == BlockReadPurpose::Receipts)
        {
            co_return StateReadContext{.block = std::move(block)};
        }
        std::shared_ptr<NodeService::StateStorage> state;
        auto mpt = view.window->takeMptNodeReader(&state);
        co_return StateReadContext{.block = std::move(block),
            .mptReader = std::move(mpt),
            .stateStorage = std::move(state)};
    }
    co_return StateReadContext{.block = co_await ledger::getBlockData(
                                   *m_nodeService->ledger(), blockNumber, blockReadFlags(purpose)),
        .mptReader = purpose == BlockReadPurpose::State ? m_nodeService->mptNodeReader() : nullptr};
}

task::Task<EthEndpoint::SelectedStateBlock> EthEndpoint::selectStateBlock(
    Json::Value const& selector, std::optional<HeadReadView>* legacyLatest,
    BlockReadPurpose purpose)
{
    std::optional<HeadReadView> selected;
    if (!selector.isObject())
    {
        auto const [number, head] =
            co_await getBlockNumberAndHeadByTag(toView(selector), &selected);
        requireExecutionStateBlock(*m_nodeService, number, head);
        if (legacyLatest && number == head)
        {
            *legacyLatest = std::move(selected);
            co_return SelectedStateBlock{number, head, {}};
        }
        co_return SelectedStateBlock{
            number, head, co_await stateReadContext(number, &selected, purpose)};
    }

    // Decode the two disjoint EIP-1898 branches. Unlike the legacy string form, the
    // object labels explicitly distinguish a canonical quantity from a 32-byte hash.
    if (selector.isMember("blockHash"))
    {
        auto const hash = toView(selector["blockHash"]);
        auto const hasCanonical = selector.isMember("requireCanonical");
        if (!hash.starts_with("0x") || !isBlockHashString(hash) ||
            !bcos::isHexString(std::string(hash)) || selector.size() != (hasCanonical ? 2U : 1U) ||
            (hasCanonical && !selector["requireCanonical"].isBool()))
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid block hash selector"));
        }
        co_return co_await selectStateBlockByHash(crypto::HashType(hash, crypto::HashType::FromHex),
            hasCanonical && selector["requireCanonical"].asBool(), purpose);
    }

    auto const numberTag = toView(selector["blockNumber"]);
    if (selector.size() != 1 || !numberTag.starts_with("0x") || numberTag.size() <= 2 ||
        (numberTag.size() > 3 && numberTag[2] == '0'))
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid block number selector"));
    }
    auto const number = bcos::safeFromQuantity(numberTag);
    // The parser rejects malformed digits and overflow alike. A well-formed quantity
    // outside the ledger's range still identifies a block that this node cannot have.
    if (!number && !bcos::isHexString(std::string(numberTag)))
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid block number selector"));
    }
    if (!number || !std::in_range<protocol::BlockNumber>(*number))
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(Web3ResourceNotFound, std::string(c_blockNotFoundMessage)));
    }
    auto const blockNumber = static_cast<protocol::BlockNumber>(*number);
    if (purpose == BlockReadPurpose::Receipts && m_nodeService->ethLogReorgDepth() > 0)
    {
        co_return co_await selectEthReceiptsInSnapshot(blockNumber);
    }
    auto const [head, _] = co_await getBlockNumberAndHeadByTag("latest", &selected);
    if (blockNumber <= head)
    {
        try
        {
            auto state = co_await stateReadContext(blockNumber, &selected, purpose);
            if (state.block && state.block->blockHeader())
            {
                co_return SelectedStateBlock{blockNumber, head, std::move(state)};
            }
        }
        catch (ledger::NotFoundBlockHeader const&)
        {}
    }
    BOOST_THROW_EXCEPTION(
        JsonRpcException(Web3ResourceNotFound, std::string(c_blockNotFoundMessage)));
}

task::Task<EthEndpoint::SelectedStateBlock> EthEndpoint::selectStateBlockByHash(
    crypto::HashType hash, bool requireCanonical, BlockReadPurpose purpose)
{
    if (purpose == BlockReadPurpose::Receipts && m_nodeService->ethLogReorgDepth() > 0)
    {
        co_return co_await selectEthReceiptsInSnapshot(std::move(hash));
    }
    auto const matches = [&hash](protocol::Block::Ptr const& block) {
        return block && block->blockHeader() &&
               protocol::canonicalBlockHash(*block->blockHeader()) == hash;
    };
    try
    {
        if (auto const& reader = m_nodeService->opCanonicalReader())
        {
            // Pin a retained branch before sampling the canonical view. Finalization can
            // move the block to the backend or prune it while this request is in flight.
            auto retained = co_await reader->captureWindowView(hash);
            if (retained && !requireCanonical)
            {
                try
                {
                    auto block =
                        co_await retained->window->block(retained->number, blockReadFlags(purpose));
                    if (matches(block))
                    {
                        // This request can use the pinned branch without walking the head chain.
                        StateReadContext state{.block = std::move(block)};
                        if (purpose == BlockReadPurpose::Receipts)
                        {
                            co_return SelectedStateBlock{
                                retained->number, retained->number, std::move(state)};
                        }
                        auto const head = (co_await reader->head()).number;
                        state.mptReader = retained->window->takeMptNodeReader(&state.stateStorage);
                        co_return SelectedStateBlock{retained->number, head, std::move(state)};
                    }
                }
                catch (ledger::NotFoundBlockHeader const&)
                {}
                retained.reset();
            }
            std::optional<HeadReadView> selected = co_await reader->captureHeadView();
            auto const number = co_await selected->window->blockNumber(hash);
            auto const head = selected->head;
            if (number && *number >= 0 && *number <= head)
            {
                auto state = co_await stateReadContext(*number, &selected, purpose);
                if (matches(state.block))
                {
                    co_return SelectedStateBlock{*number, head, std::move(state)};
                }
            }
            if (retained &&
                matches(co_await retained->window->block(retained->number, ledger::HEADER)))
            {
                BOOST_THROW_EXCEPTION(JsonRpcException(Web3DefaultError, "Block is not canonical"));
            }
        }
        else
        {
            auto const number = co_await ledgerBlockNumberByHash(hash, Web3ResourceNotFound);
            auto const head = co_await ledger::getCurrentBlockNumber(*m_nodeService->ledger());
            if (number >= 0 && number <= head)
            {
                auto state = co_await stateReadContext(number, nullptr, purpose);
                // The Eth and Fisco ledger index only exposes canonical hashes, so either
                // requireCanonical value has the same effect here. A reorg between the
                // index and header reads must not substitute the replacement block.
                if (matches(state.block))
                {
                    co_return SelectedStateBlock{number, head, std::move(state)};
                }
            }
        }
    }
    catch (ledger::NotFoundBlockHeader const&)
    {}
    BOOST_THROW_EXCEPTION(
        JsonRpcException(Web3ResourceNotFound, std::string(c_blockNotFoundMessage)));
}

task::Task<EthEndpoint::SelectedStateBlock> EthEndpoint::selectEthReceiptsInSnapshot(
    std::variant<protocol::BlockNumber, crypto::HashType> selector)
{
    auto const& provider = m_nodeService->ethLogSnapshot();
    auto snapshot = provider ? provider() : nullptr;
    if (!snapshot)
    {
        BOOST_THROW_EXCEPTION(
            JsonRpcException(InternalError, "No committed snapshot for block receipts"));
    }
    auto const head = co_await ledger::getCurrentBlockNumber(*snapshot, ledger::fromStorage);
    auto const* hash = std::get_if<crypto::HashType>(&selector);
    auto const number = hash ?
                            co_await ledger::getBlockNumber(*snapshot, *hash, ledger::fromStorage) :
                            std::optional(std::get<protocol::BlockNumber>(selector));
    if (number && *number >= 0 && *number <= head)
    {
        try
        {
            auto block = co_await blockInView(
                *snapshot, *number, c_receiptBlockFlags, *m_nodeService->blockFactory());
            if (block && block->blockHeader() &&
                (!hash || protocol::canonicalBlockHash(*block->blockHeader()) == *hash))
            {
                co_return SelectedStateBlock{*number, head, {.block = std::move(block)}};
            }
        }
        catch (ledger::NotFoundBlockHeader const&)
        {}
    }
    BOOST_THROW_EXCEPTION(
        JsonRpcException(Web3ResourceNotFound, std::string(c_blockNotFoundMessage)));
}

task::Task<std::shared_ptr<NodeService::StateStorage>> EthEndpoint::latestStateStorage()
{
    if (auto const& reader = m_nodeService->opCanonicalReader())
    {
        co_return co_await reader->headStateStorage();
    }
    auto const& provider = m_nodeService->stateStorageProvider();
    co_return provider ? provider() : nullptr;
}

task::Task<std::optional<storage::Entry>> EthEndpoint::latestAccountField(
    StateReadContext const& context, std::string_view address, std::string_view field)
{
    if (m_nodeService->opCanonicalReader())
    {
        if (!context.block || !context.block->blockHeader())
        {
            BOOST_THROW_EXCEPTION(
                JsonRpcException(InvalidParams, std::string(c_blockNotFoundMessage)));
        }
        if (!context.stateStorage)
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InternalError, "No state storage for block"));
        }
        auto const table = ledger::account::ethLaneAccountTableName(
            bcos::Address{address, bcos::Address::FromHex, bcos::Address::AlignRight});
        co_return co_await storage2::readOne(
            *context.stateStorage, executor_v1::StateKeyView{table, field});
    }
    co_return co_await ledger::getStorageAt(*m_nodeService->ledger(), address, field, 0);
}

task::Task<protocol::Block::Ptr> EthEndpoint::unfinalizedBlockByHash(
    crypto::HashType const& blockHash, int32_t blockFlag)
{
    auto const& reader = m_nodeService->opCanonicalReader();
    if (!reader || !reader->unfinalizedNumberOf(blockHash))
    {
        co_return nullptr;
    }
    co_return co_await reader->unfinalizedBlock(blockHash, blockFlag);
}

Json::Value EthEndpoint::transactionAtIndex(
    protocol::Block& block, uint64_t transactionIndex, crypto::HashType const& blockHash)
{
    if (transactionIndex >= block.transactionsSize() || transactionIndex >= block.receiptsSize())
    {
        return Json::nullValue;
    }
    auto transactions = block.transactions();
    auto receipts = block.receipts();
    auto receipt = receipts[transactionIndex];
    receipt->setTransactionIndex(transactionIndex);
    Json::Value result = Json::objectValue;
    combineTxResponse(result, *transactions[transactionIndex], *receipt, blockHash);
    return result;
}

task::Task<void> EthEndpoint::maxPriorityFeePerGas(
    const Json::Value& request, Json::Value& response)
{
    auto const ledger = m_nodeService->ledger();
    if (!ledger)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(
            JsonRpcError::InternalError, "Ledger not available for eth_maxPriorityFeePerGas"));
    }
    auto const ledgerConfig = co_await ledger::getLedgerConfig(*ledger);
    // Ethereum / OP lane: a non-zero tip suggestion (OP floors at 1e6 wei, matching op-geth);
    // the legacy FISCO lane keeps its historic constant 0.
    auto const tip = suggestedPriorityFeeWei(ledgerConfig->executorVersion());
    Json::Value result = toQuantity(u256(tip));
    buildJsonContent(result, response);
    co_return;
}

task::Task<void> EthEndpoint::blobBaseFee(const Json::Value&, Json::Value& response)
{
    // params: none
    // result: blobBaseFee(QTY); null pre-Cancun (geth eth_blobBaseFee returns null there).
    auto const ledger = m_nodeService->ledger();
    if (!ledger)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(
            JsonRpcError::InternalError, "Ledger not available for eth_blobBaseFee"));
    }
    // Lane gate, same as the rest of the Ethereum/OP-lane surface: on the legacy FISCO lane this
    // must answer MethodNotFound, not a JSON null that a client would read as "no blob base fee
    // right now". The pre-Cancun null below is a different thing: an Ethereum-lane chain that has
    // not reached Cancun yet.
    auto const executorVersion = co_await requireEthereumLane(*ledger, "eth_blobBaseFee");

    auto const ledgerConfig = co_await ledger::getLedgerConfig(*ledger);
    Json::Value result = Json::nullValue;

    auto const headNumber = m_nodeService->opCanonicalReader() ?
                                co_await canonicalLatestNumber(*m_nodeService) :
                                ledgerConfig->blockNumber();
    auto const head = co_await canonicalBlockByNumber(*m_nodeService, headNumber, ledger::HEADER);

    // The OP lane has no blob schedule and no EIP-4844 pricing to resolve: op-geth reports
    // minBlobGasPrice as 1 when the header carries excessBlobGas (Ecotone+) and 0 otherwise,
    // which is also what eth_feeHistory's blob series answers there. Resolving the Ethereum
    // schedule on this lane would either answer null (the schedule is not wired) or, if the
    // wiring were widened, price a lane that does not have it.
    if (isOpStackLane(executorVersion))
    {
        if (head != nullptr && head->blockHeader() != nullptr)
        {
            result = head->blockHeader()->excessBlobGas() ? Json::Value("0x1") : Json::Value("0x0");
        }
        buildJsonContent(result, response);
        co_return;
    }

    // Resolve the EIP-7840 blob schedule in effect at the head block through the same helper
    // eth_feeHistory's blob series uses, so one artifact never has two different blob base fees.
    // For the sources it considers, and why the node's [fork_timestamps] ladder is the one an
    // L1 EL node actually has, see FeeHistory.h.
    uint64_t fraction = 0;
    if (head != nullptr && head->blockHeader() != nullptr)
    {
        // blockHeader().timestamp() is milliseconds; the fork ladder is in seconds.
        auto const timestampSeconds =
            static_cast<uint64_t>(head->blockHeader()->timestamp() / 1000);
        fraction = blobBaseFeeUpdateFraction(ledgerConfig->blobSchedule(),
            m_nodeService->blobForkTimes(), ledgerConfig->evmcRevision(), timestampSeconds);
    }

    if (fraction != 0 && head != nullptr && head->blockHeader() != nullptr)
    {
        // geth reads CurrentHeader().ExcessBlobGas; mirror that (the head's header, not the
        // next block's recomputed excess). fakeExponential(MinBlobGasPrice=1, excess, fraction)
        // is exactly geth's eip4844.CalcBlobFee.
        if (auto const excess = head->blockHeader()->excessBlobGas(); excess)
        {
            result = toQuantity(protocol::fakeExponential(u256{1}, *excess, u256{fraction}));
        }
    }
    buildJsonContent(result, response);
    co_return;
}

task::Task<void> EthEndpoint::feeHistory(const Json::Value& request, Json::Value& response)
{
    // params: blockCount(QTY), newestBlock(QTY|TAG), rewardPercentiles(FLOAT[], optional)
    auto& ledger = *m_nodeService->ledger();
    // Ethereum/OP lane only: the legacy FISCO lane has no EIP-1559 fee semantics to history.
    // The gate hands back the version it read, so the lane decision and the next-base-fee
    // projection below cannot be made from two different reads.
    auto const executorVersion = co_await requireEthereumLane(ledger, "eth_feeHistory");
    auto const& countJson = request[0U];
    auto const blockCount = countJson.isUInt64() ?
                                std::optional(countJson.asUInt64()) :
                                bcos::safeFromQuantity(std::string(toView(countJson)));
    if (!blockCount)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "invalid blockCount"));
    }
    auto const& percentileJson = request[2U];
    // geth maxQueryLimit: at most 100 percentiles (each row is computed for up to 1024 blocks).
    if ((!percentileJson.isNull() && !percentileJson.isArray()) || percentileJson.size() > 100)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "invalid reward percentiles"));
    }
    std::vector<double> percentiles;
    for (auto const& entry : percentileJson)
    {
        // geth errInvalidPercentile: each in [0, 100], strictly increasing.
        if (!entry.isNumeric() || entry.asDouble() < 0 || entry.asDouble() > 100 ||
            (!percentiles.empty() && entry.asDouble() <= percentiles.back()))
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "invalid reward percentile"));
        }
        percentiles.push_back(entry.asDouble());
    }
    auto const blockTag = toView(request[1U]);
    std::optional<HeadReadView> view;
    protocol::BlockNumber newest = 0;
    protocol::BlockNumber head = 0;
    if (auto const& reader = m_nodeService->opCanonicalReader())
    {
        view = co_await reader->captureHeadView();
        newest = co_await blockNumberInView(blockTag, *view);
        head = view->head;
    }
    else
    {
        std::tie(newest, head) = co_await getBlockNumberAndHeadByTag(blockTag);
    }
    FeeHistoryBlockSource const blockSource = [&ledger, &view](
                                                  protocol::BlockNumber number, int32_t flags) {
        if (view)
        {
            return blockInView(*view, number, flags);
        }
        return ledger::getBlockData(ledger, number, flags);
    };
    // The same two blob-schedule sources eth_blobBaseFee resolves from (its
    // ledgerConfig->blobSchedule() / evmcRevision()), so the two endpoints cannot disagree about
    // the blob base fee of the same block.
    auto const ledgerConfig = co_await ledger::getLedgerConfig(ledger);
    Json::Value result = co_await buildOpFeeHistory(blockSource, newest, head, *blockCount,
        percentiles, isOpStackLane(executorVersion), m_nodeService->blobForkTimes(),
        ledgerConfig->blobSchedule(), ledgerConfig->evmcRevision());
    buildJsonContent(result, response);
}

task::Task<void> EthEndpoint::getBlockReceipts(const Json::Value& request, Json::Value& response)
{
    // Result: receipts in block order, or null for an unknown block.
    auto const ledger = m_nodeService->ledger();
    auto const executorVersion = co_await requireEthereumLane(*ledger, "eth_getBlockReceipts");
    auto const isEthereum = executorVersion == ledger::ETHEREUM_EXECUTOR_VERSION;
    auto const& selector = request[0U];
    auto const blockId = toView(selector);
    protocol::Block::Ptr window;
    protocol::BlockNumber number = 0;
    protocol::BlockNumber head = 0;
    try
    {
        if (selector.isObject())
        {
            auto selected =
                co_await selectStateBlock(selector, nullptr, BlockReadPurpose::Receipts);
            window = std::move(selected.state.block);
            number = selected.number;
        }
        else
        {
            if (isBlockHashString(blockId) && bcos::isHexString(std::string(blockId)))
            {
                auto const hash = crypto::HashType(blockId, crypto::HashType::FromHex);
                window = co_await unfinalizedBlockByHash(hash, c_receiptBlockFlags);
            }
            if (window)
            {
                number = window->blockHeader()->number();
            }
            else
            {
                std::optional<HeadReadView> selected;
                std::tie(number, head) = co_await getBlockNumberAndHeadByTag(blockId, &selected);
                if (selected && number >= 0 && number <= head)
                {
                    window = co_await blockInView(*selected, number, c_receiptBlockFlags);
                }
            }
        }
    }
    catch (JsonRpcException const& e)
    {
        if (!isBlockNotFound(e))
        {
            throw;
        }
        number = -1;
    }
    // geth: null for a block this node does not have; any other failure is an error.
    Json::Value result = Json::nullValue;
    if (window)
    {
        // The hash and positions come from the same block as the transactions and receipts.
        result = Json::arrayValue;
        auto const blockHash = bcos::protocol::canonicalBlockHash(*window->blockHeader());
        std::optional<u256> ethBlockBaseFee;
        if (isEthereum)
        {
            ethBlockBaseFee = protocol::blockBaseFee(*window->blockHeader());
        }
        protocol::stampReceiptBlockPositions(*window);
        auto transactions = window->transactions();
        auto receipts = window->receipts();
        if (transactions.size() != receipts.size())
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InternalError,
                "Mismatched transaction and receipt counts in block " + std::to_string(number)));
        }
        for (std::size_t i = 0; i < transactions.size(); ++i)
        {
            // Lvalue holders: combineReceiptResponse takes the logs out of the receipt
            // (takeLogEntries), which needs the holder's mutable dereference.
            auto receipt = receipts[i];
            auto transaction = transactions[i];
            Json::Value entry = Json::objectValue;
            combineReceiptResponse(
                entry, *receipt, *transaction, blockHash, isEthereum, ethBlockBaseFee);
            result.append(std::move(entry));
        }
    }
    else if (number >= 0 && number <= head)
    {
        result = Json::arrayValue;
        // Two reads for the whole block: the block (ordered transaction hashes, receipts) and then
        // the transaction bodies in one batch, instead of receiptJson per transaction (each of
        // which would reload the block). The per-transaction body is fetched by hash rather than
        // taken from the block's own transaction view, which is the contract every ledger
        // implementation here satisfies. Positions are derived once, before the zip. Ethereum
        // also reads HEADER for the price of receipts without a stored price.
        auto const flags = ledger::TRANSACTIONS_HASH | ledger::RECEIPTS;
        auto block = co_await ledger::getBlockData(
            *ledger, number, isEthereum ? flags | ledger::HEADER : flags);
        if (!block) [[unlikely]]
        {
            buildJsonContent(result, response);
            co_return;
        }
        protocol::stampReceiptBlockPositions(*block);
        auto hashList = std::make_shared<crypto::HashList>();
        auto metas = block->transactionMetaDatas();  // not const-iterable
        for (auto const& meta : metas)
        {
            hashList->push_back(meta->hash());
        }
        auto const txs = co_await ledger::getTransactions(*ledger, hashList);
        // Fail closed on a count mismatch, the same shape debug_getRawReceipts uses: a short array
        // would be a wrong answer delivered as success on an endpoint whose contract is "one
        // receipt per transaction, in block order", and a client rebuilding the receipts trie from
        // it would get a different root with no way to tell truncation from corruption.
        if (!txs || txs->size() < block->receiptsSize()) [[unlikely]]
        {
            WEB3_LOG(WARNING) << LOG_DESC("eth_getBlockReceipts: block carries mismatched counts")
                              << LOG_KV("block", number)
                              << LOG_KV("receipts", block->receiptsSize())
                              << LOG_KV("transactions", txs ? txs->size() : 0);
            BOOST_THROW_EXCEPTION(JsonRpcException(
                InternalError, "Block " + std::to_string(number) + " carries " +
                                   std::to_string(block->receiptsSize()) + " receipts but " +
                                   std::to_string(txs ? txs->size() : 0) + " transactions"));
        }
        std::optional<u256> ethBlockBaseFee;
        auto const blockHash = co_await ledger::getBlockHash(*ledger, number);
        if (isEthereum)
        {
            auto const header = block->blockHeader();
            if (!header)
            {
                BOOST_THROW_EXCEPTION(
                    JsonRpcException(InternalError, "Missing Ethereum receipt block header"));
            }
            if (isBlockHashString(blockId) &&
                blockHash != crypto::HashType(blockId, crypto::HashType::FromHex))
            {
                result = Json::nullValue;
                buildJsonContent(result, response);
                co_return;
            }
            if (protocol::canonicalBlockHash(*header) != blockHash)
            {
                BOOST_THROW_EXCEPTION(JsonRpcException(
                    InternalError, "Ethereum block changed while reading receipts"));
            }
            ethBlockBaseFee = protocol::blockBaseFee(*header);
        }
        std::size_t index = 0;
        for (auto receipt : block->receipts())
        {
            Json::Value item = Json::objectValue;
            combineReceiptResponse(item, *receipt, *txs->at(index), blockHash,
                m_nodeService->executorVersion() == ledger::ETHEREUM_EXECUTOR_VERSION,
                ethBlockBaseFee);
            result.append(std::move(item));
            ++index;
        }
    }
    buildJsonContent(result, response);
}

task::Task<std::vector<txpool::PooledTransaction>> EthEndpoint::pooledTransactions(
    std::string_view method)
{
    co_await requireEthereumLane(*m_nodeService->ledger(), method);
    auto* memPool = m_nodeService->memPool();
    if (memPool == nullptr)
    {
        co_return {};
    }
    // Account nonces at the latest canonical state classify sealable transactions and hide
    // those retained for rewind. On OP this includes the canonical unfinalized window.
    auto const state = co_await latestStateStorage();
    if (!state) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InternalError, "No state storage on this node"));
    }
    co_return memPool->snapshotPendingQueued(*state);
}

task::Task<void> EthEndpoint::txpoolStatus(const Json::Value&, Json::Value& response)
{
    // result: {pending: QTY, queued: QTY} (geth txpool_status)
    auto const pooled = co_await pooledTransactions("txpool_status");
    auto const pending = std::ranges::count_if(pooled, &txpool::PooledTransaction::pending);
    Json::Value result = Json::objectValue;
    result["pending"] = toQuantity(pending);
    result["queued"] = toQuantity(pooled.size() - pending);
    buildJsonContent(result, response);
}

task::Task<void> EthEndpoint::txpoolContent(const Json::Value&, Json::Value& response)
{
    // result: {pending: {sender: {nonce(decimal): TX}}, queued: {...}} (geth txpool_content).
    // TX is eth_getTransactionByHash's shape with the block fields null, as for a pending tx.
    Json::Value result = Json::objectValue;
    result["pending"] = Json::objectValue;
    result["queued"] = Json::objectValue;
    auto const pooled = co_await pooledTransactions("txpool_content");
    for (auto const& pooledTx : pooled)
    {
        auto tx = pendingTransactionJson(*pooledTx.transaction);
        auto const sender = tx["from"].asString();
        result[pooledTx.pending ? "pending" : "queued"][sender][std::to_string(pooledTx.nonce)] =
            std::move(tx);
    }
    buildJsonContent(result, response);
}


/// eth_getProof custom error code (spec §5.9): both request-level proof failures — dormant
/// account and unknown/uncommitted state root — map to -32004; the message distinguishes them.
constexpr int32_t EthGetProofUnavailable = -32004;

task::Task<void> EthEndpoint::getProof(const Json::Value& request, Json::Value& response)
{
    // params: address(DATA 20B), storageKeys(DATA[] of 32B), block selector (QTY|TAG|HASH|OBJECT)
    // result: {address, balance, nonce, codeHash, storageHash, accountProof[], storageProof[]}
    Address address;
    try
    {
        address = Address(toView(request[0U]), Address::FromHex, Address::AlignRight);
    }
    catch (...)
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid address"));
    }
    auto const& keysJson = request[1U];
    if (!keysJson.isNull() && !keysJson.isArray())
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "storageKeys must be an array"));
    }
    std::vector<h256> slots;
    slots.reserve(keysJson.size());
    for (auto const& key : keysJson)
    {
        try
        {
            slots.emplace_back(toView(key), h256::FromHex, h256::AlignRight);
        }
        catch (...)
        {
            BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Invalid storage key"));
        }
    }
    auto const& selector = request[2U];
    auto const blockTag = toView(selector);
    if (!selector.isObject() && blockTag.empty())
    {
        // Proofs require an explicit block. The legacy tag resolver would use latest here.
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Unsupported block parameter"));
    }
    protocol::BlockNumber blockNumber = 0;
    protocol::BlockNumber head = 0;
    StateReadContext context;
    auto const ledger = m_nodeService->ledger();
    if (selector.isObject())
    {
        // kona-host sends a hash object. Keep its selected trie and canonicality check together.
        auto state = co_await selectStateBlock(selector);
        blockNumber = state.number;
        head = state.head;
        context = std::move(state.state);
    }
    else if (auto const& reader = m_nodeService->opCanonicalReader())
    {
        std::optional<engine::OpCanonicalReader::WindowBlockView> selected;
        if (isBlockHashString(blockTag))
        {
            if (!bcos::isHexString(std::string(blockTag)))
            {
                BOOST_THROW_EXCEPTION(
                    JsonRpcException(InvalidParams, "Invalid block hash: not hexadecimal"));
            }
            // The requested hash may refer to a retained sibling. Pin that block's layers
            // before decoding its header so a concurrent finalize cannot change its trie.
            auto const hash = crypto::HashType(blockTag, crypto::HashType::FromHex);
            selected = co_await reader->captureWindowView(hash);
        }
        if (selected)
        {
            blockNumber = selected->number;
            context.block = co_await selected->window->block(blockNumber, ledger::HEADER);
            context.mptReader = selected->window->takeMptNodeReader();
            head = (co_await reader->head()).number;
        }
        else
        {
            auto view = co_await reader->captureHeadView();
            blockNumber = co_await blockNumberInView(blockTag, view);
            head = view.head;
            if (blockNumber <= head)
            {
                context.block = co_await blockInView(view, blockNumber, ledger::HEADER);
                context.mptReader = view.window->takeMptNodeReader();
            }
        }
    }
    else
    {
        std::tie(blockNumber, head) = co_await getBlockNumberAndHeadByTag(blockTag);
        requireExecutionStateBlock(*m_nodeService, blockNumber, head);
        context = co_await stateReadContext(blockNumber);
    }
    if (c_fileLogLevel == TRACE)
    {
        WEB3_LOG(TRACE) << "eth_getProof" << LOG_KV("address", address.hexPrefixed())
                        << LOG_KV("slotCount", slots.size())
                        << LOG_KV("blockTag", printJson(selector))
                        << LOG_KV("blockNumber", blockNumber);
    }

    auto const& [block, mptReader, _] = context;
    if (!block || !block->blockHeader()) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InvalidParams, "Block not found"));
    }
    auto const stateRoot = block->blockHeader()->stateRoot();

    // The MPT node reader is wired by the AIR initializer (AirNodeInitializer); unset means
    // this node has no local path to MPT node rows (e.g. a tars-built NodeService) — a
    // deployment matter, hence -32603 rather than -32004.
    if (!mptReader) [[unlikely]]
    {
        BOOST_THROW_EXCEPTION(JsonRpcException(InternalError, "MPT not enabled on this node"));
    }

    // The exclusion-vs-cold-slot distinction is lane-driven (spec §5.9): only on the
    // Ethereum lane (executor_version >= ETHEREUM_EXECUTOR_VERSION, scenario B) are the
    // storage tries complete, making an
    // exclusion walk a provable zero. Otherwise (scenario A) the trie omits slots never
    // written after MPT activation, and generateProof marks such slots inMPT=false instead
    // of emitting a lying value-0 exclusion proof. Single-row read (one SYS_CONFIG row,
    // same helper as resolveHistoricalMptContext); degrades to false (honest scenario-A
    // behavior) on fetch failure.
    auto const fullTrie =
        co_await executorVersionAt(*ledger, blockNumber) >= bcos::ledger::ETHEREUM_EXECUTOR_VERSION;

    auto result = co_await mapPrunedMptWalk(ledger::mpt::generateProof(*mptReader, stateRoot,
                                                address, std::span<h256 const>(slots), fullTrie),
        blockNumber, head, m_nodeService->mptPruneWindow());
    if (auto const* errorCode = std::get_if<ledger::mpt::ProofErrorCode>(&result))
    {
        std::string message;
        if (*errorCode == ledger::mpt::ProofErrorCode::AccountNotInMPT)
        {
            message = "Account not in trie (dormant in scenario A)";
        }
        else
        {
            // BlockNotCommitted: same wording rules as the other five endpoints' root probe —
            // a pre-activation block never had an MPT root, so don't claim pruning. The extra
            // lane read is paid only on this error path.
            auto const mptActive = co_await mptStateRootExpectedAt(*ledger, blockNumber);
            message = stateRootMissingMessage(
                blockNumber, head, m_nodeService->mptPruneWindow(), mptActive);
        }
        BOOST_THROW_EXCEPTION(JsonRpcException(EthGetProofUnavailable, message));
    }
    auto& proof = std::get<ledger::mpt::EIP1186Proof>(result);

    Json::Value output = Json::objectValue;
    output["address"] = address.hexPrefixed();
    output["balance"] = toQuantity(proof.balance);
    output["nonce"] = toQuantity(proof.nonce);
    output["codeHash"] = proof.codeHash.hexPrefixed();
    output["storageHash"] = proof.storageHash.hexPrefixed();
    Json::Value accountProof = Json::arrayValue;
    for (auto const& node : proof.accountProof)
    {
        accountProof.append(toHexStringWithPrefix(node));
    }
    output["accountProof"] = std::move(accountProof);
    Json::Value storageProof = Json::arrayValue;
    auto const addressHex = address.hex();  // ledger::getStorageAt's shape: lowercase, unprefixed
    for (auto& entry : proof.storageProof)
    {
        Json::Value entryJson = Json::objectValue;
        entryJson["key"] = entry.key.hexPrefixed();
        if (!entry.inMPT)
        {
            if (selector.isObject())
            {
                BOOST_THROW_EXCEPTION(JsonRpcException(
                    EthGetProofUnavailable, "Slot not in trie (dormant in scenario A)"));
            }
            // SlotNotInMPT (spec §5.9): the slot is absent from the scenario-A storage trie, so
            // no Merkle proof exists — "value" is the authoritative flat-KV truth, "proof" the
            // empty array. Forward the resolved blockNumber (not a hardcoded 0 like the other
            // Web3 flat reads): unlike them, this endpoint's Merkle half DOES honor blockTag —
            // it proves against the requested block's stateRoot — so the flat half must target
            // the same block. Ledger::getStorageAt ignores the argument today and serves
            // latest-committed state; passing it keeps this call site correct once historical
            // flat reads land, instead of silently staying latest-only. Unset slot reads as
            // zero.
            std::string quantity = "0x0";
            if (auto const flat = co_await ledger::getStorageAt(
                    *ledger, addressHex, entry.key.toRawString(), blockNumber);
                flat.has_value())
            {
                quantity = toQuantity(flat.value().get());
            }
            entryJson["value"] = std::move(quantity);
            entryJson["proof"] = Json::arrayValue;
            entryJson["inMPT"] = false;
            storageProof.append(std::move(entryJson));
            continue;
        }
        // The trie leaf stores RLP(big-endian-trimmed slot value); EIP-1186 "value" is the
        // slot's QUANTITY. Strip the RLP string header to recover the payload bytes and render
        // them as a quantity — 0x0 when the slot is absent (empty leaf value).
        bcos::bytes payload;
        if (!entry.value.empty())
        {
            auto valueRef = bcos::ref(entry.value);
            if (auto decodeResult = codec::rlp::tryDecode(valueRef, payload); !decodeResult)
                [[unlikely]]
            {
                BOOST_THROW_EXCEPTION(JsonRpcException(
                    InternalError, "Malformed storage leaf RLP: " + decodeResult.error().message));
            }
        }
        entryJson["value"] = toQuantity(payload);
        Json::Value proofJson = Json::arrayValue;
        for (auto const& node : entry.proof)
        {
            proofJson.append(toHexStringWithPrefix(node));
        }
        entryJson["proof"] = std::move(proofJson);
        entryJson["inMPT"] = true;
        storageProof.append(std::move(entryJson));
    }
    output["storageProof"] = std::move(storageProof);
    buildJsonContent(output, response);
}

bcos::rpc::EthEndpoint::EthEndpoint(
    NodeService::Ptr nodeService, FilterSystem::Ptr filterSystem, bool syncTransaction)
  : m_nodeService(std::move(nodeService)),
    m_filterSystem(std::move(filterSystem)),
    m_syncTransaction(syncTransaction)
{}
