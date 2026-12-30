/**
 *  Copyright (C) 2026 FISCO BCOS.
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
 * @file EthereumBlockVerifier.h
 * @brief External Ethereum block verification core: executes an incoming block
 *        (from devp2p sync or the Engine API) against the local state — including
 *        the Cancun/Prague block-level system calls (EIP-4788/2935 at block start,
 *        EIP-7002/7251 at block end, see EthereumSystemCalls.h) — checks
 *        the deterministic roots (txsRoot/receiptsRoot/gasUsed/logsBloom), the
 *        uncle (ommers) hash, the withdrawals root and the state root, then
 *        commits the block + ledger rows atomically (FIB-104 prewriteBlockToBuffer
 *        pattern).
 * @date 2026/8/18
 */
#pragma once

#include "bcos-codec/rlp/RLPEncode.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/protocol/Block.h"
#include "bcos-framework/protocol/BlockFactory.h"
#include "bcos-framework/protocol/BlockHeader.h"
#include "bcos-framework/protocol/ProtocolTypeDef.h"
#include "bcos-framework/protocol/Transaction.h"
#include "bcos-framework/protocol/TransactionReceipt.h"
#include "bcos-framework/transaction-executor/TransactionExecutor.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-ledger/mpt/CommitObserver.h"
#include "bcos-ledger/mpt/EthTrieRoots.h"
#include "bcos-ledger/mpt/EthereumBlockRoots.h"
#include "bcos-ledger/mpt/MPTBuilder.h"
#include "bcos-ledger/mpt/StateRoots.h"
#include "bcos-ledger/mpt/ViewNodeStorage.h"
#include "bcos-rlp-protocol/EthBlockHeader.h"
#include "bcos-rlp-protocol/EthPoSHeaderValidation.h"
#include "bcos-rlp-protocol/EthWithdrawal.h"
#include "bcos-task/Mutex.h"
#include "bcos-task/Task.h"
#include "bcos-transaction-scheduler/BaselineSchedulerMPTHelpers.h"
#include "bcos-transaction-scheduler/EthereumBlockHashChain.h"
#include "bcos-transaction-scheduler/EthereumChainRollback.h"
#include "bcos-transaction-scheduler/EthereumRequests.h"
#include "bcos-transaction-scheduler/EthereumSystemCalls.h"
#include "bcos-transaction-scheduler/SchedulerSerialImpl.h"
#include "bcos-transaction-scheduler/StorageChainViews.h"
#include "bcos-utilities/Bloom.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/DataConvertUtility.h"
#include "ethereum-executor/EthStorageErrorGuard.h"
#include "ethereum-executor/EthereumBlockHashLookup.h"
#include "ethereum-executor/EthereumExecutor.h"
#include <evmc/evmc.h>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/throw_exception.hpp>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <range/v3/view/indirect.hpp>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace bcos::scheduler_v1
{

// Timestamp-based Ethereum fork schedule (Sepolia / Holesky / Mainnet PoS chains).
// A zero timestamp means the fork is active from genesis; the DEFAULT is
// UINT64_MAX = "never active", so a default-constructed (or partially filled) schedule
// can never accidentally activate every fork — callers that mean "active from genesis"
// must set the field to 0 explicitly. (The production path goes through NodeConfig,
// which maps missing keys to UINT64_MAX, matching this default.)
struct EvmcForkTimestamps
{
    static constexpr uint64_t kForkDisabled = std::numeric_limits<uint64_t>::max();
    // Pre-London forks, as timestamps, for chains whose history starts before London
    // (conformance fixtures, offline imports). All disabled = the schedule describes a
    // London-or-later chain and the pre-Paris fallback stays LONDON, as every configured
    // chain today. frontierTime active marks "this schedule describes pre-London history".
    uint64_t frontierTime{kForkDisabled};
    uint64_t homesteadTime{kForkDisabled};
    uint64_t tangerineWhistleTime{kForkDisabled};  // EIP-150
    uint64_t spuriousDragonTime{kForkDisabled};    // EIP-155/158/161
    uint64_t byzantiumTime{kForkDisabled};
    uint64_t constantinopleTime{kForkDisabled};
    uint64_t petersburgTime{kForkDisabled};  // ConstantinopleFix
    uint64_t istanbulTime{kForkDisabled};
    uint64_t berlinTime{kForkDisabled};
    uint64_t londonTime{kForkDisabled};    // EIP-1559
    uint64_t parisTime{kForkDisabled};     // The Merge (PoS)
    uint64_t shanghaiTime{kForkDisabled};  // EIP-4895 withdrawals
    uint64_t cancunTime{kForkDisabled};    // EIP-4844 blobs
    uint64_t pragueTime{kForkDisabled};    // EIP-7702 etc.
    uint64_t osakaTime{kForkDisabled};
    // EIP-7892 blob-parameter-only forks: no EVM revision change (execution
    // stays Osaka), but they bump the EIP-7840 blob schedule — the executor
    // picks it up through ledgerConfig.blobSchedule, stamped per block by
    // fillExecutionLedgerConfig below.
    uint64_t bpo1Time{kForkDisabled};
    uint64_t bpo2Time{kForkDisabled};
    // EIP-6110 deposit contract for the Prague+ requestsHash cross-check
    // (EthereumRequests.h). Defaults to the Ethereum mainnet address; other chains
    // override it through [ethereum] deposit_contract_address (config.ini).
    bcos::Address depositContractAddress = c_mainnetDepositContractAddress;
};

inline constexpr uint64_t kSecondsToMilliseconds = 1000;
inline constexpr size_t kHashBytes = 32;
inline constexpr size_t kChainIdBytes = 8;

/// The EVMC revision active for a block with the given timestamp. Activation is
/// bcos::protocol::isForkActive (bcos-rlp-protocol/EthPoSHeaderValidation.h): a
/// zero fork timestamp means "active from genesis"; an unset field (the
/// UINT64_MAX default) means the fork never activates.
///
/// Paris (the Merge) is special: geth activates it at paris_time OR as soon as
/// the chain's Terminal Total Difficulty has been reached — a PoW-configured
/// chain then mints blocks whose difficulty is 0. From that block onwards the
/// 0x44 opcode is PREVRANDAO (returns the mixHash) instead of DIFFICULTY
/// (EIP-4399). On Sepolia the TTD is reached at block 1450409, months before
/// the configured paris_time (block 1735371): those intermediate blocks carry
/// timestamp < paris_time but must execute with EVMC_PARIS. A block with
/// difficulty 0 is the per-block signal that the TTD has been passed. (A pure
/// PoS chain, parisTime == 0, is already covered by the forkTime == 0 rule;
/// its blocks are all difficulty 0 too, so the check is harmless there.)
inline evmc_revision evmcRevisionForTimestamp(
    EvmcForkTimestamps const& schedule, int64_t timestamp, u256 const& difficulty)
{
    using bcos::protocol::isForkActive;
    if (isForkActive(schedule.osakaTime, timestamp))
    {
        return EVMC_OSAKA;
    }
    if (isForkActive(schedule.pragueTime, timestamp))
    {
        return EVMC_PRAGUE;
    }
    if (isForkActive(schedule.cancunTime, timestamp))
    {
        return EVMC_CANCUN;
    }
    if (isForkActive(schedule.shanghaiTime, timestamp))
    {
        return EVMC_SHANGHAI;
    }
    // Paris: paris_time reached, or TTD passed (difficulty == 0 on a PoW chain).
    if (isForkActive(schedule.parisTime, timestamp) || difficulty == 0)
    {
        return EVMC_PARIS;
    }
    // Pre-Paris (PoW phase, e.g. Sepolia before 2022-08-22): London is the
    // latest pre-merge revision on these chains (london_time is 0 = genesis).
    if (isForkActive(schedule.londonTime, timestamp))
    {
        return EVMC_LONDON;
    }
    // Pre-London history, only on a schedule that describes it (see EvmcForkTimestamps).
    if (isForkActive(schedule.berlinTime, timestamp))
    {
        return EVMC_BERLIN;
    }
    if (isForkActive(schedule.istanbulTime, timestamp))
    {
        return EVMC_ISTANBUL;
    }
    if (isForkActive(schedule.petersburgTime, timestamp))
    {
        return EVMC_PETERSBURG;
    }
    if (isForkActive(schedule.constantinopleTime, timestamp))
    {
        return EVMC_CONSTANTINOPLE;
    }
    if (isForkActive(schedule.byzantiumTime, timestamp))
    {
        return EVMC_BYZANTIUM;
    }
    if (isForkActive(schedule.spuriousDragonTime, timestamp))
    {
        return EVMC_SPURIOUS_DRAGON;
    }
    if (isForkActive(schedule.tangerineWhistleTime, timestamp))
    {
        return EVMC_TANGERINE_WHISTLE;
    }
    if (isForkActive(schedule.homesteadTime, timestamp))
    {
        return EVMC_HOMESTEAD;
    }
    if (isForkActive(schedule.frontierTime, timestamp))
    {
        return EVMC_FRONTIER;
    }
    return EVMC_LONDON;  // pre-Paris fallback on a London-or-later schedule
}

/// u256 -> "0x"-prefixed lowercase hex string (the format buildBlockInfo parses).
inline std::string u256ToHexString(u256 const& value)
{
    std::ostringstream oss;
    oss << "0x" << std::hex << value;
    return oss.str();
}

/// Build the execution BlockHeader from an external Ethereum header. The timestamp is
/// converted seconds -> milliseconds (buildBlockInfo divides by 1000). The roots/gasUsed
/// are what we are about to verify, so they are left at their defaults here.
inline protocol::BlockHeader::Ptr makeExecutionBlockHeader(
    protocol::EthBlockHeaderData const& ethHeader, protocol::BlockFactory& blockFactory,
    uint32_t blockVersion, EvmcForkTimestamps const& forkSchedule)
{
    auto header = blockFactory.blockHeaderFactory()->createBlockHeader();
    header->setNumber(ethHeader.number);
    header->setTimestamp(
        static_cast<int64_t>(ethHeader.timestamp) * static_cast<int64_t>(kSecondsToMilliseconds));
    header->setVersion(blockVersion);
    protocol::ParentInfo parentInfo{
        .blockNumber = ethHeader.number - 1, .blockHash = ethHeader.parentInfo.blockHash};
    header->setParentInfo(parentInfo);
    header->setCoinbase(ethHeader.coinbase);
    header->setPrevRandao(ethHeader.prevRandao);
    header->setGasLimit(ethHeader.gasLimit);
    // Carry the FULL Ethereum header in the Tars header so the committed ledger
    // block round-trips back to the exact same RLP on resume (the resume anchor
    // re-encodes the stored header and must reproduce the chain's header hash).
    header->setStateRoot(ethHeader.stateRoot);
    header->setTxsRoot(ethHeader.txsRoot);
    header->setReceiptsRoot(ethHeader.receiptsRoot);
    header->setLogsBloom(
        bcos::bytesConstRef(ethHeader.logsBloom.data(), ethHeader.logsBloom.size()));
    header->setDifficulty(ethHeader.difficulty);
    header->setGasUsed(ethHeader.gasUsed);
    header->setNonce(ethHeader.nonce);
    header->setExtraData(ethHeader.extraData);
    header->setUncleHash(ethHeader.uncleHash);
    if (ethHeader.baseFee)
    {
        header->setBaseFee(*ethHeader.baseFee);
    }
    if (ethHeader.withdrawalsHash)
    {
        header->setWithdrawalsRoot(*ethHeader.withdrawalsHash);
    }
    if (ethHeader.blobGasUsed)
    {
        header->setBlobGasUsed(*ethHeader.blobGasUsed);
    }
    if (ethHeader.excessBlobGas)
    {
        header->setExcessBlobGas(*ethHeader.excessBlobGas);
    }
    if (ethHeader.parentBeaconRoot)
    {
        header->setParentBeaconBlockRoot(*ethHeader.parentBeaconRoot);
    }
    if (ethHeader.requestsHash)
    {
        header->setRequestsHash(*ethHeader.requestsHash);
    }
    // Stamp the Eth fork version so the committed header is served as an Ethereum header:
    // combineBlockResponse only emits miner/mixHash (and the real fork-gated fields) when
    // ethBlockVersion != NON_ETH. Without this a Paris/London header (no withdrawalsRoot)
    // reads back as NON_ETH and the RPC response loses miner entirely, failing hive's
    // FixtureHeader validation. The version is derived from the chain's fork SCHEDULE at
    // the block's timestamp — the same rule the EL build lane applies
    // (finalizeEthBlockHeader stamps a schedule-derived forkVersion) — so the two lanes
    // agree by construction, not by coincidence. The agreement is safe for the RLP
    // round-trip because validateHeaderPoS's symmetric require/forbidForkField pair
    // guarantees field presence == schedule on every committed external header — and
    // the activation predicate here IS the validator's own (bcos::protocol::isForkActive),
    // so the two cannot drift apart.
    // EthBlockVersion tops out at PRAGUE (Osaka/BPO add no header fields;
    // tryEthBlockVersionFor likewise maps EVMC_OSAKA to PRAGUE). This lane is London+
    // only, so the floor is LONDON.
    // A header before London carries no baseFee (EthBlockVersion::PRE_LONDON); the field's
    // presence is the header's own era signal, the schedule the chain's.
    auto ethVersion =
        (ethHeader.baseFee.has_value() ||
            bcos::protocol::isForkActive(forkSchedule.londonTime, ethHeader.timestamp)) ?
            bcos::protocol::EthBlockVersion::LONDON :
            bcos::protocol::EthBlockVersion::PRE_LONDON;
    if (bcos::protocol::isForkActive(forkSchedule.pragueTime, ethHeader.timestamp))
    {
        ethVersion = bcos::protocol::EthBlockVersion::PRAGUE;
    }
    else if (bcos::protocol::isForkActive(forkSchedule.cancunTime, ethHeader.timestamp))
    {
        ethVersion = bcos::protocol::EthBlockVersion::CANCUN;
    }
    else if (bcos::protocol::isForkActive(forkSchedule.shanghaiTime, ethHeader.timestamp))
    {
        ethVersion = bcos::protocol::EthBlockVersion::SHANGHAI;
    }
    header->setEthBlockVersion(ethVersion);
    return header;
}

/// Overlay the per-block Ethereum EVM context (base fee, blob gas, prevRandao,
/// difficulty, revision) onto a LedgerConfig fetched from storage via
/// ledger::getLedgerConfig. Preserve its chain id from the existing chain configuration.
inline void fillExecutionLedgerConfig(protocol::EthBlockHeaderData const& ethHeader,
    ledger::LedgerConfig& config, EvmcForkTimestamps const& schedule)
{
    config.setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
    config.setEVMCRevision(
        evmcRevisionForTimestamp(schedule, ethHeader.timestamp, ethHeader.difficulty));
    // Block gas limit: the EVM's GASLIMIT opcode (0x45) must return the BLOCK's
    // gas limit (header.gasLimit), NOT the chain's tx_gas_limit system config.
    // geth's BlockContext.GasLimit is the header field; on Sepolia it is 30,000,000
    // while the FISCO system-config default is 3,000,000,000 — using the latter
    // makes contracts that store block.gasLimit fork (observed at block 2064597:
    // contract wrote 2998914560 instead of 30000000).
    config.setGasLimit({static_cast<uint64_t>(ethHeader.gasLimit), ethHeader.number});
    // Difficulty: real value for PoW (pre-merge) blocks — the EVM's DIFFICULTY
    // opcode (0x44) must return it, and the pre-Paris host maps it into
    // prev_randao (buildBlockInfo). PoS (merge+) blocks have difficulty 0.
    // Sepolia's merge block is 1735371; blocks below it are PoW.
    config.setDifficulty(ethHeader.difficulty > std::numeric_limits<int64_t>::max() ?
                             std::numeric_limits<int64_t>::max() :
                             static_cast<int64_t>(ethHeader.difficulty));

    evmc::bytes32 randao{};
    std::memcpy(randao.bytes, ethHeader.prevRandao.data(), kHashBytes);
    config.setPrevRandao(randao);

    // EIP-1559 base fee; "0x0" when absent (pre-London, though PoS chains are London+).
    config.setGasPrice(
        {ethHeader.baseFee ? u256ToHexString(*ethHeader.baseFee) : "0x0", ethHeader.number});

    // EIP-4844 blob gas (Cancun+).
    if (ethHeader.excessBlobGas)
    {
        config.setExcessBlobGas(static_cast<uint64_t>(*ethHeader.excessBlobGas));
    }
    if (ethHeader.blobGasUsed)
    {
        config.setBlobGasUsed(static_cast<uint64_t>(*ethHeader.blobGasUsed));
    }

    // EIP-7840 blob schedule for THIS block, resolved from the fork-timestamp
    // schedule: the executor's blob base fee and per-block blob gas limit read
    // it (an evmc revision tops out at Osaka and cannot express the BPO1/BPO2
    // schedule bumps). Stamped unconditionally — the executor only consults it
    // from Cancun on, and the zero entry pre-Cancun falls through to the
    // revision-keyed default.
    config.setBlobSchedule(protocol::blobScheduleForTimestamp(
        protocol::BlobForkTimes{.cancunTime = schedule.cancunTime,
            .pragueTime = schedule.pragueTime,
            .bpo1Time = schedule.bpo1Time,
            .bpo2Time = schedule.bpo2Time},
        static_cast<uint64_t>(ethHeader.timestamp)));
}

/// Block-import callers supply their configured chain id explicitly.
inline void fillExecutionLedgerConfig(protocol::EthBlockHeaderData const& ethHeader,
    ledger::LedgerConfig& config, EvmcForkTimestamps const& schedule, uint64_t chainId)
{
    fillExecutionLedgerConfig(ethHeader, config, schedule);
    // chain id -> big-endian evmc_uint256be.
    evmc_uint256be cid{};
    bcos::bytes chainIdBytes(kChainIdBytes, 0);
    bcos::toBigEndian(chainId, chainIdBytes);
    std::memcpy(cid.bytes + (kHashBytes - kChainIdBytes), chainIdBytes.data(), kChainIdBytes);
    config.setChainId(cid);
}

/// The deterministic post-execution block values that must match the header.
/// The definition lives in bcos-ledger/mpt/EthereumBlockRoots.h, shared with the Engine
/// API block builder (EngineServiceImpl::buildPayload).
using EthereumBlockComputation = ledger::mpt::EthereumBlockComputation;

// PoW (pre-merge) block reward per era (geth's accumulateRewards: FrontierBlockReward 5 ETH,
// ByzantiumBlockReward 3 ETH, ConstantinopleBlockReward 2 ETH), plus 1/32 of it per included
// uncle for the coinbase, and (uncle.number + 8 - block.number) * reward / 8 for each uncle's
// miner.
inline constexpr u256 kPoWBlockReward{2000000000000000000ull};  // 2 * 10^18 wei, Constantinople+
inline constexpr u256 kPoWBlockRewardByzantium{3000000000000000000ull};
inline constexpr u256 kPoWBlockRewardFrontier{5000000000000000000ull};

inline u256 powBlockRewardFor(evmc_revision revision)
{
    if (revision < EVMC_BYZANTIUM)
    {
        return kPoWBlockRewardFrontier;
    }
    if (revision < EVMC_CONSTANTINOPLE)
    {
        return kPoWBlockRewardByzantium;
    }
    return kPoWBlockReward;
}

// EIP-4844: blob gas per blob (2**17). Mirrors GAS_PER_BLOB in
// ethereum-executor/EVMSupport.h and kGasPerBlob in devp2p's HeaderValidator.h.
inline constexpr u256 kBlobGasPerBlob{131072};

/// Accumulate PoW block rewards (coinbase + uncles) into `view`, exactly like
/// geth's `accumulateRewards`. Only meaningful for pre-merge (PoW) blocks; PoS
/// blocks pay no rewards (the CL handles them via withdrawals).
template <class ViewType>
task::Task<void> accumulatePoWBlockRewards(ViewType& view,
    protocol::EthBlockHeaderData const& ethHeader, std::vector<bcos::bytes> const& rawUncles,
    ledger::LedgerConfig const& ledgerConfig, evmc_revision blockRevision)
{
    using namespace bcos::ledger::account;

    auto addBalance = [&](bcos::Address const& address, u256 const& amount) -> task::Task<void> {
        // EL mode: a FISCO system-address (e.g. 0x...1000) is an ordinary Ethereum account and
        // must live under the lane's logical /apps/ name so the MPT builder sees it. The
        // physical name comes from account::ethLaneAccountTableName — the lane rule ("/apps/
        // <hex>", no /sys/ routing) re-encoded to this node's layout — pinned via
        // FromTableName so Hex and Binary nodes write the same logical row.
        EVMAccount<ViewType> account(view, FromTableName{}, ethLaneAccountTableName(address));
        // Register the account table (SYS_TABLES) so the executor's
        // readAccountImpl can see it: it decides existence via the flat fields,
        // but the write-back path (applyToStorage) still needs a registered
        // table for the account to persist. A coinbase/uncle address that only
        // ever received block rewards would otherwise stay unregistered.
        if (!co_await account.exists())
        {
            co_await account.create();
        }
        u256 balance = co_await account.balance();
        co_await account.setBalance(balance + amount);
    };

    // Uncle inclusion rewards: the miner of each uncle gets
    // (uncle.number + 8 - block.number) * blockReward / 8; the coinbase gets
    // blockReward / 32 per included uncle.
    auto const blockReward = powBlockRewardFor(blockRevision);
    u256 coinbaseReward = blockReward;
    for (auto const& uncleRlp : rawUncles)
    {
        protocol::EthBlockHeader uncle;
        try
        {
            uncle.rlpDecode(bcos::bytesConstRef(uncleRlp.data(), uncleRlp.size()));
        }
        catch (bcos::codec::rlp::RlpDecodeException const& e)
        {
            // A malformed uncle must not be silently skipped: its inclusion reward is
            // part of the world state, so skipping it would compute a wrong state root
            // silently. Throwing here makes the block invalid (the verifyAndCommit
            // caller turns the exception into an invalid-block result).
            BOOST_THROW_EXCEPTION(
                std::runtime_error{"EthereumBlockVerifier: malformed uncle header RLP: " +
                                   bcos::codec::rlp::rlpErrorMessage(e, "malformed header")});
        }
        auto const& uncleHeader = uncle.data();
        // Depth bounds before any reward arithmetic (geth's accumulateRewards relies
        // on verifyUncles having enforced them): the uncle must be strictly older than
        // the block and within 8 blocks of depth. Compute in SIGNED arithmetic — the
        // reward formula below runs on u256 (unsigned), so an out-of-range uncle would
        // otherwise underflow into an astronomical reward.
        auto const depth = ethHeader.number - uncleHeader.number;
        if (uncleHeader.number >= ethHeader.number || depth > 8)
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{
                "EthereumBlockVerifier: uncle number out of the valid depth range (uncle " +
                std::to_string(uncleHeader.number) + ", block " + std::to_string(ethHeader.number) +
                ")"});
        }
        u256 uncleReward = u256(static_cast<uint64_t>(8 - depth)) * blockReward / 8;
        co_await addBalance(uncleHeader.coinbase, uncleReward);
        coinbaseReward += blockReward / 32;
    }
    co_await addBalance(ethHeader.coinbase, coinbaseReward);
}

/// keccak256(rlp(uncles)) — the header's uncleHash (ommers) commitment. Each rawUncles
/// element is a COMPLETE RLP item (the uncle header's own RLP), so the list encoding is
/// their plain concatenation under a single list header. The empty list encodes to 0xc0,
/// whose keccak256 is the canonical empty-ommers hash (bcos::protocol::c_emptyOmmersHash,
/// single-sourced in bcos-rlp-protocol/EthBlockHeader.h) — the value every PoS header
/// carries, so comparing this against the header's uncleHash also enforces "PoS blocks
/// must have no uncles" with no extra rule.
inline crypto::HashType calculateUnclesHash(std::vector<bcos::bytes> const& rawUncles)
{
    if (rawUncles.empty())
    {
        return protocol::c_emptyOmmersHash;
    }
    bcos::bytes payload;
    for (auto const& uncle : rawUncles)
    {
        payload.insert(payload.end(), uncle.begin(), uncle.end());
    }
    bcos::bytes encoded;
    encoded.reserve(payload.size() + 8);
    bcos::codec::rlp::encodeHeader(
        encoded, bcos::codec::rlp::Header{.isList = true, .payloadLength = payload.size()});
    encoded.insert(encoded.end(), payload.begin(), payload.end());
    return bcos::crypto::keccak256Hash(bcos::bytesConstRef(encoded.data(), encoded.size()));
}

struct EthereumBlockVerificationResult
{
    bool valid{false};
    std::string error;
    protocol::BlockHeader::Ptr header;  ///< the FISCO execution header
    std::vector<protocol::TransactionReceipt::Ptr> receipts;
    std::vector<protocol::Transaction::Ptr> transactions;
    EthereumBlockComputation computation;
    crypto::HashType stateRoot;
};

/// Everything the shared execution phase (EthereumBlockVerifier::executeEthereumBlock)
/// produces over the caller's view: the deterministic outputs plus the commit-time
/// artifacts. `error` set means the block is INVALID (decode / execution / system-call
/// failure) — it must never be committed. A STORAGE fault instead throws
/// executor_v1::eth::EthStorageError out of executeEthereumBlock (the fail-loud
/// guard, EthStorageErrorGuard.h): a poisoned block is a build failure / SYNCING /
/// -32603 on the caller side — never INVALID, never a commit.
struct EthereumBlockExecution
{
    std::optional<std::string> error;
    /// With `error`: the positions of the transactions that failed pre-execution validation.
    /// They wrote nothing, so a builder that leaves them out gets the same execution for the
    /// rest. Empty for every other failure.
    std::vector<std::size_t> invalidTransactions;
    protocol::BlockHeader::Ptr header;  ///< the FISCO execution header
    std::vector<protocol::Transaction::Ptr> transactions;
    std::vector<protocol::TransactionReceipt::Ptr> receipts;
    EthereumBlockComputation computation;
    crypto::HashType stateRoot;
    std::optional<ledger::mpt::MPTDeltaLayer> mptDelta;
    /// Prague+: the computed EIP-7685 requestsHash (EIP-6110 deposits from the receipts
    /// plus the EIP-7002/7251 block-end system-call requests).
    std::optional<crypto::HashType> requestsHash;
    /// The EIP-7685 execution requests in engine-API form (getPayloadV4+ / newPayloadV4+
    /// executionRequests): for each NON-EMPTY request type in [deposit, withdrawal,
    /// consolidation] order, type byte ++ request_data. Empty pre-Prague. Hashing this
    /// list with engine_common's calculateRequestsHash (sha256 per entry, concatenated,
    /// sha256 again) reproduces requestsHash — that identity is what makes a built
    /// payload's round-trip through newPayloadV4 self-consistent.
    std::vector<bcos::bytes> executionRequests;
};

/// Thrown when the block to verify is not the direct child of the ledger head. A wrong-height
/// block reaching the verifier is sync-loop bookkeeping gone wrong, never a peer-supplied
/// invalid block, so the type lets the caller classify it as a deterministic failure (no
/// retry against another peer can fix it) instead of a transient one.
struct StaleOrOutOfOrderBlock : public std::runtime_error
{
    using std::runtime_error::runtime_error;
};

/// Verifies and commits one external Ethereum block. Shared by the devp2p sync path
/// and the Engine API external-payload path.
///
/// The state root is computed over the Ethereum world state (accounts + storage) via the
/// ledger MPT builder when the executor version is >= ETHEREUM_EXECUTOR_VERSION (v2); the
/// injected calculator is only a fallback for legacy (v1) executions.
///
/// NOTE: the MPT build is INCREMENTAL — it needs the parent block's trie nodes resolvable
/// through the executed view (persisted by the previous block's commit), so blocks must be
/// verified strictly in order from a known state root.
///
/// MPT pruning: the commit feeds the wired CommitObserver (step 8 of verifyAndCommit) — the
/// pre-commit hook's deletions land in the block's own WriteBatch and onCommit fires after it
/// lands, the same hook ordering as BaselineScheduler::coCommitBlock and EngineServiceImpl's
/// newPayload commit. With the default NoopCommitObserver this is a no-op.
template <class Scheduler, class Executor>
class EthereumBlockVerifier
{
public:
    using TransactionDecoder = std::function<protocol::Transaction::Ptr(bcos::bytes const&)>;
    template <class Storage>
    using StateRootCalculator = std::function<task::Task<crypto::HashType>(Storage&, uint32_t)>;

    EthereumBlockVerifier(Scheduler& scheduler, Executor& executor,
        protocol::BlockFactory& blockFactory,
        std::shared_ptr<ledger::mpt::CommitObserver> commitObserver = nullptr,
        int64_t reorgWindow = 0)
      : m_scheduler(scheduler),
        m_executor(executor),
        m_blockFactory(blockFactory),
        // MPT pruning seam (CommitObserver.h): a null observer keeps the Noop — the
        // commit path then pays nothing beyond carrying the delta.
        m_commitObserver(commitObserver ? std::move(commitObserver) :
                                          std::make_shared<ledger::mpt::NoopCommitObserver>()),
        m_reorgWindow(reorgWindow)
    {}

    /// The shallow-reorg window this verifier commits with (0 = rollback journaling
    /// disabled). Exposed so the Engine API self-built commit lane — which commits
    /// through EthEngineService, not through this class — writes the SAME rollback
    /// journal for its blocks (EthereumChainRollback.h), keeping every block in the
    /// window rewindable no matter which lane committed it.
    [[nodiscard]] int64_t reorgWindow() const { return m_reorgWindow; }

    /// MPT state root over the executed view's Ethereum world state, built incrementally
    /// from the parent block's state root. Forwards to the shared implementation
    /// (ledger::mpt::computeMptStateRoot, bcos-ledger/mpt/StateRoots.h). verifyAndCommit
    /// itself calls ledger::mpt::computeMptStateDelta (same build, delta kept for the
    /// commit observer); this root-only form remains for the verifier's tests.
    template <class ViewType>
    static task::Task<crypto::HashType> computeMptStateRoot(ViewType& view,
        crypto::HashType const& parentStateRoot, ledger::LedgerConfig const& ledgerConfig)
    {
        return ledger::mpt::computeMptStateRoot(view, parentStateRoot, ledgerConfig);
    }

    /// Execute one Ethereum block over @p view WITHOUT verifying the outputs against the
    /// header and WITHOUT committing: ledger config + per-block EVM overlay, execution
    /// header, Cancun+ block-start system calls, transaction decode + execution,
    /// EIP-4895 withdrawals, PoW block rewards, Prague+ block-end system calls, the
    /// deterministic roots and the MPT state delta. Shared by verifyAndCommit (which
    /// then verifies the outputs against the external header and commits) and by the
    /// EL block builder (IExternalPayloadVerifier::buildL1Block, which STAMPS the
    /// outputs into the header it is building) — one implementation, so a block this
    /// node builds is executed exactly the way this node would verify it.
    ///
    /// Same contract as verifyAndCommit on the MPT build: the state delta is computed
    /// EXACTLY ONCE over @p view, incrementally from parentHeader.stateRoot, and the
    /// caller owns the view's fate (verifyAndCommit pushes it; the builder stages it
    /// into the payload artifact pushed at newPayload commit time).
    ///
    /// @throws executor_v1::eth::EthStorageError at the block boundary when any
    ///         storage read anywhere in the block failed (the EthStorageErrorGuard
    ///         fail-loud channel) — the block is poisoned: the builder must not
    ///         commit it, the verifier must not judge it INVALID.
    /// What a block execution applies besides its transactions. The defaults are a real
    /// block; EEST state tests (a single transaction over a synthetic block, filled by t8n
    /// with no block reward and no system calls) turn both off.
    struct BlockExecutionOptions
    {
        bool systemCalls = true;         ///< EIP-4788/2935 block-start, EIP-7002/7251 block-end
        bool powRewards = true;          ///< pre-merge coinbase/uncle rewards
        bool branchBlockHashes = false;  ///< resolve BLOCKHASH through the selected parent view
    };

    template <class ViewType>
    task::Task<EthereumBlockExecution> executeEthereumBlock(ViewType& view,
        protocol::EthBlockHeaderData const& ethHeader,
        protocol::EthBlockHeaderData const& parentHeader,
        std::vector<bcos::bytes> const& rawTransactions,
        std::optional<std::vector<bcos::bytes>> const& rawWithdrawals,
        EvmcForkTimestamps const& forkSchedule, uint64_t chainId,
        std::vector<bcos::bytes> const& rawUncles, uint64_t mergeBlock,
        TransactionDecoder const& decoder, StateRootCalculator<ViewType> const& stateRootCalculator,
        BlockExecutionOptions options = {})
    {
        EthereumBlockExecution execution;

        // The block's shared swallowed-read recorder (EthStorageErrorGuard.h): every
        // EthereumState instance of this block — block-start/end system calls, the
        // transactions (through the executor's BlockContext), finalization — records
        // its fail-safe storage read faults here, and the checks below throw
        // EthStorageError on any. A poisoned block must never produce outputs: the
        // builder would commit a wrong stateRoot, the verifier would judge a legal
        // block INVALID. Throwing (instead of setting `error`) is what keeps the verify
        // lane away from INVALID. Declared BEFORE `fail` so the early-return error
        // paths below (which never reach the block-boundary check) are checked too.
        auto storageErrorSlot = std::make_shared<executor_v1::eth::EthStorageErrorSlot>();

        auto fail = [&](std::string message) -> task::Task<EthereumBlockExecution> {
            // A poisoned storage read on an early-failure path (e.g. a block-end
            // system call whose contract code read was swallowed) must still throw —
            // judging the block INVALID off a failed read is exactly what the
            // block-boundary check below prevents on the success path. No-op when the
            // slot is clean, so ordinary error messages pass through unchanged.
            executor_v1::eth::throwEthStorageErrorIfPoisoned(
                *storageErrorSlot, "EthereumBlockVerifier: ");
            execution.error = std::move(message);
            co_return std::move(execution);
        };

        // Ledger config (system config) + per-block EVM overlay.
        ledger::LedgerConfig ledgerConfig;
        co_await ledger::getLedgerConfig(
            view, ledgerConfig, ethHeader.number - 1, m_blockFactory.get());
        fillExecutionLedgerConfig(ethHeader, ledgerConfig, forkSchedule, chainId);

        // Execution header carrying the block context for the EVM.
        auto blockHeader = makeExecutionBlockHeader(
            ethHeader, m_blockFactory.get(), ledgerConfig.compatibilityVersion(), forkSchedule);
        execution.header = blockHeader;

        // The block's EVM revision, resolved once for every fork-gated step below
        // (system calls, withdrawals).
        auto revOpt = ledgerConfig.evmcRevisionForBlock(ethHeader.number);
        if (!revOpt)
        {
            co_return co_await fail(
                "EthereumBlockVerifier: no EVMC revision configured for the block");
        }
        const evmc_revision blockRevision = *revOpt;

        // Cancun+ block-start system calls (EIP-4788 beacon roots; EIP-2935 historical
        // block hashes from Prague). geth runs these BEFORE the block's transactions,
        // so the write must land in the view before executeBlock; from Cancun on the
        // beacon-roots contract storage is part of every block's state root, so
        // skipping this makes every Cancun+ stateRoot verification fail. The contract
        // code is already in state (deployed by ordinary pre-fork transactions — see
        // EthereumSystemCalls.h); evmone silently skips a code-less contract, per the
        // EIPs. evmone gates each contract by revision internally, so a Shanghai block
        // (rev < CANCUN) must not even call in — the gate below keeps pre-Cancun
        // behavior byte-identical to before this change.
        if (options.systemCalls && blockRevision >= EVMC_CANCUN)
        {
            // A VM of its own for the system-call round: it runs on this thread only, and
            // nothing is gained by sharing one with transaction execution.
            evmc::VM vm{evmc_create_evmone()};
            if (auto error = co_await applyBlockStartSystemCalls(
                    view, vm, ethHeader, blockRevision, storageErrorSlot);
                error.has_value())
            {
                co_return co_await fail("EthereumBlockVerifier: " + *error);
            }
        }

        // Decode every raw transaction. A failure is a hard invalid: a real block has
        // exactly one receipt per transaction, so we cannot skip any.
        auto& transactions = execution.transactions;
        transactions.reserve(rawTransactions.size());
        std::exception_ptr decodeFailure;
        std::string decodeDiag;
        for (auto const& raw : rawTransactions)
        {
            try
            {
                auto tx = decoder(raw);
                if (!tx)
                {
                    co_return co_await fail(
                        "EthereumBlockVerifier: decoder returned null for a transaction");
                }
                transactions.push_back(std::move(tx));
            }
            catch (...)
            {
                // Capture the diagnostic INSIDE the catch block: an exception is only
                // "active" there, and current_exception_diagnostic_information rethrows
                // internally (rethrow on no active exception => terminate).
                decodeFailure = std::current_exception();
                try
                {
                    std::rethrow_exception(decodeFailure);
                }
                catch (std::exception const& e)
                {
                    decodeDiag = e.what();
                }
                catch (...)
                {
                    decodeDiag = boost::current_exception_diagnostic_information();
                }
                break;
            }
        }
        if (decodeFailure)
        {
            // Surface the underlying decode error (which transaction, what failed)
            // so a new EIP-2718 type or malformed raw cannot hide behind a generic
            // message.
            auto failedIndex = transactions.size();
            auto const& badRaw = rawTransactions[failedIndex];
            co_return co_await fail(
                "EthereumBlockVerifier: transaction decode failed at index " +
                std::to_string(failedIndex) + " of " + std::to_string(rawTransactions.size()) +
                " (malformed EIP-2718 or unsupported type): " + decodeDiag + " raw=" +
                bcos::toHexStringWithPrefix(bytesConstRef(badRaw.data(), badRaw.size()))
                    .substr(0, 400));
        }

        // Execute the block. The per-block context carries the shared storage-error
        // recorder (EthStorageErrorGuard.h) and the cross-transaction blob gas budget
        // to every per-tx ExecuteContext; executors without their own BlockContext
        // (test stubs) get the EmptyBlockContext and the recorder simply stays
        // unwired — their reads do not fail.
        auto& receipts = execution.receipts;
        std::exception_ptr executeFailure;
        std::string executeDiag;
        try
        {
            typename BlockContextOf<Executor>::type blockContext{};
            if constexpr (requires { blockContext.traceBlockHashLookup; })
            {
                if (options.branchBlockHashes)
                {
                    // Record branch-view read faults and missing in-window hash rows into
                    // the block's storage-error slot before EthereumHost::get_block_hash's
                    // noexcept boundary turns them into zero; the slot check below then
                    // throws EthStorageError instead of misjudging a valid block INVALID.
                    BranchBlockHashLookup branchLookup(
                        view, m_blockFactory.get(), ethHeader.parentInfo.blockHash, parentHeader);
                    blockContext.traceBlockHashLookup =
                        [lookup = std::move(branchLookup), slot = storageErrorSlot](
                            int64_t blockNumber, int64_t currentHeight) mutable -> evmc::bytes32 {
                        try
                        {
                            return lookup(blockNumber, currentHeight);
                        }
                        catch (...)
                        {
                            if (slot)
                            {
                                slot->record(std::current_exception());
                            }
                            throw;
                        }
                    };
                }
            }
            if constexpr (requires { blockContext.storageErrorSlot = storageErrorSlot; })
            {
                blockContext.storageErrorSlot = storageErrorSlot;
            }
            if constexpr (requires {
                              m_scheduler.get().executeBlock(view, m_executor.get(), *blockHeader,
                                  transactions | ::ranges::views::indirect, ledgerConfig,
                                  blockContext);
                          })
            {
                receipts =
                    co_await m_scheduler.get().executeBlock(view, m_executor.get(), *blockHeader,
                        transactions | ::ranges::views::indirect, ledgerConfig, blockContext);
            }
            else
            {
                receipts = co_await m_scheduler.get().executeBlock(view, m_executor.get(),
                    *blockHeader, transactions | ::ranges::views::indirect, ledgerConfig);
            }
        }
        catch (...)
        {
            // Capture the diagnostic INSIDE the catch block, like the decode path
            // above: a bare "execution failed" would say nothing about which
            // transaction or condition failed.
            executeFailure = std::current_exception();
            try
            {
                std::rethrow_exception(executeFailure);
            }
            catch (std::exception const& e)
            {
                executeDiag = e.what();
            }
            catch (...)
            {
                executeDiag = boost::current_exception_diagnostic_information();
            }
        }
        if (executeFailure)
        {
            co_return co_await fail("EthereumBlockVerifier: execution failed: " + executeDiag);
        }
        // A transaction that failed pre-execution validation (intrinsic gas, funds, nonce,
        // chain id, sender code, blob rules: EthereumExecutor::validationErrorReceipt) leaves
        // a zero-gas failure receipt — no EVM step ran, while an executed transaction always
        // burns at least its intrinsic gas. Ethereum has no such receipt: the transaction is
        // invalid and so is the block (geth's ApplyTransaction returns the error and
        // Process fails). The builder reads invalidTransactions and rebuilds without them.
        for (std::size_t i = 0; i < receipts.size(); ++i)
        {
            auto const& receipt = receipts[i];
            if (receipt && receipt->status() != 0 && receipt->gasUsed() == 0)
            {
                execution.invalidTransactions.push_back(i);
            }
        }
        if (!execution.invalidTransactions.empty())
        {
            auto const first = execution.invalidTransactions.front();
            co_return co_await fail("EthereumBlockVerifier: transaction " + std::to_string(first) +
                                    " is invalid (validation status " +
                                    std::to_string(receipts[first]->status()) + ")");
        }

        // Finalize the block (EIP-4895 withdrawals, Shanghai+). geth applies the CL's
        // validator withdrawals to the recipients' balances AFTER the block's
        // transactions; this credit is part of the world state, so it must land in the
        // view before the MPT state root is computed. PoS blocks pay no block reward
        // here (pre-merge rewards are handled by accumulatePoWBlockRewards below), so
        // blockReward is always nullopt on this path.
        if (rawWithdrawals && !rawWithdrawals->empty())
        {
            std::vector<executor_v1::eth::EthWithdrawal> withdrawals;
            withdrawals.reserve(rawWithdrawals->size());
            for (auto const& raw : *rawWithdrawals)
            {
                protocol::EthWithdrawal wd;
                bool decoded = true;
                try
                {
                    wd.rlpDecode(bcos::bytesConstRef(raw.data(), raw.size()));
                }
                catch (bcos::codec::rlp::RlpDecodeException const&)
                {
                    // co_await is not permitted in a handler — flag and fail after the catch.
                    decoded = false;
                }
                if (!decoded)
                {
                    co_return co_await fail("EthereumBlockVerifier: withdrawal RLP decode failed");
                }
                auto const& d = wd.data();
                executor_v1::eth::EthWithdrawal ew;
                ew.index = d.index;
                ew.validator_index = d.validatorIndex;
                std::copy_n(d.address.begin(), sizeof(evmc_address), ew.recipient.bytes);
                ew.amount_in_gwei = d.amount;
                withdrawals.push_back(std::move(ew));
            }
            if constexpr (requires {
                              m_executor.get().finalizeBlock(view, *blockHeader, ledgerConfig,
                                  blockRevision, std::nullopt, withdrawals, storageErrorSlot);
                          })
            {
                co_await m_executor.get().finalizeBlock(view, *blockHeader, ledgerConfig,
                    blockRevision, std::nullopt, withdrawals, storageErrorSlot);
            }
            else
            {
                co_await m_executor.get().finalizeBlock(
                    view, *blockHeader, ledgerConfig, blockRevision, std::nullopt, withdrawals);
            }
        }

        // PoW (pre-merge) blocks pay the coinbase block reward (2 ETH) plus uncle
        // rewards, exactly like geth's accumulateRewards. PoS blocks (at/above
        // mergeBlock) pay none. This mutates the executed view, so it must happen
        // before the state root is computed. mergeBlock == 0 means the chain has no
        // PoW phase (pure PoS): no rewards are paid.
        //
        // TTD caveat: on merge chains (Sepolia), the terminal blocks AFTER the
        // Terminal Total Difficulty has been reached carry difficulty 0 while still
        // being pre-merge. geth stops calling accumulateRewards once the TTD is
        // reached (no more mining), so those zero-difficulty pre-merge blocks pay NO
        // block reward. We gate on difficulty != 0 to match — a nonzero-difficulty
        // pre-merge block is always mined.
        if (options.powRewards && mergeBlock > 0 &&
            static_cast<uint64_t>(ethHeader.number) < mergeBlock && ethHeader.difficulty != 0)
        {
            // A malformed uncle throws (its reward is part of the world state, so it
            // cannot be skipped) — the block is invalid, not partially rewarded.
            std::exception_ptr rewardsFailure;
            std::string rewardsDiag;
            try
            {
                co_await accumulatePoWBlockRewards(
                    view, ethHeader, rawUncles, ledgerConfig, blockRevision);
            }
            catch (...)
            {
                // Capture the diagnostic INSIDE the catch block, like the executeBlock
                // path above: the throw may be a malformed uncle RLP, an out-of-depth
                // uncle, or a storage error from EVMAccount — a fixed "decode failed"
                // message would send the operator after the wrong cause.
                rewardsFailure = std::current_exception();
                try
                {
                    std::rethrow_exception(rewardsFailure);
                }
                catch (std::exception const& e)
                {
                    rewardsDiag = e.what();
                }
                catch (...)
                {
                    rewardsDiag = boost::current_exception_diagnostic_information();
                }
            }
            if (rewardsFailure)
            {
                co_return co_await fail(
                    "EthereumBlockVerifier: PoW block rewards failed: " + rewardsDiag);
            }
        }

        // Prague+ block-end system calls (EIP-7002 withdrawal requests, EIP-7251
        // consolidation requests). geth runs these AFTER the block's transactions and
        // withdrawals, so the call must land after the withdrawals/rewards above and
        // before the state root is computed: the contracts' storage updates are part
        // of the block's world state. evmone gates by revision internally; the
        // explicit PRAGUE gate keeps Cancun/Shanghai behavior identical to before this
        // change.
        //
        // The returned requests feed the EIP-7685 requestsHash (cross-checked against
        // the header in verifyAndCommit; STAMPED into the header by the block
        // builder), assembled with the EIP-6110 deposit requests collected from the
        // receipts (deposit-contract address is per-chain: forkSchedule carries it).
        if (options.systemCalls && blockRevision >= EVMC_PRAGUE)
        {
            evmc::VM vm{evmc_create_evmone()};
            auto blockEnd = co_await applyBlockEndSystemCalls(
                view, vm, ethHeader, blockRevision, storageErrorSlot);
            if (blockEnd.error.has_value())
            {
                co_return co_await fail("EthereumBlockVerifier: " + *blockEnd.error);
            }
            auto depositRequestsData =
                collectDepositRequestsData(receipts, forkSchedule.depositContractAddress);
            if (!depositRequestsData.has_value())
            {
                co_return co_await fail(
                    "EthereumBlockVerifier: malformed deposit contract log (EIP-6110)");
            }
            execution.requestsHash = calculateRequestsHash(*depositRequestsData, blockEnd.requests);
            // The same requests in engine-API executionRequests form (getPayloadV4+):
            // non-empty types only, in [deposit, withdrawal, consolidation] order,
            // each entry type byte ++ request_data. engine_common's
            // calculateRequestsHash over this list reproduces requestsHash.
            if (!depositRequestsData->empty())
            {
                bcos::bytes entry;
                entry.reserve(1 + depositRequestsData->size());
                entry.push_back(static_cast<uint8_t>(executor_v1::eth::EthRequests::Type::deposit));
                entry.insert(entry.end(), depositRequestsData->begin(), depositRequestsData->end());
                execution.executionRequests.push_back(std::move(entry));
            }
            for (auto const& request : blockEnd.requests)
            {
                auto const& data = request.data();
                if (data.empty())
                {
                    continue;
                }
                bcos::bytes entry;
                entry.reserve(1 + data.size());
                entry.push_back(static_cast<uint8_t>(request.type()));
                entry.insert(entry.end(), data.begin(), data.end());
                execution.executionRequests.push_back(std::move(entry));
            }
        }

        // Block-boundary storage-fault check (EthStorageErrorGuard.h): every execution
        // step above ran with the shared recorder, so a single swallowed storage read
        // anywhere in the block poisons it here. Throwing (not `error`) keeps both
        // lanes honest: the builder's caller fails the build without committing, the
        // verifier's caller maps the exception to SYNCING / -32603 — a poisoned block
        // is never committed and never judged INVALID.
        executor_v1::eth::throwEthStorageErrorIfPoisoned(
            *storageErrorSlot, "EthereumBlockVerifier: ");

        // Fill cumulativeGasUsed + logsBloom (v2) and compute the deterministic roots.
        execution.computation = co_await computeEthereumRoots(
            receipts, transactions | ::ranges::views::indirect, rawTransactions);

        // State root over the executed view. v2: the Ethereum world-state MPT root
        // (accounts + storage, incrementally from the parent root) via the shared
        // ledger helper, keeping the node delta for the commit observer hooks; v1: the
        // injected legacy fold. The per-hash refCountDeltas tally runs only when the
        // wired observer counts references (CommitObserver::needsRefCountDeltas) —
        // with the Noop observer the tally is skipped and the delta is simply never
        // read.
        if (ledgerConfig.executorVersion() >= ledger::ETHEREUM_EXECUTOR_VERSION)
        {
            execution.mptDelta =
                co_await ledger::mpt::computeMptStateDelta(view, parentHeader.stateRoot,
                    ledgerConfig, m_commitObserver->needsRefCountDeltas(), blockRevision);
            execution.stateRoot = execution.mptDelta->stateRoot;
        }
        else
        {
            execution.stateRoot = co_await stateRootCalculator(view, blockHeader->version());
        }
        co_return execution;
    }
    /// Execute `ethHeader` and verify its commitments. Versioned storage executes on the
    /// resolved parent view; finalize=false retains an attached candidate owned by this
    /// verifier, to be finalized or discarded later through this verifier's finalizeUpTo /
    /// discardLeaf / discardBranch (or a further verifyAndCommit that finalizes a descendant).
    /// FIFO storage delegates to the legacy path and rejects finalize=false.
    ///
    /// @tparam GlobalStateStorage MultiLayerStorage-like: fork()/pushView()/mergeBackStorage()
    ///         for FIFO, or viewAt()/attach()/finalizeUpToWithHooks() for versioned storage
    /// @param rawUncles raw uncle-header RLP elements (PoW blocks only; empty on PoS)
    /// @param mergeBlock first PoS (merge) block number; blocks below it are PoW and
    ///        receive coinbase/uncle rewards, blocks at or above it pay none
    /// @param stateRootCalculator computes the block's state root over the executed view
    template <class GlobalStateStorage>
    task::Task<EthereumBlockVerificationResult> verifyAndCommit(
        GlobalStateStorage& globalStateStorage, ledger::LedgerInterface& ledger,
        protocol::EthBlockHeaderData const& ethHeader,
        protocol::EthBlockHeaderData const& parentHeader,
        std::vector<bcos::bytes> const& rawTransactions,
        std::optional<std::vector<bcos::bytes>> const& rawWithdrawals,
        EvmcForkTimestamps const& forkSchedule, uint64_t chainId,
        std::vector<bcos::bytes> const& rawUncles, uint64_t mergeBlock,
        TransactionDecoder const& decoder,
        StateRootCalculator<typename GlobalStateStorage::ViewType> const& stateRootCalculator,
        bool finalize = true)
    {
        if constexpr (!VersionedStorage<GlobalStateStorage>)
        {
            if (!finalize)
            {
                EthereumBlockVerificationResult result;
                result.error =
                    "EthereumBlockVerifier: FIFO storage does not support "
                    "finalize=false candidates";
                co_return result;
            }
            co_return co_await verifyAndCommitLegacy(globalStateStorage, ledger, ethHeader,
                parentHeader, rawTransactions, rawWithdrawals, forkSchedule, chainId, rawUncles,
                mergeBlock, decoder, stateRootCalculator);
        }
        else
        {
            EthereumBlockVerificationResult result;
            auto fail = [&](std::string message) -> task::Task<EthereumBlockVerificationResult> {
                result.valid = false;
                result.error = std::move(message);
                co_return std::move(result);
            };

            // Serializes parent resolution, execution and attach. This instance is shared between
            // devp2p sync and the Engine external-payload lane. (The lock also keeps its original
            // role —
            // serializing the commit section's [prepare -> merge -> onCommit] triple.)
            auto commitLock = co_await m_commitMutex.lock();

            // 1b. Parent-relative consensus validation (EIP-1559 base fee, EIP-4844/7918
            //     excess blob gas, gas-limit bound and minimum, strictly increasing
            //     timestamp, gasUsed <= gasLimit, blobGasUsed cap, fork-gated field
            //     presence): the SAME implementation the devp2p sync lane applies at
            //     HeaderChain (bcos-rlp-protocol/EthPoSHeaderValidation.h, re-exported by
            //     bcos-devp2p/sync/HeaderValidator.h), mapped field-by-field from the
            //     EvmcForkTimestamps schedule — 0 means "active from genesis" and
            //     UINT64_MAX "never" in both representations. The devp2p lane validates
            //     every header before import, so for it this recheck is an identity; the
            //     Engine API newPayload lane had NO such check — a CL-pushed header could
            //     carry a baseFee/blobGas/gasLimit the network lane would have rejected.
            //     Runs BEFORE the height guard: the check is stateless (header vs parent
            //     header only), cheap, and must fire before the guard's shallow-reorg
            //     branch can rewind committed state for a block that is invalid anyway.
            protocol::PoSChainConfig const posChainConfig{.chainId = chainId,
                .londonTime = forkSchedule.londonTime,
                .shanghaiTime = forkSchedule.shanghaiTime,
                .cancunTime = forkSchedule.cancunTime,
                .pragueTime = forkSchedule.pragueTime,
                .osakaTime = forkSchedule.osakaTime,
                .bpo1Time = forkSchedule.bpo1Time,
                .bpo2Time = forkSchedule.bpo2Time,
                .mergeBlock = mergeBlock};
            if (auto headerCheck =
                    protocol::validateHeaderPoS(ethHeader, parentHeader, posChainConfig);
                !headerCheck.valid)
            {
                co_return co_await fail("EthereumBlockVerifier: " + headerCheck.error);
            }

            validateParentLink(ethHeader, parentHeader);
            auto parentSnapshot = co_await viewAtParentSnapshot(globalStateStorage,
                m_blockFactory.get(), ethHeader.parentInfo.blockHash, parentHeader.number);
            if (!parentSnapshot)
            {
                BOOST_THROW_EXCEPTION(StaleOrOutOfOrderBlock{
                    "EthereumBlockVerifier: parent state is not available in "
                    "the storage tree; not the ledger head + 1"});
            }
            auto const parentGeneration = parentSnapshot->generation;
            auto view = std::move(parentSnapshot->view);
            view.newMutable();

            // 2-6. Execute the block over the forked view: the SHARED implementation
            //      (executeEthereumBlock) that the EL block builder (Engine API
            //      forkchoiceUpdated -> buildL1Block through the IExternalPayloadVerifier
            //      seam) also runs, so a block this node builds is executed byte-identically
            //      to a block it verifies.
            auto execution = co_await executeEthereumBlock(view, ethHeader, parentHeader,
                rawTransactions, rawWithdrawals, forkSchedule, chainId, rawUncles, mergeBlock,
                decoder, stateRootCalculator, BlockExecutionOptions{.branchBlockHashes = true});
            if (execution.error.has_value())
            {
                co_return co_await fail(std::move(*execution.error));
            }
            result.header = execution.header;
            result.transactions = execution.transactions;
            result.receipts = execution.receipts;
            result.computation = execution.computation;
            result.stateRoot = execution.stateRoot;
            if (auto error =
                    verifyAgainstHeader(ethHeader, execution.computation, execution.stateRoot,
                        rawWithdrawals, rawUncles, execution.transactions, execution.requestsHash);
                error.has_value())
            {
                co_return co_await fail(std::move(*error));
            }
            auto mptDelta = std::move(execution.mptDelta);

            std::optional<RollbackJournal> rollbackJournal;
            if (m_reorgWindow > 0)
            {
                auto parentState = globalStateStorage.viewAt(ethHeader.parentInfo.blockHash);
                if (!parentState)
                {
                    BOOST_THROW_EXCEPTION(StaleOrOutOfOrderBlock{
                        "EthereumBlockVerifier: parent state changed before rollback journaling"});
                }
                rollbackJournal = co_await captureRollbackJournal(view, *parentState);
            }

            typename GlobalStateStorage::MutableStorage prewriteStorage;
            {
                auto block = m_blockFactory.get().createBlock();
                result.header->setRLPHash(bcos::protocol::ethHeaderHash(ethHeader));
                block->setBlockHeader(result.header);
                auto const& bloom = result.computation.logsBloom;
                block->setLogsBloom(bcos::bytesConstRef(bloom.data(), bloom.size()));
                for (auto const& tx : result.transactions)
                {
                    block->appendTransaction(tx);
                }
                for (auto const& receipt : result.receipts)
                {
                    block->appendReceipt(receipt);
                }
                auto blockTxs = std::make_shared<protocol::ConstTransactions>(
                    result.transactions | std::ranges::views::transform([](auto const& tx) {
                        return protocol::Transaction::ConstPtr(tx);
                    }) |
                    std::ranges::to<std::vector>());
                auto const parentTotals =
                    co_await ledger::getTransactionCount(view, ledger::fromStorage);
                co_await ledger::prewriteBlockToBuffer(ledger, blockTxs, block, prewriteStorage,
                    std::nullopt, true, std::pair{parentTotals.total, parentTotals.failed}, true);
                // Withdrawals row presence follows the verified header's withdrawalsHash
                // (not the optional caller container): a pre-Shanghai block must never get
                // a row from an empty list, so duplicate deliveries agree. When the header
                // has withdrawalsHash, verifyAgainstHeader already required rawWithdrawals.
                if (ethHeader.withdrawalsHash.has_value())
                {
                    bcos::bytes withdrawalsPayload;
                    for (auto const& withdrawal : *rawWithdrawals)
                    {
                        withdrawalsPayload.insert(
                            withdrawalsPayload.end(), withdrawal.begin(), withdrawal.end());
                    }
                    bcos::bytes encodedWithdrawals;
                    encodedWithdrawals.reserve(withdrawalsPayload.size() + 8);
                    bcos::codec::rlp::encodeHeader(
                        encodedWithdrawals, bcos::codec::rlp::Header{.isList = true,
                                                .payloadLength = withdrawalsPayload.size()});
                    encodedWithdrawals.insert(encodedWithdrawals.end(), withdrawalsPayload.begin(),
                        withdrawalsPayload.end());
                    storage::Entry withdrawalsEntry;
                    withdrawalsEntry.set(std::move(encodedWithdrawals));
                    co_await storage2::writeOne(prewriteStorage,
                        executor_v1::StateKey{
                            ledger::SYS_NUMBER_2_WITHDRAWALS, std::to_string(ethHeader.number)},
                        std::move(withdrawalsEntry));
                }
                if (rollbackJournal)
                {
                    co_await writeRollbackJournalRows(
                        prewriteStorage, ethHeader.number, *rollbackJournal, m_reorgWindow);
                }
                auto const blockHash = bcos::protocol::ethHeaderHash(ethHeader);
                std::vector<typename GlobalStateStorage::LayerPtr> layers;
                layers.reserve(2);
                layers.emplace_back(view.m_mutableStorage);
                layers.emplace_back(std::make_shared<typename GlobalStateStorage::MutableStorage>(
                    std::move(prewriteStorage)));
                // Candidate lifecycle is owned by this verifier: candidates are created only
                // here (with complete state and ledger prewrite layers), and later finalize or
                // discard must go through this verifier's methods under m_commitMutex. Layers
                // and delta are local objects never exposed as mutable pointers to callers.
                // storage.attach is idempotent for an existing (id, parent) pair, so a retry
                // after a failed merge keeps the originally attached layers and delta.
                bool pendingInserted = false;
                try
                {
                    if (mptDelta)
                    {
                        auto delta =
                            std::make_shared<ledger::mpt::MPTDeltaLayer>(std::move(*mptDelta));
                        pendingInserted = m_pending
                                              .try_emplace(blockHash,
                                                  PendingCommit{ethHeader.number, std::move(delta)})
                                              .second;
                    }
                    globalStateStorage.attach(blockHash, ethHeader.parentInfo.blockHash,
                        std::move(layers), parentGeneration);
                }
                catch (...)
                {
                    if (pendingInserted)
                    {
                        m_pending.erase(blockHash);
                    }
                    throw;
                }
            }

            if (finalize)
            {
                co_await finalizeUpToLocked(
                    globalStateStorage, bcos::protocol::ethHeaderHash(ethHeader), commitLock);
            }
            result.valid = true;
            co_return std::move(result);
        }
    }

private:
    /// The header must name the supplied parent hash and height. Both verification lanes
    /// need this identity check before they can trust the parent state they execute over.
    static void validateParentLink(protocol::EthBlockHeaderData const& ethHeader,
        protocol::EthBlockHeaderData const& parentHeader)
    {
        auto const expectedParentHash = bcos::protocol::ethHeaderHash(parentHeader);
        if (ethHeader.number != parentHeader.number + 1 ||
            ethHeader.parentInfo.blockHash != expectedParentHash)
        {
            BOOST_THROW_EXCEPTION(StaleOrOutOfOrderBlock{
                "EthereumBlockVerifier: block does not extend the supplied parent; not the "
                "ledger "
                "head + 1 (number " +
                std::to_string(ethHeader.number) + ", parentNumber " +
                std::to_string(parentHeader.number) + ", parentHash " +
                ethHeader.parentInfo.blockHash.hex() + ", suppliedParentHash " +
                expectedParentHash.hex() + ")"});
        }
    }


    template <class GlobalStateStorage>
    task::Task<EthereumBlockVerificationResult> verifyAndCommitLegacy(
        GlobalStateStorage& globalStateStorage, ledger::LedgerInterface& ledger,
        protocol::EthBlockHeaderData const& ethHeader,
        protocol::EthBlockHeaderData const& parentHeader,
        std::vector<bcos::bytes> const& rawTransactions,
        std::optional<std::vector<bcos::bytes>> const& rawWithdrawals,
        EvmcForkTimestamps const& forkSchedule, uint64_t chainId,
        std::vector<bcos::bytes> const& rawUncles, uint64_t mergeBlock,
        TransactionDecoder const& decoder,
        StateRootCalculator<typename GlobalStateStorage::ViewType> const& stateRootCalculator)
    {
        EthereumBlockVerificationResult result;
        auto fail = [&](std::string message) -> task::Task<EthereumBlockVerificationResult> {
            result.valid = false;
            result.error = std::move(message);
            co_return std::move(result);
        };

        // Held from before the height guard to the end of the commit: this instance is
        // shared between the devp2p sync loop and the Engine API external-payload lane,
        // and two concurrent calls could otherwise BOTH pass the head+1 check below and
        // double-commit the same height. (The lock also keeps its original role —
        // serializing the commit section's [prepare -> merge -> onCommit] triple.)
        auto commitLock = co_await m_commitMutex.lock();

        // 1b. Parent-relative consensus validation (EIP-1559 base fee, EIP-4844/7918
        //     excess blob gas, gas-limit bound and minimum, strictly increasing
        //     timestamp, gasUsed <= gasLimit, blobGasUsed cap, fork-gated field
        //     presence): the SAME implementation the devp2p sync lane applies at
        //     HeaderChain (bcos-rlp-protocol/EthPoSHeaderValidation.h, re-exported by
        //     bcos-devp2p/sync/HeaderValidator.h), mapped field-by-field from the
        //     EvmcForkTimestamps schedule — 0 means "active from genesis" and
        //     UINT64_MAX "never" in both representations. The devp2p lane validates
        //     every header before import, so for it this recheck is an identity; the
        //     Engine API newPayload lane had NO such check — a CL-pushed header could
        //     carry a baseFee/blobGas/gasLimit the network lane would have rejected.
        //     Runs BEFORE the height guard: the check is stateless (header vs parent
        //     header only), cheap, and must fire before the guard's shallow-reorg
        //     branch can rewind committed state for a block that is invalid anyway.
        protocol::PoSChainConfig const posChainConfig{.chainId = chainId,
            .londonTime = forkSchedule.londonTime,
            .shanghaiTime = forkSchedule.shanghaiTime,
            .cancunTime = forkSchedule.cancunTime,
            .pragueTime = forkSchedule.pragueTime,
            .osakaTime = forkSchedule.osakaTime,
            .bpo1Time = forkSchedule.bpo1Time,
            .bpo2Time = forkSchedule.bpo2Time,
            .mergeBlock = mergeBlock};
        if (auto headerCheck = protocol::validateHeaderPoS(ethHeader, parentHeader, posChainConfig);
            !headerCheck.valid)
        {
            co_return co_await fail("EthereumBlockVerifier: " + headerCheck.error);
        }

        // 1. Fork the execution view, then the height guard.
        auto view = globalStateStorage.fork();
        view.newMutable();

        // 1a. Height guard: the block must be the DIRECT child of the ledger head
        //     this call commits on top of; a replay or gap throws before any
        //     execution or commit. Without it, a replayed block (number <= head)
        //     executes against a NEWER state fork — and a state-neutral empty
        //     block could verify and be RE-COMMITTED, since the commit's
        //     prewriteBlockToBuffer unconditionally writes SYS_KEY_CURRENT_NUMBER
        //     = N, rewinding the ledger head into a permanent stall — while a gap
        //     (number > head + 1) breaks the incremental MPT build, which needs
        //     the parent block's trie nodes from the immediately-preceding
        //     commit. The head (the SYS_CURRENT_STATE / SYS_KEY_CURRENT_NUMBER
        //     row the commit maintains) is read through the freshly forked view
        //     with the tag-based ledger::getCurrentBlockNumber(view, fromStorage)
        //     overload — the one designed for views (BaselineScheduler reads the
        //     head the same way) — so the guard cannot disagree with the commit
        //     target. A missing row reads as -1 (empty chain), keeping the
        //     first-sync-from-genesis path (head 0 -> block 1) intact. The view
        //     is purely local until step 8's pushView, so throwing discards it
        //     with zero state pollution. Before throwing, a stale block whose
        //     parent IS the canonical block at number-1 gets ONE shallow-reorg
        //     retry (window permitting): roll back to number-1 and re-fork — see
        //     the retry block below. Throwing (rather than an invalid
        //     result) matches the caller contract: a wrong-height block reaching
        //     this point is a sync-loop bug, not a peer-supplied invalid block —
        //     hence the typed StaleOrOutOfOrderBlock, so the caller classifies it
        //     as a deterministic failure rather than a transient one.
        auto currentNumber = co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
        if (ethHeader.number != currentNumber + 1)
        {
            // Shallow-reorg retry (Phase 3, EthereumChainRollback.h): a block at or below the
            // head is stale ONLY when it does not extend the canonical chain — when its parent
            // IS the canonical block at number-1, this is a sibling fork arriving through
            // devp2p/engine (a reorg of depth head-(number-1)). Within the reorg window, roll
            // the committed chain back to number-1 and re-run the height guard ONCE; outside
            // it (window disabled, too deep, journal missing, or the parent is NOT canonical —
            // a side-branch block we cannot place) fall through to the original throw.
            bool retryReady = false;
            if (m_reorgWindow > 0 && ethHeader.number > 0 && ethHeader.number <= currentNumber)
            {
                auto const rollbackDepth = currentNumber - ethHeader.number + 1;
                if (rollbackDepth <= m_reorgWindow)
                {
                    auto const canonicalParentHash = co_await ledger::getBlockHash(
                        view, ethHeader.number - 1, ledger::fromStorage);
                    if (canonicalParentHash &&
                        *canonicalParentHash == bcos::protocol::ethHeaderHash(parentHeader))
                    {
                        co_await rollbackChainLocked(globalStateStorage, ethHeader.number - 1);
                        // Re-fork: the rolled-back state must be the view's backend.
                        view = globalStateStorage.fork();
                        view.newMutable();
                        currentNumber =
                            co_await ledger::getCurrentBlockNumber(view, ledger::fromStorage);
                        retryReady = (ethHeader.number == currentNumber + 1);
                    }
                }
            }
            if (!retryReady)
            {
                BOOST_THROW_EXCEPTION(StaleOrOutOfOrderBlock{
                    "EthereumBlockVerifier: block number " + std::to_string(ethHeader.number) +
                    " is not the ledger head + 1 (head " + std::to_string(currentNumber) +
                    "): refusing to execute a stale (already committed) or out-of-order block"});
            }
        }

        // 2-6. Execute the block over the forked view: the SHARED implementation
        //      (executeEthereumBlock) that the EL block builder (Engine API
        //      forkchoiceUpdated -> buildL1Block through the IExternalPayloadVerifier
        //      seam) also runs, so a block this node builds is executed byte-identically
        //      to a block it verifies.
        auto execution = co_await executeEthereumBlock(view, ethHeader, parentHeader,
            rawTransactions, rawWithdrawals, forkSchedule, chainId, rawUncles, mergeBlock, decoder,
            stateRootCalculator);
        if (execution.error.has_value())
        {
            co_return co_await fail(std::move(*execution.error));
        }
        auto& blockHeader = execution.header;
        auto& transactions = execution.transactions;
        auto& receipts = execution.receipts;
        auto& computation = execution.computation;
        auto& mptDelta = execution.mptDelta;
        auto const& computedRequestsHash = execution.requestsHash;
        result.header = blockHeader;
        result.transactions = transactions;
        result.receipts = receipts;
        result.computation = computation;
        result.stateRoot = execution.stateRoot;

        // 7. Verify against the header.
        if (auto error = verifyAgainstHeader(ethHeader, computation, result.stateRoot,
                rawWithdrawals, rawUncles, transactions, computedRequestsHash);
            error.has_value())
        {
            co_return co_await fail(std::move(*error));
        }

        // 7a. Rollback journal (Phase 3 shallow reorg, EthereumChainRollback.h): capture the
        //     pre-block values of every flat-state row this block dirtied, so a later reorg
        //     can rewind to any block inside the reorg window. Captured only AFTER the block
        //     verified (a rejected block must leave no journal) and BEFORE pushView moves the
        //     mutable layer away; pre-block values read from the committed plane. Disabled
        //     (window 0) by default — zero cost beyond the branch.
        std::optional<RollbackJournal> rollbackJournal;
        if (m_reorgWindow > 0)
        {
            auto committed = globalStateStorage.forkCommitted();
            rollbackJournal = co_await captureRollbackJournal(view, committed);
        }

        // 8. Commit: FIB-104 pattern — push the executed view, then merge the ledger
        //    prewrite buffer atomically. If anything after the push throws, roll the
        //    pushed view back (popFrontStorage) so a dirty layer never stays on the
        //    storage stack to pollute later sync rounds — the same rollback pattern
        //    BaselineScheduler::coExecuteBlock uses around pushView.
        //
        //    MPT pruning (CommitObserver.h): the observer's pre-commit hook turns the
        //    block's node delta into the deletion keys of expired "/mpt/" node rows,
        //    applied to prewriteStorage so the deletions land in the SAME WriteBatch as
        //    the block data; onCommit fires only after the batch has landed. The
        //    [prepare -> merge -> onCommit] triple runs under m_commitMutex, held from
        //    this function's entry (BaselineSchedulerMPTHelpers.h's serialization
        //    contract). A commit
        //    that fails before onCommit is retried by the sync loop and simply re-runs
        //    the hook — the pruner's staged overlay is discarded and re-derived.
        globalStateStorage.pushView(std::move(view));
        try
        {
            typename GlobalStateStorage::MutableStorage prewriteStorage;
            auto block = m_blockFactory.get().createBlock();
            // The execution header carries no Tars dataHash; prewriteBlockToBuffer
            // needs header->hash() to write SYS_NUMBER_2_HASH / SYS_HASH_2_NUMBER.
            // For an Ethereum header the canonical block hash is keccak256(rlp(header)),
            // which is exactly the value verified against the chain — inject it so the
            // ledger metadata (and the resume point) are written with the real hash.
            //
            // NOTE: BlockImpl::setBlockHeader COPIES the header's inner data, so the
            // RLP hash must be set on blockHeader BEFORE it is copied into the block.
            blockHeader->setRLPHash(bcos::protocol::ethHeaderHash(ethHeader));
            block->setBlockHeader(blockHeader);
            auto const& bloom = computation.logsBloom;
            block->setLogsBloom(bcos::bytesConstRef(bloom.data(), bloom.size()));
            for (auto const& tx : transactions)
            {
                block->appendTransaction(tx);
            }
            for (auto const& receipt : receipts)
            {
                block->appendReceipt(receipt);
            }
            auto blockTxs = std::make_shared<protocol::ConstTransactions>(
                transactions | std::ranges::views::transform([](auto const& transaction) {
                    return protocol::Transaction::ConstPtr(transaction);
                }) |
                std::ranges::to<std::vector>());
            co_await ledger::prewriteBlockToBuffer(ledger, blockTxs, block, prewriteStorage);
            // EIP-4895 withdrawals sidecar (Shanghai+): the Block structure carries no
            // withdrawals, so persist the raw per-item RLP as one number-keyed row (the
            // RLP LIST of the items) for engine_getPayloadBodies* to serve. Written
            // whenever the block carries the — possibly empty — withdrawals list; a
            // pre-Shanghai block gets no row, which is exactly how the endpoint tells
            // "pre-Shanghai" (withdrawals: null) apart from "Shanghai+, empty list".
            if (rawWithdrawals.has_value())
            {
                bcos::bytes withdrawalsPayload;
                for (auto const& withdrawal : *rawWithdrawals)
                {
                    withdrawalsPayload.insert(
                        withdrawalsPayload.end(), withdrawal.begin(), withdrawal.end());
                }
                bcos::bytes encodedWithdrawals;
                encodedWithdrawals.reserve(withdrawalsPayload.size() + 8);
                bcos::codec::rlp::encodeHeader(
                    encodedWithdrawals, bcos::codec::rlp::Header{.isList = true,
                                            .payloadLength = withdrawalsPayload.size()});
                encodedWithdrawals.insert(
                    encodedWithdrawals.end(), withdrawalsPayload.begin(), withdrawalsPayload.end());
                storage::Entry withdrawalsEntry;
                withdrawalsEntry.set(std::move(encodedWithdrawals));
                co_await storage2::writeOne(prewriteStorage,
                    executor_v1::StateKey{
                        ledger::SYS_NUMBER_2_WITHDRAWALS, std::to_string(ethHeader.number)},
                    std::move(withdrawalsEntry));
            }
            if (rollbackJournal)
            {
                // Same WriteBatch as the block data: a committed block ALWAYS has its journal.
                co_await writeRollbackJournalRows(
                    prewriteStorage, ethHeader.number, *rollbackJournal, m_reorgWindow);
            }
            if (mptDelta)
            {
                // The deletions of expired node rows land in the SAME WriteBatch as the
                // block data (crash-atomicity contract, CommitObserver.h).
                co_await prepareMPTPruneRows(
                    *m_commitObserver, ethHeader.number, *mptDelta, prewriteStorage);
            }
            co_await globalStateStorage.mergeBackStorage(prewriteStorage);
        }
        catch (...)
        {
            globalStateStorage.popFrontStorage();
            throw;
        }
        // CommitObserver timing contract: AFTER the block's WriteBatch landed. Deliberately
        // OUTSIDE the rollback try/catch (matching BaselineScheduler-tpp.h and
        // EngineServiceImpl.h): by now mergeBackStorage has landed and popped this block's
        // layer, so if an observer ever violated the no-throw contract, the catch above
        // would pop a deque that no longer holds this block and the resulting
        // NotExistsImmutableStorageError would mask the observer's own diagnostic for a
        // block that is in fact committed. onCommit must not throw (Noop and MPTPruner
        // don't); a violation propagates untouched.
        if (mptDelta)
        {
            m_commitObserver->onCommit(ethHeader.number, *mptDelta);
        }

        result.valid = true;
        co_return std::move(result);
    }

public:
    /// Discard candidate nodes and release their pending MPT deltas, serialized on m_commitMutex.
    template <VersionedStorage GlobalStateStorage>
    task::Task<std::vector<bcos::crypto::HashType>> discardLeaf(
        GlobalStateStorage& storage, bcos::crypto::HashType blockHash)
    {
        auto commitLock = co_await m_commitMutex.lock();
        auto discarded = storage.discardLeaf(blockHash);
        for (auto const& id : discarded)
        {
            m_pending.erase(id);
        }
        co_return discarded;
    }

    template <VersionedStorage GlobalStateStorage>
    task::Task<std::vector<bcos::crypto::HashType>> discardBranch(
        GlobalStateStorage& storage, bcos::crypto::HashType blockHash)
    {
        auto commitLock = co_await m_commitMutex.lock();
        auto discarded = storage.discardBranch(blockHash);
        for (auto const& id : discarded)
        {
            m_pending.erase(id);
        }
        co_return discarded;
    }

    /// Finalize a candidate previously retained with verifyAndCommit(finalize=false) up to
    /// target, merging per-candidate MPT prune rows with each node and firing onCommit and
    /// m_pending cleanup after each merge. Candidates owned by this verifier must only be
    /// finalized or discarded through these verifier methods, not directly on storage.
    template <VersionedStorage GlobalStateStorage>
    task::Task<typename GlobalStateStorage::FinalizationReport> finalizeUpTo(
        GlobalStateStorage& globalStateStorage, bcos::crypto::HashType target)
    {
        auto commitLock = co_await m_commitMutex.lock();
        co_return co_await finalizeUpToLocked(globalStateStorage, std::move(target), commitLock);
    }

private:
    template <VersionedStorage GlobalStateStorage>
    task::Task<typename GlobalStateStorage::FinalizationReport> finalizeUpToLocked(
        GlobalStateStorage& globalStateStorage, bcos::crypto::HashType target,
        task::Mutex::Guard const&)
    {
        auto prepare = [this](typename GlobalStateStorage::NodeId const& blockHash)
            -> task::Task<std::vector<typename GlobalStateStorage::LayerPtr>> {
            auto pending = m_pending.find(blockHash);
            if (pending == m_pending.end())
            {
                co_return {};
            }
            auto pruneLayer = std::make_shared<typename GlobalStateStorage::MutableStorage>();
            co_await prepareMPTPruneRows(
                *m_commitObserver, pending->second.number, *pending->second.delta, *pruneLayer);
            std::vector<typename GlobalStateStorage::LayerPtr> extraLayers;
            extraLayers.emplace_back(std::move(pruneLayer));
            co_return extraLayers;
        };
        auto done = [this](typename GlobalStateStorage::NodeId const& blockHash,
                        std::vector<typename GlobalStateStorage::NodeId> const& pruned) noexcept {
            for (auto const& prunedId : pruned)
            {
                m_pending.erase(prunedId);
            }
            auto pending = m_pending.find(blockHash);
            if (pending != m_pending.end())
            {
                m_commitObserver->onCommit(pending->second.number, *pending->second.delta);
                m_pending.erase(pending);
            }
        };
        co_return co_await globalStateStorage.finalizeUpToWithHooks(
            std::move(target), std::move(prepare), std::move(done));
    }

public:
    /// Roll the committed chain back to @p targetNumber (EL shallow reorg, Phase 3 —
    /// EthereumChainRollback.h), restoring flat state, counters and the ledger head and
    /// deleting the rolled-back blocks' number-keyed rows, then re-sync the commit observer
    /// (the MPT pruner rebuilds its counts from the new head). Serialized against
    /// verifyAndCommit on m_commitMutex. @throws RollbackRefused when the target is beyond
    /// the reorg window or a journal row is missing — the caller turns that into a resync.
    template <class GlobalStateStorage>
    task::Task<RollbackResult> rollbackChain(
        GlobalStateStorage& globalStateStorage, protocol::BlockNumber targetNumber)
    {
        auto commitLock = co_await m_commitMutex.lock();
        co_return co_await rollbackChainLocked(globalStateStorage, targetNumber);
    }

    /// Execute the block and compute the deterministic roots, without committing.
    /// Exposed for the Engine API external-payload path that needs the computation
    /// before deciding to commit. Forwards to the shared implementation
    /// (ledger::mpt::computeEthereumRoots, bcos-ledger/mpt/EthereumBlockRoots.h) that the
    /// Engine API block builder (buildPayload) also uses.
    static task::Task<EthereumBlockComputation> computeEthereumRoots(
        std::vector<protocol::TransactionReceipt::Ptr>& receipts,
        std::ranges::input_range auto const& transactions,
        std::ranges::input_range auto const& rawTransactions)
    {
        return ledger::mpt::computeEthereumRoots(receipts, transactions, rawTransactions);
    }

    /// Compare the computed values against the external header's commitments.
    /// `computedRequestsHash` is set exactly when the block executed at Prague+ (step
    /// 4c assembled it from the receipts' EIP-6110 deposits and the block-end system
    /// calls), which the requestsHash rule below mirrors against the header.
    static std::optional<std::string> verifyAgainstHeader(
        protocol::EthBlockHeaderData const& ethHeader, EthereumBlockComputation const& computation,
        crypto::HashType const& stateRoot,
        std::optional<std::vector<bcos::bytes>> const& rawWithdrawals,
        std::vector<bcos::bytes> const& rawUncles,
        std::vector<protocol::Transaction::Ptr> const& transactions,
        std::optional<crypto::HashType> const& computedRequestsHash)
    {
        if (computation.txsRoot != ethHeader.txsRoot)
        {
            return "transactionsRoot mismatch";
        }
        if (computation.receiptsRoot != ethHeader.receiptsRoot)
        {
            return "receiptsRoot mismatch (computed=" + computation.receiptsRoot.hex() +
                   " header=" + ethHeader.receiptsRoot.hex() +
                   " gasUsed=" + computation.gasUsed.str() + "/" + ethHeader.gasUsed.str() +
                   " logsBloom=" + toHex(computation.logsBloom).substr(0, 64) + "/" +
                   toHex(ethHeader.logsBloom).substr(0, 64) + ")";
        }
        if (computation.gasUsed != ethHeader.gasUsed)
        {
            return "gasUsed mismatch (computed=" + computation.gasUsed.str() +
                   " header=" + ethHeader.gasUsed.str() + ")";
        }
        if (computation.logsBloom != ethHeader.logsBloom)
        {
            return "logsBloom mismatch (computed=" + toHex(computation.logsBloom).substr(0, 64) +
                   " header=" + toHex(ethHeader.logsBloom).substr(0, 64) + ")";
        }
        if (stateRoot != ethHeader.stateRoot)
        {
            return "stateRoot mismatch (computed=" + stateRoot.hex() +
                   " header=" + ethHeader.stateRoot.hex() + ")";
        }
        // Uncle (ommers) hash: keccak256(rlp(uncles)) must match the header's uncleHash.
        // An empty uncle list hashes to the canonical empty-ommers hash
        // (protocol::c_emptyOmmersHash), which is exactly what every PoS header carries
        // — so this one comparison also rejects a PoS block that attaches uncles,
        // without a separate rule.
        if (calculateUnclesHash(rawUncles) != ethHeader.uncleHash)
        {
            return "uncleHash mismatch (computed over " + std::to_string(rawUncles.size()) +
                   " uncles, header=" + ethHeader.uncleHash.hex() + ")";
        }
        // EIP-4844 blob gas commitment (Cancun+): blobGasUsed must equal
        // GAS_PER_BLOB (131072) times the block's total blob count. Count BLOB
        // HASHES, not transactions — one type-3 transaction can carry several
        // blobs (geth recomputes the same value in block.BlobGasUsed()).
        u256 computedBlobGas = 0;
        for (auto const& transaction : transactions)
        {
            computedBlobGas += kBlobGasPerBlob * transaction->blobVersionedHashes().size();
        }
        if (ethHeader.blobGasUsed.has_value())
        {
            if (*ethHeader.blobGasUsed != computedBlobGas)
            {
                return "blobGasUsed mismatch (computed=" + computedBlobGas.str() +
                       " from blob transactions, header=" + ethHeader.blobGasUsed->str() + ")";
            }
        }
        else if (computedBlobGas != 0)
        {
            return "block carries blob transactions but the header has no blobGasUsed";
        }
        if (ethHeader.withdrawalsHash.has_value())
        {
            if (!rawWithdrawals)
            {
                return "withdrawalsHash present but the block carries no withdrawals";
            }
            std::vector<bcos::bytesConstRef> refs;
            refs.reserve(rawWithdrawals->size());
            for (auto const& withdrawal : *rawWithdrawals)
            {
                refs.emplace_back(bcos::ref(withdrawal));
            }
            if (ledger::mpt::calculateWithdrawalsRoot(refs) != *ethHeader.withdrawalsHash)
            {
                return "withdrawalsRoot mismatch";
            }
        }
        else if (rawWithdrawals && !rawWithdrawals->empty())
        {
            return "block carries withdrawals but the header has no withdrawalsHash";
        }
        // EIP-7685 requestsHash (Prague+): the executed requests (EIP-6110 deposits from
        // the receipts, EIP-7002/7251 block-end system-call outputs) must hash to the
        // header's requestsHash; a pre-Prague block must not carry one at all. For the
        // Engine API lane the header field derives from the CL's executionRequests, so
        // this is also the executionRequests-vs-execution consistency check.
        if (computedRequestsHash.has_value())
        {
            if (!ethHeader.requestsHash.has_value() ||
                *ethHeader.requestsHash != *computedRequestsHash)
            {
                return "requestsHash mismatch (computed=" + computedRequestsHash->hex() +
                       " header=" +
                       (ethHeader.requestsHash.has_value() ? ethHeader.requestsHash->hex() :
                                                             "absent") +
                       ")";
            }
        }
        else if (ethHeader.requestsHash.has_value())
        {
            return "pre-Prague block carries a requestsHash";
        }
        return std::nullopt;
    }

private:
    /// m_commitMutex must already be held (verifyAndCommit's stale-reorg retry and the public
    /// rollbackChain both are): the rollback body plus the observer re-sync.
    template <class GlobalStateStorage>
    task::Task<RollbackResult> rollbackChainLocked(
        GlobalStateStorage& globalStateStorage, protocol::BlockNumber targetNumber)
    {
        auto result = co_await rollbackCommittedChain(
            globalStateStorage, m_blockFactory.get(), targetNumber, m_reorgWindow);
        typename ledger::mpt::CommitObserver::StateRootLookup stateRootAt =
            [&globalStateStorage, this](
                protocol::BlockNumber number) -> task::Task<std::optional<bcos::h256>> {
            auto committed = committedView(globalStateStorage);
            auto block = co_await ledger::getBlockData(
                committed, number, ledger::HEADER, m_blockFactory.get());
            if (!block || !block->blockHeader())
            {
                co_return std::nullopt;
            }
            co_return std::make_optional(block->blockHeader()->stateRoot());
        };
        co_await m_commitObserver->coOnRollback(result.newHead, std::move(stateRootAt));
        co_return result;
    }

    std::reference_wrapper<Scheduler> m_scheduler;
    std::reference_wrapper<Executor> m_executor;
    std::reference_wrapper<protocol::BlockFactory> m_blockFactory;
    std::shared_ptr<ledger::mpt::CommitObserver> m_commitObserver;
    struct PendingCommit
    {
        bcos::protocol::BlockNumber number;
        std::shared_ptr<const ledger::mpt::MPTDeltaLayer> delta;
    };
    // Per-candidate MPT deltas. Entries are erased when the node finalizes, is reported pruned,
    // or is discarded through the verifier's discardLeaf/discardBranch wrappers.
    std::unordered_map<bcos::crypto::HashType, PendingCommit> m_pending;
    // EL shallow-reorg window (EthereumChainRollback.h): 0 disables journaling and the
    // stale-reorg retry entirely (the default, keeping pre-Phase-3 behavior and cost);
    // N > 0 journals every commit and allows rewinds of up to N committed blocks.
    int64_t m_reorgWindow = 0;
    // Serializes parent resolution, attach and [prepareMPTPruneRows -> merge -> onCommit]
    // against every other call on this instance, including the devp2p sync loop, the Engine
    // external-payload lane and explicit finalization. The MPTPruner stages the block's
    // counting work on one shared overlay between prepare and onCommit —
    // BaselineSchedulerMPTHelpers.h's serialization contract).
    task::Mutex m_commitMutex;
};

}  // namespace bcos::scheduler_v1
