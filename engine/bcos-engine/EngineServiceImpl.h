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
 * @file EngineServiceImpl.h
 * @brief Engine API template still constructed by EngineServiceInitializer.
 *
 * This extract adds Tracker / PayloadCache / engine_common beside the live
 * template. It does not cut production over: Initializer still instantiates
 * EngineServiceImpl. EthEngineService / OpEngineService are later PRs.
 */

#pragma once

#include "EngineMPTStateRoot.h"
#include "EngineServiceCommon.h"
#include "EngineStorageCommit.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-framework/engine/EngineService.h"
#include "bcos-framework/engine/Errors.h"
#include "bcos-framework/engine/Types.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/ledger/LedgerConfigState.h"
#include "bcos-framework/protocol/BlockFactory.h"
#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-framework/protocol/Transaction.h"
#include "bcos-framework/transaction-executor/TransactionExecutor.h"
#include "bcos-framework/transaction-scheduler/TransactionScheduler.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-task/Mutex.h"
#include "bcos-task/Task.h"
#include "bcos-utilities/Bloom.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/DataConvertUtility.h"
#include "bcos-utilities/Exceptions.h"
#include "bcos-utilities/FixedBytes.h"
#include "bcos-utilities/LogStream.h"
#include <bcos-framework/storage2/MultiLayerStorage.h>
#include <bcos-ledger/mpt/CommitObserver.h>
#include <bcos-ledger/mpt/Constants.h>
#include <bcos-ledger/mpt/EthTrieRoots.h>
#include <bcos-tars-protocol/protocol/Web3RawTransaction.h>
#include <bcos-transaction-scheduler/StorageChainViews.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <range/v3/view/indirect.hpp>
#include <ranges>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace bcos::engine
{
// UnsupportedEngineApiVersion / UnknownPayload / IncompatiblePayloadVersion live in
// Types.h. Forkchoice / payload-attribute errors live in Errors.h so EngineErrorMapper
// can dynamic_cast them (a local DERIVE would be a different type).
DERIVE_BCOS_EXCEPTION(GlobalStateStorageNotConfigured);

namespace detail
{
/// Impl-only helpers. Defined here so TUs that instantiate EngineServiceImpl
/// (e.g. test-transaction-scheduler) compile against the header. Production
/// validators live in engine_common.
inline std::string encodePayloadSequence(std::uint64_t value)
{
    return bcos::toHex(value, "0x");
}

inline bcos::h256 syntheticHash(std::string_view seed)
{
    constexpr std::size_t hashBytes = 32;
    std::string hex = "0x";
    hex.reserve((hashBytes * 2) + 2);
    auto payload = seed.substr(seed.rfind('x') + 1);
    while (hex.size() < ((hashBytes * 2) + 2))
    {
        hex.append(payload.begin(), payload.end());
    }
    hex.resize((hashBytes * 2) + 2);
    return bcos::h256(bcos::fromHex(hex));
}

/// Encodes the OP-Stack block-header extraData from the CL-supplied payload attributes.
/// Attribute presence is the fork signal (op-node sends eip1559Params iff Holocene is
/// active, and minBaseFee iff Jovian is active — op-node/rollup/attributes/
/// engine_consolidate.go checkExtraDataParamsMatch): no eip1559Params -> empty
/// (pre-Holocene), eip1559Params only -> 9-byte Holocene form, eip1559Params +
/// minBaseFee -> 17-byte Jovian form (op-core/eip1559/eip1559.go
/// EncodeHoloceneExtraData / EncodeJovianExtraData). Requires attributes that passed
/// validatePayloadAttributes (8-byte params, Holocene 1559 pairing).
bcos::bytes encodeOptimismExtraData(const PayloadAttributes& payloadAttributes);

std::optional<std::string> validateExecutionPayload(
    const ExecutionPayload& executionPayload, std::uint32_t version, bool allowBlob);

std::optional<std::string> compareWithBuiltPayload(
    const ExecutionPayload& submitted, const ExecutionPayload& built);

// Map the chain's EVM revision (the per-block fork schedule from ledger config, i.e. the
// geth config.LatestFork(timestamp) analog) to the Ethereum fork era the block header is
// hashed as. The header fork must come from the CHAIN, not from the Engine API method
// version — a CL/op-geth verifier recomputes the header hash from the chain's fork rules,
// so a method-version-derived era would disagree with it once the API window and the chain
// progress independently.
bcos::protocol::EthBlockVersion ethBlockVersionFor(evmc_revision rev);

// Fill the Ethereum header fields on a locally built header, mark it as an Eth header
// (setEthBlockVersion), and compute + inject its RLP hash. Throws on validation/hash failure.
// @p forkVersion is the era the header is hashed as, derived from the chain's EVM revision
// (see ethBlockVersionFor); it drives which fork-gated fields the header carries.
// PRECONDITION: when forkVersion >= CANCUN, @p payload must carry blobGasUsed,
// excessBlobGas and @p parentBeaconBlockRoot must be engaged (this function uses .value()
// on them and would throw std::bad_optional_access otherwise). buildPayload guarantees the
// precondition under the same forkVersion-derived gate; a direct caller must too.
void finalizeEthBlockHeader(bcos::protocol::BlockHeader& header, const ExecutionPayload& payload,
    std::optional<bcos::h256> parentBeaconBlockRoot, bcos::protocol::EthBlockVersion forkVersion,
    std::optional<bcos::h256> withdrawalsRoot);
std::optional<bcos::protocol::EthBlockVersion> ethBlockVersionForBlock(
    ledger::LedgerConfig const& ledgerConfig, bcos::protocol::BlockNumber blockNumber);
}  // namespace detail

template <class MemPoolType, class GlobalStateStorageType, class ExecutorType, class SchedulerType>
    requires executor_v1::TransactionExecutor<ExecutorType,
                 typename GlobalStateStorageType::ViewType> &&
             scheduler_v1::TransactionScheduler<SchedulerType,
                 typename GlobalStateStorageType::ViewType, ExecutorType,
                 std::vector<protocol::Transaction::Ptr>>
class EngineServiceImpl
{
public:
    using ViewType = typename GlobalStateStorageType::ViewType;

    /// @param ledgerConfigState the process-wide configuration snapshot transaction admission
    /// reads, republished from buildPayload, where the configuration for the block about to be
    /// built is read anyway. In this mode nothing else republishes it: MultiVersionScheduler is
    /// the hook for the txpool/consensus path, and block production here does not go through
    /// it. A node that only executes externally built payloads never calls buildPayload, so
    /// its snapshot stays at the boot read; its mempool RPC still admits against that
    /// snapshot, into a pool nothing seals on such a node. Null in the tests and in any
    /// wiring that has no admission to serve.
    EngineServiceImpl(MemPoolType& memPool, GlobalStateStorageType& globalStateStorage,
        ExecutorType& executor, SchedulerType& scheduler,
        bcos::protocol::BlockFactory::Ptr blockFactory,
        bcos::ledger::LedgerInterface::Ptr ledger = nullptr,
        bcos::ledger::LedgerConfigState::Ptr ledgerConfigState = nullptr,
        std::shared_ptr<ledger::mpt::CommitObserver> commitObserver = nullptr)
      : m_memPool(std::ref(memPool)),
        m_globalStateStorage(std::ref(globalStateStorage)),
        m_executor(std::ref(executor)),
        m_scheduler(std::ref(scheduler)),
        m_blockFactory(std::move(blockFactory)),
        m_ledger(std::move(ledger)),
        m_ledgerConfigState(std::move(ledgerConfigState)),
        m_commitObserver(commitObserver ? std::move(commitObserver) :
                                          std::make_shared<ledger::mpt::NoopCommitObserver>())
    {
        if (!m_blockFactory)
        {
            BOOST_THROW_EXCEPTION(std::invalid_argument{"blockFactory must not be null"});
        }
    }
    ~EngineServiceImpl() = default;
    EngineServiceImpl(const EngineServiceImpl&) = delete;
    EngineServiceImpl(EngineServiceImpl&&) = delete;
    EngineServiceImpl& operator=(const EngineServiceImpl&) = delete;
    EngineServiceImpl& operator=(EngineServiceImpl&&) = delete;

    bcos::task::Task<std::vector<std::string>> exchangeCapabilities(
        std::vector<std::string> remoteCapabilities)
    {
        (void)remoteCapabilities;
        co_return engine_common::supportedCapabilities();
    }

    bcos::task::Task<ForkchoiceUpdatedResult> updateForkchoice(
        const ForkchoiceState& forkchoiceState, const PayloadAttributes* payloadAttributes,
        std::uint32_t version)
    {
        if (!isForkchoiceVersionSupported(version))
        {
            BOOST_THROW_EXCEPTION(UnsupportedEngineApiVersion{}
                                  << bcos::errinfo_comment{"Unsupported Engine API version"});
        }
        std::vector<bcos::bytes> decodedForcedTxs;
        if (payloadAttributes != nullptr)
        {
            if (auto validationError = engine_common::validatePayloadAttributes(
                    *payloadAttributes, version, &decodedForcedTxs);
                validationError.has_value())
            {
                ForkchoiceUpdatedResult result{
                    .payloadStatus = engine_common::makeStatus(
                        PayloadValidationStatus::Invalid, std::nullopt, validationError),
                    .payloadId = std::nullopt,
                };
                co_return result;
            }
        }

        auto headView = co_await scheduler_v1::viewAtParent(
            m_globalStateStorage.get(), forkchoiceState.headBlockHash);
        if (!headView)
        {
            co_return ForkchoiceUpdatedResult{
                .payloadStatus = engine_common::makeStatus(
                    PayloadValidationStatus::Syncing, std::nullopt, std::nullopt),
                .payloadId = std::nullopt,
            };
        }
        auto view = std::move(*headView);
        auto headBlockNumber = co_await bcos::ledger::getBlockNumber(
            view, forkchoiceState.headBlockHash, bcos::ledger::fromStorage);
        auto safeBlockNumber = co_await bcos::ledger::getBlockNumber(
            view, forkchoiceState.safeBlockHash, bcos::ledger::fromStorage);
        auto finalizedBlockNumber = co_await bcos::ledger::getBlockNumber(
            view, forkchoiceState.finalizedBlockHash, bcos::ledger::fromStorage);

        if (!headBlockNumber.has_value() || !safeBlockNumber.has_value() ||
            !finalizedBlockNumber.has_value())
        {
            ForkchoiceUpdatedResult result{
                .payloadStatus = engine_common::makeStatus(
                    PayloadValidationStatus::Syncing, std::nullopt, std::nullopt),
                .payloadId = std::nullopt,
            };
            co_return result;
        }
        if (*safeBlockNumber > *headBlockNumber)
        {
            BOOST_THROW_EXCEPTION(
                InvalidForkchoiceState{} << bcos::errinfo_comment{
                    "Forkchoice safe block number must not exceed head block number"});
        }
        if (*finalizedBlockNumber > *headBlockNumber)
        {
            BOOST_THROW_EXCEPTION(
                InvalidForkchoiceState{} << bcos::errinfo_comment{
                    "Forkchoice finalized block number must not exceed head block number"});
        }
        if (*finalizedBlockNumber > *safeBlockNumber)
        {
            BOOST_THROW_EXCEPTION(
                InvalidForkchoiceState{} << bcos::errinfo_comment{
                    "Forkchoice finalized block number must not exceed safe block number"});
        }

        // Phase 1: Validate and update tracked block state under lock.
        // The lock is released before any co_await to avoid holding a mutex
        // across a coroutine suspension point (which is UB under POSIX).
        {
            std::unique_lock lock(x_state);
            if (m_trackedHeadBlock.has_value())
            {
                auto const& trackedHeadBlock = *m_trackedHeadBlock;
                if (*headBlockNumber < trackedHeadBlock.blockNumber)
                {
                    ForkchoiceUpdatedResult result{
                        .payloadStatus = engine_common::makeStatus(PayloadValidationStatus::Valid,
                            forkchoiceState.headBlockHash, std::nullopt),
                        .payloadId = std::nullopt,
                    };
                    co_return result;
                }
                if (*headBlockNumber == trackedHeadBlock.blockNumber)
                {
                    if (forkchoiceState.headBlockHash != trackedHeadBlock.hash)
                    {
                        BOOST_THROW_EXCEPTION(
                            InvalidForkchoiceState{} << bcos::errinfo_comment{
                                "Forkchoice head block hash conflicts with tracked block number"});
                    }
                }
                else if (*headBlockNumber != trackedHeadBlock.blockNumber + 1)
                {
                    BOOST_THROW_EXCEPTION(
                        InvalidForkchoiceState{} << bcos::errinfo_comment{
                            "Forkchoice head block number must increase by exactly 1"});
                }
            }

            m_forkchoiceState = forkchoiceState;
            m_trackedHeadBlock = TrackedHeadBlock{
                .hash = forkchoiceState.headBlockHash,
                .blockNumber = *headBlockNumber,
            };
            updateTrackedBlockNumbers(safeBlockNumber, finalizedBlockNumber);
        }  // Lock released here — safe to co_await below.

        ForkchoiceUpdatedResult result{
            .payloadStatus = engine_common::makeStatus(
                PayloadValidationStatus::Valid, forkchoiceState.headBlockHash, std::nullopt),
            .payloadId = std::nullopt,
        };
        if (payloadAttributes == nullptr)
        {
            co_return result;
        }

        // Mempool operations run without lock — they only depend on the state, not on x_state.
        // Step 1: Remove stale/tainted transactions from mempool (cleans tx with nonce < state
        // nonce).
        // Step 2: Seal valid transactions (in nonce order, with nonce verification) directly on
        // the executed view. Both MemPoolImpl::remove() and MemPoolImpl::seal() are read-only
        // with respect to the given view: remove() only erases the mempool's own container, and
        // seal() only reads the sender's current nonce to pick the gapless executable prefix. It
        // deliberately does NOT advance the nonce in the view — the authoritative nonce advance
        // happens during execution itself (evmone), matching how geth's legacypool and reth's
        // best_transactions() select block transactions without touching state. Sealing on the
        // executed view is therefore safe: evmone validates tx.nonce >= state.nonce, and the
        // state nonce here is still the committed one.
        std::vector<protocol::Transaction::Ptr> sealedTxs;
        view.newMutable();
        // noTxPool=true (OP Stack): the payload must not take any transaction from the
        // pool — it contains exactly the forced transaction list (possibly none). Skip
        // both pool hygiene and sealing; forced transactions are prepended in
        // buildPayload.
        if (!payloadAttributes->noTxPool.value_or(false))
        {
            m_memPool.get().remove(view);
            // The pool fills what the forced envelopes leave of the tx_gas_limit row the
            // header will carry (buildPayload prepends them). This lane carries forced
            // entries raw-only and never executes them; their gas is debited anyway so the
            // two v1 services build the same shape. allowDeposit=true: this lane admits
            // 0x7e envelopes in payloadAttributes.transactions.
            auto const blockGasLimit = co_await engine_common::legacyBlockGasLimit(
                view, *headBlockNumber, *m_blockFactory);
            m_memPool.get().seal(
                engine_common::poolGasBudget(blockGasLimit, decodedForcedTxs,
                    *m_blockFactory->cryptoSuite()->hashImpl(), /*allowDeposit=*/true),
                view, std::back_inserter(sealedTxs));
        }

        // Step 3: Build the payload on the executed view (already mutable above).
        auto payloadId = nextPayloadID();
        auto nextBlockNumber = *headBlockNumber + 1;
        auto built = co_await buildPayload(forkchoiceState, *payloadAttributes, payloadId, version,
            nextBlockNumber, std::move(sealedTxs), view, std::move(decodedForcedTxs));
        PayloadEntry entry{
            .version = version,
            .executionPayload = std::move(built.executionPayload),
            .blockValue = 0,
            .blobsBundle = std::nullopt,
            .shouldOverrideBuilder = false,
            .parentBeaconBlockRoot = payloadAttributes->parentBeaconBlockRoot,
            .view = std::make_shared<ViewType>(std::move(view)),
            .header = std::move(built.header),
            .receipts = std::move(built.receipts),
            .mptDelta = std::move(built.mptDelta),
        };
        if (version == static_cast<std::uint32_t>(ApiVersion::V3))
        {
            entry.blobsBundle = BlobsBundleV1{};
        }

        // Re-acquire lock to publish the built payload to the cache.
        {
            std::unique_lock lock(x_state);
            m_blockHashToPayloadId[entry.executionPayload.blockHash] = payloadId;
            m_payloadCache[payloadId] = std::move(entry);
            // Bound the payload cache at insert time. A payload is only read between
            // updateForkchoice / getPayload and newPayload; the single-node driver can skip
            // newPayload entirely (empty block with produce_empty_blocks=false — the EEST
            // configuration — or getPayload returning null), and an external CL may abandon
            // a requested payload. None of those reach handleNewPayload's eviction, so
            // without a bound here each skipped tick would retain a live storage fork (the
            // PayloadEntry::view) plus the block's transactions forever.
            m_payloadOrder.push_back(payloadId);
            while (m_payloadOrder.size() > c_maxPayloadEntries)
            {
                auto const evictedId = m_payloadOrder.front();
                m_payloadOrder.pop_front();
                m_payloadCache.erase(evictedId);
                std::erase_if(
                    m_blockHashToPayloadId, [&](auto const& kv) { return kv.second == evictedId; });
            }
        }
        result.payloadId = payloadId;
        co_return result;
    }

    bcos::task::Task<GetPayloadResult> getPayload(const PayloadID& payloadId, std::uint32_t version)
    {
        co_return handleGetPayload(payloadId, version);
    }

    bcos::task::Task<PayloadStatus> newPayload(
        const NewPayloadRequest& request, std::uint32_t version)
    {
        co_return co_await handleNewPayload(request, version);
    }

    std::optional<bcos::protocol::BlockNumber> getSafeBlockNumber() const
    {
        std::shared_lock lock(x_state);
        return m_safeBlockNumber;
    }

    std::optional<bcos::protocol::BlockNumber> getFinalizedBlockNumber() const
    {
        std::shared_lock lock(x_state);
        return m_finalizedBlockNumber;
    }

    std::optional<bcos::protocol::BlockNumber> getHeadBlockNumber() const
    {
        std::shared_lock lock(x_state);
        return m_trackedHeadBlock ? std::optional(m_trackedHeadBlock->blockNumber) : std::nullopt;
    }

private:
    // TrackedHeadBlock comes from EngineServiceCommon.h (one shared definition).

    struct PayloadEntry
    {
        /// Engine API version of the forkchoiceUpdated that built this entry. newPayload
        /// keeps the locally built body and does not rewrite the version tag.
        std::uint32_t version = 0;
        ExecutionPayload executionPayload;
        u256 blockValue = 0;
        std::optional<BlobsBundleV1> blobsBundle;
        bool shouldOverrideBuilder = false;
        /// Beacon root the payload was built with (from PayloadAttributes).
        /// newPayload does not overwrite this from the CL request.
        std::optional<h256> parentBeaconBlockRoot;
        /// Never filled on this legacy lane: getPayloadV4+ reports the empty list.
        std::optional<std::vector<bytes>> executionRequests = std::nullopt;
        std::shared_ptr<ViewType> view;
        /// Built-block artifacts kept so newPayload() can persist the ledger block tables
        /// (SYS_NUMBER_2_HASH / SYS_HASH_2_NUMBER / SYS_NUMBER_2_BLOCK_HEADER /
        /// SYS_CURRENT_STATE / SYS_NUMBER_2_TXS / SYS_BLOCK_NUMBER_2_NONCES /
        /// SYS_HASH_2_RECEIPT / SYS_HASH_2_TX) via ledger::prewriteBlockToBuffer. Externally
        /// received payloads leave these null/empty.
        bcos::protocol::BlockHeader::Ptr header;
        std::vector<protocol::TransactionReceipt::Ptr> receipts;
        /// The block's MPT delta (null on the XOR-root path). newPayload hands it to the
        /// CommitObserver (MPT pruning) when the block commits; kept until the durable write
        /// succeeds, same rule as header/receipts, so a failed attempt's retry re-reads it.
        std::shared_ptr<const ledger::mpt::MPTDeltaLayer> mptDelta = nullptr;
    };

    /// Per-method Engine API version windows. forkchoiceUpdated tops out at V3 (the
    /// version Karst payload building runs on), newPayload at V4 (Isthmus payload with
    /// executionRequests), getPayload at V5 (Osaka response shape). The windows span V1
    /// up: adapting to Karst does not make the older versions incompatible at the window
    /// level. BUILDING a payload however requires an on-chain EVM revision and therefore
    /// executor_version >= 2 — buildPayload's fork/version gates reject a method version
    /// whose response shape the chain fork cannot fill, so an executor_version < 2 build of
    /// this service cannot build any payload.
    static bool isForkchoiceVersionSupported(std::uint32_t version)
    {
        return version >= static_cast<std::uint32_t>(ApiVersion::V1) &&
               version <= static_cast<std::uint32_t>(ApiVersion::V3);
    }

    static bool isNewPayloadVersionSupported(std::uint32_t version)
    {
        return version >= static_cast<std::uint32_t>(ApiVersion::V1) &&
               version <= static_cast<std::uint32_t>(ApiVersion::V4);
    }

    GetPayloadResult handleGetPayload(const PayloadID& payloadId, std::uint32_t version) const
    {
        if (!engine_common::isGetPayloadVersionSupported(version))
        {
            BOOST_THROW_EXCEPTION(UnsupportedEngineApiVersion{}
                                  << bcos::errinfo_comment{"Unsupported Engine API version"});
        }

        std::shared_lock lock(x_state);
        auto it = m_payloadCache.find(payloadId);
        if (it == m_payloadCache.end())
        {
            BOOST_THROW_EXCEPTION(UnknownPayload{} << bcos::errinfo_comment{"Unknown payload"});
        }
        engine_common::requireGetPayloadShape(it->second.version, it->second.executionPayload,
            it->second.parentBeaconBlockRoot, version);
        // PayloadEntry is held by value here; EngineTracker::getPayload uses shared storage.
        return engine_common::assembleGetPayloadData(it->second, version);
    }

    bcos::task::Task<PayloadStatus> handleNewPayload(
        const NewPayloadRequest& request, std::uint32_t version)
    {
        if (!isNewPayloadVersionSupported(version))
        {
            BOOST_THROW_EXCEPTION(UnsupportedEngineApiVersion{}
                                  << bcos::errinfo_comment{"Unsupported Engine API version"});
        }

        if (auto validationError =
                detail::validateExecutionPayload(request.executionPayload, version);
            validationError.has_value())
        {
            // validateExecutionPayload only checks shape/semantic rules — a failure
            // there is a malformed payload, never a blockHash mismatch (that path is
            // compareWithBuiltPayload's and returns InvalidBlockHash directly).
            co_return engine_common::makeStatus(
                PayloadValidationStatus::Invalid, std::nullopt, validationError);
        }
        if (version <= static_cast<std::uint32_t>(ApiVersion::V2) &&
            request.parentBeaconBlockRoot.has_value())
        {
            co_return engine_common::makeStatus(PayloadValidationStatus::Invalid, std::nullopt,
                std::string("parentBeaconBlockRoot is only valid for newPayloadV3 and later"));
        }
        if (version >= static_cast<std::uint32_t>(ApiVersion::V3) &&
            !request.parentBeaconBlockRoot.has_value())
        {
            co_return engine_common::makeStatus(PayloadValidationStatus::Invalid, std::nullopt,
                std::string(
                    "parentBeaconBlockRoot must be a 32-byte hash for newPayloadV3 and later"));
        }
        if (version >= static_cast<std::uint32_t>(ApiVersion::V3) &&
            !request.expectedBlobVersionedHashes.empty())
        {
            // op-geth checks expectedBlobVersionedHashes against the blob hashes carried by
            // the payload's OWN transactions and answers INVALID on any length or element
            // mismatch (beacon/engine/types.go:311-322, whose error reaches
            // eth/catalyst/api.go:867 api.invalid -> Status: engine.INVALID). No blob
            // sidecar lookup is involved, so "the EL cannot verify these" is not a state
            // this check can be in. L2 (Ecotone onwards) forbids blob transactions
            // entirely, so the payload side is always empty and any non-empty list is a
            // mismatch.
            //
            // There is deliberately no ACCEPTED escape. op-geth returns ACCEPTED from
            // exactly one place — "State not available, ignoring new payload",
            // eth/catalyst/api.go:904-907, the parent-block-known-but-state-missing case —
            // which on this stack is the parentKnown -> SYNCING branch below. Answering
            // ACCEPTED here (as the V3 path used to, whenever a payload carried
            // transactions but no blob hashes) neither validated nor stored the payload,
            // so the CL took the block as accepted while no later forkchoiceUpdated could
            // ever make it head.
            co_return engine_common::makeStatus(PayloadValidationStatus::Invalid, std::nullopt,
                std::string("expectedBlobVersionedHashes must be empty (L2 forbids blob "
                            "transactions)"));
        }
        if (version >= static_cast<std::uint32_t>(ApiVersion::V4))
        {
            // Present-but-empty, not "absent or empty": op-geth's NewPayloadV4 rejects a
            // nil executionRequests outright ("nil executionRequests post-prague",
            // eth/catalyst/api.go:755) and only then requires the list to be empty for
            // Isthmus. The RPC layer already enforces the fourth parameter, so accepting
            // nullopt here would give in-process callers a laxer contract than the wire.
            if (!request.executionRequests.has_value() || !request.executionRequests->empty())
            {
                co_return engine_common::makeStatus(PayloadValidationStatus::Invalid, std::nullopt,
                    std::string("executionRequests must be a present-but-empty list on this "
                                "chain"));
            }
        }

        PayloadID payloadId;

        // Commit I/O (ledger persist + state merge) is performed WITHOUT x_state held: a
        // POSIX mutex must not be locked across a coroutine suspension point, because the
        // resume can land on a different thread (the FCU path avoids the same hazard).
        // The locked region below only validates, resolves and prepares; the co_awaits
        // follow after the lock is released; the cache publish re-acquires it.
        bool persistLedger = false;
        // Set when this block still owns a state layer to attach or an attached node to retry.
        // A consumed artifact owns neither and must not finalize another block.
        bool stateLayerQueued = false;
        std::shared_ptr<ViewType> executedView;
        typename GlobalStateStorageType::MutableStorage prewriteStorage;
        protocol::Block::Ptr persistBlock;
        std::shared_ptr<protocol::ConstTransactions> blockTxs;
        // The committing block's MPT delta (null on the XOR-root path), borrowed from the
        // payload entry for the pruning hooks below; the entry keeps owning it until the
        // durable-write consume step, so a failed attempt's retry re-reads it there.
        std::shared_ptr<const ledger::mpt::MPTDeltaLayer> commitMptDelta;
        bool parentKnown = false;
        bool cacheHit = false;
        {
            std::unique_lock lock(x_state);
            parentKnown = request.executionPayload.parentHash == m_forkchoiceState.headBlockHash ||
                          m_blockHashToPayloadId.contains(request.executionPayload.parentHash);
            auto payloadIdIt = m_blockHashToPayloadId.find(request.executionPayload.blockHash);
            auto builtIt = (payloadIdIt == m_blockHashToPayloadId.end()) ?
                               m_payloadCache.end() :
                               m_payloadCache.find(payloadIdIt->second);
            cacheHit = parentKnown && builtIt != m_payloadCache.end();
            if (cacheHit)
            {
                payloadId = payloadIdIt->second;
            }
        }  // x_state released: the block-hash reconstruction below is O(total envelope bytes)
           // and must not hold the lock (the FCU/getPayload paths need it).

        if (!cacheHit)
        {
            // Hash the reconstructed header under the chain's per-block fork, not the
            // Engine API method version: V4 on a CANCUN block must not stamp
            // requestsHash (that answers INVALID_BLOCK_HASH for an honest payload).
            auto view = m_globalStateStorage.get().finalizedView();
            ledger::LedgerConfig missLedgerConfig;
            auto const blockNumber = request.executionPayload.blockNumber;
            auto const parentNumber = blockNumber > 0 ? blockNumber - 1 : 0;
            // Not caught: getLedgerConfig surfaces node-local faults — a corrupted persisted
            // consensus parameter (InvalidEVMCRevisionConfig / InvalidWeb3ChainIdConfig, or a
            // boost::bad_lexical_cast from another malformed SYS_CONFIG field applyLedgerConfig
            // parses) or a storage read fault — whose contract is to halt loudly, not to be
            // absorbed into SYNCING. Absorbing one would leave a node that cannot sync and no
            // reason why; the RPC layer turns the exception into -32603 with the diagnostic
            // instead. An era this node merely cannot resolve is the nullopt branch below, and
            // that is the case that answers SYNCING.
            co_await ledger::getLedgerConfig(view, missLedgerConfig, parentNumber, *m_blockFactory);
            auto const forkVersion = detail::ethBlockVersionForBlock(missLedgerConfig, blockNumber);
            if (!forkVersion.has_value())
            {
                co_return engine_common::makeStatus(
                    PayloadValidationStatus::Syncing, std::nullopt, std::nullopt);
            }
            if (auto hashError =
                    detail::matchReconstructedEthBlockHash(m_blockFactory->blockHeaderFactory(),
                        request.executionPayload, request.parentBeaconBlockRoot, *forkVersion);
                hashError.has_value())
            {
                co_return engine_common::makeStatus(
                    PayloadValidationStatus::InvalidBlockHash, std::nullopt, hashError);
            }
            auto committedView = m_globalStateStorage.get().finalizedView();
            auto committedNumber = co_await bcos::ledger::getBlockNumber(
                committedView, request.executionPayload.blockHash, bcos::ledger::fromStorage);
            if (committedNumber)
            {
                if (*committedNumber != request.executionPayload.blockNumber)
                {
                    co_return engine_common::makeStatus(PayloadValidationStatus::Invalid,
                        request.executionPayload.parentHash,
                        "blockHash already maps to a different block number");
                }
                co_return engine_common::makeStatus(PayloadValidationStatus::Valid,
                    request.executionPayload.blockHash, std::nullopt);
            }
            if (!parentKnown)
            {
                co_return engine_common::makeStatus(
                    PayloadValidationStatus::Syncing, std::nullopt, std::nullopt);
            }
            // Rate-limit the warning so a retrying CL cannot flood the log.
            static std::atomic<std::chrono::steady_clock::time_point> lastWarn{
                std::chrono::steady_clock::time_point{}};
            auto const now = std::chrono::steady_clock::now();
            auto prev = lastWarn.load(std::memory_order_relaxed);
            if (now - prev >= std::chrono::seconds(10) &&
                lastWarn.compare_exchange_strong(
                    prev, now, std::memory_order_relaxed, std::memory_order_relaxed))
            {
                BCOS_LOG(WARNING) << LOG_BADGE("EngineService")
                                  << LOG_DESC("newPayload cache miss; answering SYNCING")
                                  << LOG_KV("blockHash", request.executionPayload.blockHash.hex());
            }
            co_return engine_common::makeStatus(
                PayloadValidationStatus::Syncing, std::nullopt, std::nullopt);
        }

        {
            std::unique_lock lock(x_state);
            auto it = m_payloadCache.find(payloadId);
            if (it == m_payloadCache.end())
            {
                // Evicted between the two lock scopes: same answer as a cache miss.
                co_return engine_common::makeStatus(
                    PayloadValidationStatus::Syncing, std::nullopt, std::nullopt);
            }
            if (auto mismatch = detail::compareWithBuiltPayload(
                    request.executionPayload, it->second.executionPayload))
            {
                co_return engine_common::makeStatus(
                    PayloadValidationStatus::InvalidBlockHash, std::nullopt, mismatch);
            }
            if (m_globalStateStorage.get().finalizedTip() == request.executionPayload.blockHash)
            {
                co_return engine_common::makeStatus(PayloadValidationStatus::Valid,
                    request.executionPayload.blockHash, std::nullopt);
            }

            // If this payload was built locally (via updateForkchoice), commit the view's
            // state changes to storage. Externally received payloads have no view to commit.
            // Commit contract: attach + view.reset() happen here under x_state (a
            // concurrent duplicate newPayload must never push the same view twice); the
            // Retry only when a view or header is still pending durable commit.
            if (it->second.view || it->second.header)
            {
                stateLayerQueued = true;
                executedView = it->second.view;
                if (m_ledger && it->second.header)
                {
                    // Locally built payload: persist the ledger block tables atomically with
                    // the state merge, using the same FIB-104 prewriteBlockToBuffer pattern the
                    // BaselineScheduler commit path uses. Without these rows a produced block
                    // is invisible to eth_getBlockByNumber / eth_getBlockByHash /
                    // eth_getTransactionReceipt and to ledger::getBlockHash /
                    // getCurrentBlockNumber.
                    persistLedger = true;
                    commitMptDelta = it->second.mptDelta;
                    persistBlock = m_blockFactory->createBlock();
                    persistBlock->setBlockHeader(it->second.header);
                    // Persist the block-level logsBloom (computed in buildPayload from the
                    // per-receipt blooms). Without it every block produced by this driver
                    // answers eth_getBlockByNumber with 256 zero bytes — the legacy
                    // BaselineScheduler commit path sets the block bloom before commit, so
                    // this restores parity with that path (eth_getLogs uses it as a filter).
                    auto const& bloom = it->second.executionPayload.logsBloom;
                    persistBlock->setLogsBloom(bcos::bytesConstRef(bloom.data(), bloom.size()));
                    // Raw-only entries (forced transactions) carry no decoded form and are
                    // not modeled as ledger transactions until execution wiring lands; the
                    // persisted transaction list therefore matches the receipts list, which
                    // also only covers the executed (decoded) subset.
                    for (auto const& tx : it->second.executionPayload.transactions)
                    {
                        if (tx.decoded)
                        {
                            persistBlock->appendTransaction(tx.decoded);
                        }
                    }
                    for (auto const& receipt : it->second.receipts)
                    {
                        persistBlock->appendReceipt(receipt);
                    }
                    blockTxs = std::make_shared<protocol::ConstTransactions>(
                        it->second.executionPayload.transactions |
                        std::ranges::views::filter(
                            [](auto const& tx) { return tx.decoded != nullptr; }) |
                        std::ranges::views::transform([](auto const& tx) {
                            return protocol::Transaction::ConstPtr(tx.decoded);
                        }) |
                        std::ranges::to<std::vector>());
                    // header/receipts stay intact here: they are consumed only after the
                    // durable write succeeds, so a throw leaves the entry retryable.
                }
            }
        }  // x_state released — safe to co_await below.

        // MPT pruning (CommitObserver) serialization: m_commitMutex guards the whole commit
        // section — the pruning hooks stage the block's counting work on one shared overlay
        // between coPreparePruneRows and onCommit (BaselineSchedulerMPTHelpers.h's
        // prepareMPTPruneRows contract), so [prepare -> merge -> onCommit] must be serialized
        // against every other commit, exactly like BaselineScheduler::m_commitMutex (which is
        // likewise held across co_await). The mutex also settles the concurrent-duplicate
        // race the comments below describe: the first call to enter commits; a duplicate that
        // pops the still-unconsumed artifact blocks here and is detected by the re-validation
        // immediately after locking.
        auto commitLock = co_await m_commitMutex.lock();
        if (persistLedger)
        {
            bool committedByDuplicate = false;
            {
                std::unique_lock lock(x_state);
                auto it = m_payloadCache.find(payloadId);
                // The entry is consumed by resetting its header after a successful commit
                // (below), so a present-but-headerless entry means a concurrent duplicate
                // already landed this block's rows AND counted its delta — re-firing either
                // would merge idempotent rows but DOUBLE-COUNT the reference movements. A
                // missing entry is the pre-existing eviction race, answered SYNCING above.
                committedByDuplicate = it != m_payloadCache.end() && !it->second.header;
            }
            if (committedByDuplicate)
            {
                // The block IS committed; skip the commit work and fall through to the
                // idempotent VALID. This call owns no layer, so it must not finalize another
                // block's attached node (the no-op duplicate rule at stateLayerQueued).
                persistLedger = false;
                stateLayerQueued = false;
            }
        }

        if (persistLedger)
        {
            auto const blockHash = request.executionPayload.blockHash;
            auto const parentHash = request.executionPayload.parentHash;
            auto parentView =
                co_await scheduler_v1::viewAtParent(m_globalStateStorage.get(), parentHash);
            if (!parentView)
            {
                co_return engine_common::makeStatus(
                    PayloadValidationStatus::Syncing, std::nullopt, std::nullopt);
            }
            auto const parentTotals =
                co_await ledger::getTransactionCount(*parentView, ledger::fromStorage);
            co_await ledger::prewriteBlockToBuffer(*m_ledger, blockTxs, persistBlock,
                prewriteStorage, std::nullopt, true,
                std::pair{parentTotals.total, parentTotals.failed});
            // MPT pruning: the observer turns the block's delta into the deletion keys of
            // expired node rows, applied to prewriteStorage so deletions land in the SAME
            // WriteBatch as the block data — the same hook (and ordering) as
            // BaselineScheduler::coCommitBlock. A throw here fails the commit before any row
            // lands; the CL's retry re-runs it (the pruner's staged overlay is discarded and
            // re-derived, so the retry reproduces the identical batch).
            if (commitMptDelta)
            {
                co_await scheduler_v1::prepareMPTPruneRows(*m_commitObserver,
                    request.executionPayload.blockNumber, *commitMptDelta, prewriteStorage);
            }
            // The execution state and its ledger prewrite are attached under the payload's
            // block hash and finalized as one node. A retry reuses the attached node.
            if (m_globalStateStorage.get().finalizedTip() != blockHash)
            {
                m_globalStateStorage.get().attach(blockHash, parentHash,
                    {executedView ? executedView->m_mutableStorage : nullptr,
                        std::make_shared<typename GlobalStateStorageType::MutableStorage>(
                            std::move(prewriteStorage))});
                co_await m_globalStateStorage.get().finalizeUpTo(blockHash);
            }
            // CommitObserver timing contract (CommitObserver.h): AFTER the block's WriteBatch
            // landed. Deliberately before the artifact consume below and with no co_await in
            // between: if a retry ever re-ran the hooks for an already-counted block the
            // double-count would degrade to leaks, while skipping onCommit for a merged block
            // would under-count and could later delete a live node — the ordering chosen
            // fails toward the leak side. onCommit must not throw (Noop and MPTPruner don't).
            if (commitMptDelta)
            {
                m_commitObserver->onCommit(request.executionPayload.blockNumber, *commitMptDelta);
            }
        }
        else if (stateLayerQueued)
        {
            auto const blockHash = request.executionPayload.blockHash;
            auto const parentHash = request.executionPayload.parentHash;
            if (!m_globalStateStorage.get().contains(parentHash))
            {
                auto parentView =
                    co_await scheduler_v1::viewAtParent(m_globalStateStorage.get(), parentHash);
                if (!parentView)
                {
                    co_return engine_common::makeStatus(
                        PayloadValidationStatus::Syncing, std::nullopt, std::nullopt);
                }
            }
            if (m_globalStateStorage.get().finalizedTip() != blockHash)
            {
                m_globalStateStorage.get().attach(blockHash, parentHash,
                    {executedView ? executedView->m_mutableStorage : nullptr,
                        std::make_shared<typename GlobalStateStorageType::MutableStorage>()});
                co_await m_globalStateStorage.get().finalizeUpTo(blockHash);
            }
        }

        {
            std::unique_lock lock(x_state);
            // Durable write succeeded: consume the persist artifacts. Keep the locally
            // built body. Evict everything else (one row per produced block).
            if (auto it = m_payloadCache.find(payloadId); it != m_payloadCache.end())
            {
                it->second.view.reset();
                it->second.header.reset();
                it->second.receipts.clear();
                it->second.mptDelta.reset();
            }
            std::erase_if(m_blockHashToPayloadId,
                [&](auto const& kv) { return kv.first != request.executionPayload.blockHash; });
            std::erase_if(m_payloadCache, [&](auto const& kv) { return kv.first != payloadId; });
        }
        // The block's transactions are executed now: drop them from the pool so the sender's
        // pending-cost budget stops charging for them before the next build prunes.
        {
            auto committed = m_globalStateStorage.get().finalizedView();
            m_memPool.get().remove(committed);
        }

        co_return engine_common::makeStatus(
            PayloadValidationStatus::Valid, request.executionPayload.blockHash, std::nullopt);
    }

    PayloadID nextPayloadID() { return detail::encodePayloadSequence(m_nextPayloadSequence++); }

    /// Result of building a payload: the ExecutionPayload handed to the CL plus the
    /// built-block artifacts (header + receipts) needed to persist the ledger block tables
    /// when the payload is committed via newPayload().
    struct BuildPayloadResult
    {
        ExecutionPayload executionPayload;
        bcos::protocol::BlockHeader::Ptr header;
        std::vector<protocol::TransactionReceipt::Ptr> receipts;
        /// The block's MPT delta (null on the XOR-root path); updateForkchoice stashes it in
        /// the payload entry for the newPayload commit's pruning hooks.
        std::shared_ptr<const ledger::mpt::MPTDeltaLayer> mptDelta = nullptr;
    };

    bcos::task::Task<BuildPayloadResult> buildPayload(const ForkchoiceState& forkchoiceState,
        const PayloadAttributes& payloadAttributes, const PayloadID& payloadId,
        std::uint32_t version, bcos::protocol::BlockNumber nextBlockNumber,
        std::vector<protocol::Transaction::Ptr> sealedTxs, ViewType& view,
        std::vector<bcos::bytes> decodedForcedTxs) const
    {
        // Dual carrier: every sealed transaction is stored with both its raw EIP-2718
        // bytes (the wire form getPayload returns) and the decoded executable form (used
        // for execution and ledger persistence). Web3 transactions reassemble their
        // exact signed raw bytes from the signing payload + signature — the same splice
        // that produces the canonical txHash.
        //
        // Only transactions with a genuine EIP-2718 wire form enter the OP payload. A
        // native Tars transaction has no such form — any bytes emitted for it would be
        // rejected by this service's own newPayload dispatch, so sealing one would make
        // the service build a payload it then judges INVALID (an FCU -> getPayload ->
        // newPayload livelock). Such transactions are excluded from the payload with a
        // warning and remain in the mempool. In production the mempool's sole ingress is
        // eth_sendRawTransaction, which admits Web3 transactions exclusively, so the
        // exclusion only ever triggers for in-process callers.
        std::vector<EngineTransaction> engineTransactions;
        engineTransactions.reserve(
            (payloadAttributes.transactions ? payloadAttributes.transactions->size() : 0) +
            sealedTxs.size());
        // Forced transactions (OP attributes.transactions) come FIRST, in the order the
        // CL gave them — this is the only OP-sanctioned path for deposits. Their raw
        // EIP-2718 bytes are carried byte-for-byte (hex validity and dispatch
        // admissibility were already enforced by validatePayloadAttributes, which runs
        // before buildPayload). They carry no decoded executable form yet: 0x7E deposit
        // execution (runDeposit) and raw->executable decoding for typed/legacy forced
        // transactions belong to the execution-lane wiring, so raw-only entries are
        // placed in the payload, participate in the transactions root via their
        // canonical keccak256(raw) hash, but are not executed and do not advance state.
        if (payloadAttributes.transactions.has_value())
        {
            // Reuse validatePayloadAttributes' decoded bodies. A second
            // fromHex here would allocate the same EIP-2718 bytes again.
            for (auto& raw : decodedForcedTxs)
            {
                engineTransactions.push_back(EngineTransaction{
                    .raw = std::move(raw),
                    .decoded = nullptr,
                });
            }
        }
        for (auto& sealedTx : sealedTxs)
        {
            if (sealedTx->type() !=
                static_cast<uint8_t>(bcos::protocol::TransactionType::Web3Transaction))
            {
                BCOS_LOG(WARNING) << LOG_BADGE("EngineService")
                                  << LOG_DESC(
                                         "buildPayload: excluding transaction without an EIP-2718 "
                                         "wire form from the OP payload")
                                  << LOG_KV("hash", sealedTx->hash().hex())
                                  << LOG_KV("type", static_cast<int>(sealedTx->type()));
                continue;
            }
            engineTransactions.push_back(EngineTransaction{
                .raw = bcostars::protocol::reassembleWeb3RawTransaction(
                    sealedTx->extraTransactionBytes(), sealedTx->signatureData()),
                .decoded = std::move(sealedTx),
            });
        }

        // OP-Stack extraData derived from the attributes' eip1559Params / minBaseFee
        // (Jovian 17-byte form on our chains). Stamped identically on the returned
        // payload AND on the persisted block header below — op-node re-reads the header
        // via eth_getBlockByNumber (BlockResponse serves blockHeader->extraData()) and
        // re-validates it (op-core/eip1559/eip1559.go ValidateJovianExtraData), so the
        // two must match byte for byte.
        bytes extraData = detail::encodeOptimismExtraData(payloadAttributes);

        ExecutionPayload executionPayload{
            .logsBloom = Bloom{},
            .parentHash = forkchoiceState.headBlockHash,
            .stateRoot = detail::syntheticHash(std::string("state") + payloadId),
            .receiptsRoot = detail::syntheticHash(std::string("receipts") + payloadId),
            .prevRandao = payloadAttributes.prevRandao,
            .gasLimit = 0,
            .gasUsed = 0,
            .baseFeePerGas = 0,
            .blockHash = detail::syntheticHash(payloadId),
            .transactions = std::move(engineTransactions),
            .extraData = extraData,
            .feeRecipient = payloadAttributes.suggestedFeeRecipient,
            .timestamp = payloadAttributes.timestamp,
            .blockNumber = nextBlockNumber,
            .withdrawals = std::nullopt,
            .blobGasUsed = std::nullopt,
            .excessBlobGas = std::nullopt,
            .withdrawalsRoot = std::nullopt,
        };

        // Step 2a: Get LedgerConfig via storage-based LedgerMethods
        // Uses the parent block number since system configs are effective up to the parent
        ledger::LedgerConfig ledgerConfig;
        co_await ledger::getLedgerConfig(view, ledgerConfig, nextBlockNumber - 1, *m_blockFactory);

        // Hand the same read to transaction admission. In this mode nothing else does:
        // MultiVersionScheduler republishes the snapshot on the txpool/consensus path, and
        // block production here does not go through it, so without this the snapshot keeps
        // the values the node read at boot -- including the block number the EVM revision is
        // derived from, which past a fork activation would have the pool refusing transaction
        // types execution accepts.
        //
        // Published here rather than after the commit because this is where the read already
        // happens: it costs nothing, and the configuration a transaction should be judged
        // against is the one the block being built will execute under. The block number it
        // carries is nextBlockNumber - 1, so admission's "revision for blockNumber + 1" is the
        // revision of this very block.
        if (m_ledgerConfigState)
        {
            m_ledgerConfigState->set(std::make_shared<const ledger::LedgerConfig>(ledgerConfig));
        }

        auto blockVersion = ledgerConfig.compatibilityVersion();

        // Header fork era comes from the chain's EVM revision (the per-block fork schedule
        // in ledger config), not from the Engine API method version: a CL/op-geth verifier
        // rebuilds the header from the chain's fork rules, so the hashed era must match the
        // chain even when the API method version and the chain progress independently.
        //
        // A missing revision must FAIL CLOSED rather than default to the compile-time
        // latest (EVMC_REVISION_DEFAULT = OSAKA -> PRAGUE, which would stamp requestsHash
        // into every RLP hash): hashing under an assumed fork the chain never configured
        // is exactly the silent-divergence failure this chain-derived selection exists to
        // prevent. A v2 chain always persists its revision at genesis (Initializer refuses
        // to boot one without it), so reaching this throw means a misconfigured chain.
        auto chainRevision = ledgerConfig.evmcRevisionForBlock(nextBlockNumber);
        if (!chainRevision.has_value())
        {
            BOOST_THROW_EXCEPTION(
                UnsupportedFork{} << bcos::errinfo_comment{
                    "EngineService: no on-chain EVM revision configured for block " +
                    std::to_string(nextBlockNumber) +
                    "; cannot derive the Eth header fork era (a v2 chain persists evmc_revision "
                    "at genesis)"});
        }
        auto forkVersion = bcos::engine::detail::ethBlockVersionFor(*chainRevision);

        // The method version's attribute shape must be able to express the chain fork's
        // header fields: CANCUN requires the V3 attributes (parentBeaconBlockRoot),
        // SHANGHAI the V2 attributes (withdrawals). An older FCU on a newer chain is a CL
        // configuration error — the hashed header would demand fields the attributes never
        // supplied — so fail loudly instead of hashing absent fields as explicit zeros.
        // UnsupportedFork maps to -38005 (geth answers the same for this mismatch); a
        // bare std::invalid_argument would surface as a -32603 InternalError.
        if (forkVersion >= bcos::protocol::EthBlockVersion::CANCUN &&
            !payloadAttributes.parentBeaconBlockRoot.has_value())
        {
            BOOST_THROW_EXCEPTION(
                UnsupportedFork{} << bcos::errinfo_comment{
                    "EngineService: chain EVM revision requires the V3 payload attributes "
                    "(parentBeaconBlockRoot); forkchoiceUpdated must be called at version >= 3"});
        }
        if (forkVersion >= bcos::protocol::EthBlockVersion::SHANGHAI &&
            !payloadAttributes.withdrawals.has_value())
        {
            BOOST_THROW_EXCEPTION(
                UnsupportedFork{} << bcos::errinfo_comment{
                    "EngineService: chain EVM revision requires the V2 payload attributes "
                    "(withdrawals); forkchoiceUpdated must be called at version >= 2"});
        }
        // The reverse direction: a method version NEWER than the chain fork cannot be
        // served either. The served ExecutionPayload shape is contracted by the method the
        // CL called (getPayloadV3 requires the blob pair, getPayloadV2 requires
        // withdrawals), while the payload fields are filled by the chain-derived
        // forkVersion — so a V3 FCU on a SHANGHAI chain would build a payload whose
        // required fields are absent, and serializeExecutionPayload would silently omit
        // them. Same class of truncated response the V4/V5 windows already guard against.
        if (version >= static_cast<std::uint32_t>(ApiVersion::V3) &&
            forkVersion < bcos::protocol::EthBlockVersion::CANCUN)
        {
            BOOST_THROW_EXCEPTION(
                UnsupportedFork{} << bcos::errinfo_comment{
                    "EngineService: forkchoiceUpdatedV3 requires a CANCUN-or-later chain fork; "
                    "chain EVM revision maps to " +
                    std::to_string(static_cast<int>(forkVersion))});
        }
        if (version >= static_cast<std::uint32_t>(ApiVersion::V2) &&
            forkVersion < bcos::protocol::EthBlockVersion::SHANGHAI)
        {
            BOOST_THROW_EXCEPTION(
                UnsupportedFork{} << bcos::errinfo_comment{
                    "EngineService: forkchoiceUpdatedV2 requires a SHANGHAI-or-later chain "
                    "fork; chain EVM revision maps to " +
                    std::to_string(static_cast<int>(forkVersion))});
        }

        // The payload SHAPE also follows the chain fork, not the request's method version
        // (geth's config.LatestFork(timestamp) analog): a CANCUN chain built through a V1/V2
        // forkchoiceUpdated still yields a CANCUN-shaped payload, so the served field set
        // always matches the fork the header was hashed as.
        if (forkVersion >= bcos::protocol::EthBlockVersion::SHANGHAI)
        {
            executionPayload.withdrawals =
                payloadAttributes.withdrawals.value_or(std::vector<WithdrawalV1>{});
        }
        if (forkVersion >= bcos::protocol::EthBlockVersion::CANCUN)
        {
            executionPayload.blobGasUsed = u256(0);
            executionPayload.excessBlobGas = u256(0);
            // Isthmus payload shape (V4/V5, fed by forkchoiceUpdatedV3 on Karst): the
            // field must be present so getPayloadV5 -> newPayloadV4 round-trips.
            //
            // TODO(C4 header fields): the served root is a placeholder, not a computed
            // value. On OP Stack withdrawalsRoot is the storage root of the
            // L2ToL1MessagePasser predeploy and is what L1 withdrawal proofs are checked
            // against; until the real header wiring lands, validateExecutionPayload can
            // only check the placeholder equals the value this node itself commits (both
            // go through detail::withdrawalsRootFor), so a CL submitting the same
            // placeholder round-trips while a foreign root is rejected.
            //
            // This is a KNOWN UNCONTAINED gap, not a test-harness-only one.
            // EngineServiceInitializer still constructs this template; EthEngineService /
            // OpEngineService are not in this extract. The v2 EthereumExecutor build still
            // stamps the same placeholder withdrawalsRoot here, so an executor_version >= 2
            // node serving this template on [engine_rpc] serves exactly this placeholder:
            // FCU V3 stamps it here, getPayloadV5 serializes it, and
            // newPayloadV4 accepts it on presence alone. Until C4 computes and verifies the real
            // L2ToL1MessagePasser storage root, no L1 withdrawal proof may be taken against a root
            // produced by this node. The v2 instantiation serving the empty-trie root is pinned by
            // TestEthereumExecutorScheduler/engineServiceKarstServesZeroWithdrawalsRoot,
            // which has to be updated when the real value lands.
            //
            // The served payload value and the hashed header value must agree (both go
            // through withdrawalsRootFor): a consumer rebuilding the header from the
            // payload's withdrawalsRoot field must reproduce blockHash.
            executionPayload.withdrawalsRoot =
                bcos::engine::detail::withdrawalsRootFor(executionPayload);
        }

        // Fill gasLimit from ledger config. baseFeePerGas is carried in the payload (currently
        // 0 — FISCO-BCOS does not compute a real EIP-1559 base fee yet) and copied onto the Eth
        // header by finalizeEthBlockHeader.
        executionPayload.gasLimit = std::get<0>(ledgerConfig.gasLimit());

        // Execute transactions (if any) and finalize the Eth header with its RLP hash.
        if (executionPayload.transactions.empty())
        {
            auto emptyHeader = m_blockFactory->blockHeaderFactory()->createBlockHeader();
            bcos::protocol::ParentInfo parentInfo{
                .blockNumber = nextBlockNumber - 1, .blockHash = forkchoiceState.headBlockHash};
            emptyHeader->setParentInfo(parentInfo);
            emptyHeader->setNumber(nextBlockNumber);
            emptyHeader->setVersion(blockVersion);
            // BlockHeader stores the timestamp in milliseconds (matching the internal carrier
            // and the executor's ms-consuming path); EthBlockHeader converts to seconds at the
            // RLP boundary.
            emptyHeader->setTimestamp(static_cast<int64_t>(payloadAttributes.timestamp));
            emptyHeader->setCoinbase(payloadAttributes.suggestedFeeRecipient);
            emptyHeader->setPrevRandao(payloadAttributes.prevRandao);
            emptyHeader->setGasLimit(u256(std::get<0>(ledgerConfig.gasLimit())));
            // Must precede calculateHash: extraData is part of the Tars header hash
            // (bcos-tars-protocol/impl/TarsHashable.h).
            emptyHeader->setExtraData(std::move(extraData));
            auto emptyResolution = co_await engine_common::resolveEngineBlockStateRoot(view,
                *emptyHeader, ledgerConfig, *m_blockFactory->cryptoSuite()->hashImpl(),
                *m_blockFactory, *m_commitObserver);
            // An empty block's transaction/receipt tries are the canonical empty-trie root, not
            // the all-zero hash: finalizeEthBlockHeader always goes through
            // EthBlockHeader::calculateRLPHash -> validateHeader, which rejects a zero
            // receiptsRoot/txsRoot — this holds for legacy executors too.
            emptyHeader->setReceiptsRoot(bcos::ledger::mpt::emptyRootHash());
            emptyHeader->setTxsRoot(bcos::ledger::mpt::emptyRootHash());
            emptyHeader->setGasUsed(0);
            detail::finalizeEthBlockHeader(*emptyHeader, executionPayload,
                payloadAttributes.parentBeaconBlockRoot, forkVersion);
            executionPayload.stateRoot = emptyHeader->stateRoot();
            executionPayload.receiptsRoot = bcos::ledger::mpt::emptyRootHash();
            executionPayload.gasUsed = 0;
            executionPayload.blockHash = emptyHeader->hash();
            co_return BuildPayloadResult{.executionPayload = std::move(executionPayload),
                .header = std::move(emptyHeader),
                .receipts = {},
                .mptDelta = engine_common::shareMptDelta(std::move(emptyResolution.mptDelta))};
        }

        // Step 2b: Create BlockHeader for the new block
        auto blockHeader = m_blockFactory->blockHeaderFactory()->createBlockHeader();
        bcos::protocol::ParentInfo parentInfo{
            .blockNumber = nextBlockNumber - 1, .blockHash = forkchoiceState.headBlockHash};
        blockHeader->setParentInfo(parentInfo);
        blockHeader->setNumber(nextBlockNumber);
        blockHeader->setVersion(blockVersion);
        // BlockHeader stores milliseconds; EthBlockHeader converts to seconds at the RLP
        // boundary (the executor consumes this header in milliseconds).
        blockHeader->setTimestamp(static_cast<int64_t>(payloadAttributes.timestamp));
        blockHeader->setCoinbase(payloadAttributes.suggestedFeeRecipient);
        blockHeader->setPrevRandao(payloadAttributes.prevRandao);
        blockHeader->setGasLimit(u256(std::get<0>(ledgerConfig.gasLimit())));
        // Must precede calculateHash: extraData is part of the Tars header hash
        // (bcos-tars-protocol/impl/TarsHashable.h).
        blockHeader->setExtraData(std::move(extraData));

        // Step 2c: Execute transactions via the scheduler, over the decoded executable
        // forms. Raw-only entries (forced transactions from the OP attributes list) have
        // no executable form yet and are skipped — see the forced-transaction comment
        // above. Materialized into a vector because scheduler implementations require a
        // sized range (a lazy filter view is not sized); the collected type bytes stay
        // index-parallel with the receipts for the receipts-root leaf prefix below.
        auto executable =
            engine_common::collectExecutableTransactions(executionPayload.transactions);
        auto receipts = co_await m_scheduler.get().executeBlock(view, m_executor.get(),
            *blockHeader, executable.transactions | ::ranges::views::indirect, ledgerConfig);

        // Steps 2d/2e: the Ethereum header commitments, shared with the Eth service so the two
        // producers cannot drift. transactionsRoot is the index-keyed MPT over the raw EIP-2718
        // envelopes and MUST match both the cache-miss reconstruction
        // (EngineServiceCommon.cpp transactionsRootFromPayload) and the OP path's computeTxRoot,
        // otherwise newPayload rejects this node's own payloads with INVALID_BLOCK_HASH.
        // receiptsRoot is the same construction over the RLP receipt leaves (op-geth
        // types.DeriveSha) and MUST match the OP block seal's receiptsRoot (sealOpBlock): a
        // FISCO Merkle fold here changes the block hash. Empty lists map to the canonical
        // empty-trie root.
        auto const commitments = engine_common::buildHeaderCommitments(
            executionPayload.transactions, receipts, executable.types);
        h256 const txRoot = commitments.transactionsRoot;
        h256 const receiptRoot = commitments.receiptsRoot;

        // Step 2f: gas used and the block-level logsBloom come out of the same call, so
        // neither can be derived from pre-normalization receipts.
        u256 const totalGasUsed = commitments.gasUsed;
        Bloom const& logsBloom = commitments.logsBloom;

        // Step 2g: Compute state root (MPT when enabled, otherwise legacy XOR fold).
        auto resolution =
            co_await engine_common::resolveEngineBlockStateRoot(view, *blockHeader, ledgerConfig,
                *m_blockFactory->cryptoSuite()->hashImpl(), *m_blockFactory, *m_commitObserver);
        h256 const stateRoot = resolution.stateRoot;

        // Step 2h: Set computed values in the block header and calculate the block hash.
        // The header timestamp stays in milliseconds throughout (the executor consumed it in
        // milliseconds above); EthBlockHeader converts to seconds at the RLP boundary.
        blockHeader->setReceiptsRoot(receiptRoot);
        blockHeader->setTxsRoot(txRoot);
        blockHeader->setGasUsed(totalGasUsed);

        // Copy the block bloom onto the payload before finalizeEthBlockHeader, which reads it
        // onto the header (the header's logsBloom is part of the RLP hash).
        executionPayload.logsBloom = logsBloom;
        detail::finalizeEthBlockHeader(
            *blockHeader, executionPayload, payloadAttributes.parentBeaconBlockRoot, forkVersion);

        // Step 2i: Fill the execution payload with real values
        executionPayload.stateRoot = stateRoot;
        executionPayload.receiptsRoot = receiptRoot;
        executionPayload.gasUsed = totalGasUsed;
        executionPayload.blockHash = blockHeader->hash();
        executionPayload.gasLimit = std::get<0>(ledgerConfig.gasLimit());

        co_return BuildPayloadResult{.executionPayload = std::move(executionPayload),
            .header = std::move(blockHeader),
            .receipts = std::move(receipts),
            .mptDelta = engine_common::shareMptDelta(std::move(resolution.mptDelta))};
    }

    void updateTrackedBlockNumbers(std::optional<bcos::protocol::BlockNumber> safeBlockNumber,
        std::optional<bcos::protocol::BlockNumber> finalizedBlockNumber)
    {
        m_safeBlockNumber = safeBlockNumber;
        m_finalizedBlockNumber = finalizedBlockNumber;
    }

    mutable std::shared_mutex x_state;
    /// Serializes the newPayload commit section [prepareMPTPruneRows -> merge -> onCommit]
    /// against every other commit: MPTPruner stages the block's counting work on one shared
    /// overlay between the two hooks, so concurrent commits (the duplicate-newPayload race the
    /// commit path comments describe) would corrupt it. Held across co_await, the same pattern
    /// as BaselineScheduler::m_commitMutex.
    task::Mutex m_commitMutex;
    std::reference_wrapper<MemPoolType> m_memPool;
    std::reference_wrapper<GlobalStateStorageType> m_globalStateStorage;
    std::reference_wrapper<ExecutorType> m_executor;
    std::reference_wrapper<SchedulerType> m_scheduler;
    bcos::protocol::BlockFactory::Ptr m_blockFactory;
    /// Optional ledger used to persist the ledger block tables when a locally built payload
    /// is committed via newPayload(). Null in unit tests / for payloads without block
    /// persistence.
    bcos::ledger::LedgerInterface::Ptr m_ledger;
    /// Republished from buildPayload; see the constructor.
    bcos::ledger::LedgerConfigState::Ptr m_ledgerConfigState;
    /// The pruning observer the newPayload commit path fires (NoopCommitObserver unless the
    /// initializer injected an MPTPruner for storage.mpt_prune_window > 0). Dereferenced only
    /// under m_commitMutex; also consulted at build time via needsRefCountDeltas() (passed to
    /// resolveEngineBlockStateRoot so the tally decision cannot drift from the commit hook).
    std::shared_ptr<ledger::mpt::CommitObserver> m_commitObserver;
    ForkchoiceState m_forkchoiceState;
    std::optional<TrackedHeadBlock> m_trackedHeadBlock;
    std::optional<bcos::protocol::BlockNumber> m_safeBlockNumber;
    std::optional<bcos::protocol::BlockNumber> m_finalizedBlockNumber;
    std::unordered_map<PayloadID, PayloadEntry> m_payloadCache;
    std::unordered_map<h256, PayloadID> m_blockHashToPayloadId;
    /// Insertion order of m_payloadCache payloadIds, used to bound the cache at insert time
    /// (updateForkchoice), independent of whether the caller ever reaches newPayload.
    std::deque<PayloadID> m_payloadOrder;
    /// Upper bound on retained payload entries (both m_payloadCache and m_blockHashToPayloadId
    /// rows). A payload is only needed between updateForkchoice / getPayload and newPayload.
    static constexpr size_t c_maxPayloadEntries = 64;
    /// Payload-id sequence. Atomic: updateForkchoice calls nextPayloadID() outside
    /// x_state (between lock release and the publish re-acquire), so a plain counter
    /// would race concurrent forkchoiceUpdated calls into duplicate payload ids.
    std::atomic<std::uint64_t> m_nextPayloadSequence = 1;
};

}  // namespace bcos::engine
