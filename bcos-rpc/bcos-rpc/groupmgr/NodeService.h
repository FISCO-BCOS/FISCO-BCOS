/**
 *  Copyright (C) 2021 FISCO BCOS.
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
 * @brief NodeService.h
 * @file NodeService.h
 * @author: yujiechen
 * @date 2021-10-11
 */
#pragma once
#include "bcos-tool/NodeConfig.h"
#include "fisco-bcos-tars-service/Common/TarsUtils.h"
#include <bcos-framework/consensus/ConsensusInterface.h>
#include <bcos-framework/dispatcher/SchedulerInterface.h>
#include <bcos-framework/engine/AnyEngineService.h>
#include <bcos-framework/engine/DACaps.h>
#include <bcos-framework/engine/OpCanonicalReader.h>
#include <bcos-framework/ledger/LedgerInterface.h>
#include <bcos-framework/multigroup/ChainNodeInfo.h>
#include <bcos-framework/multigroup/GroupInfo.h>
#include <bcos-framework/protocol/BlobSchedule.h>
#include <bcos-framework/protocol/BlockFactory.h>
#include <bcos-framework/protocol/ServiceDesc.h>
#include <bcos-framework/storage2/AnyStorage.h>
#include <bcos-framework/sync/BlockSyncInterface.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-framework/txpool/TxPoolInterface.h>
#include <bcos-tars-protocol/client/LedgerServiceClient.h>
#include <bcos-tx-validator/CheckSet.h>
#include <bcos-utilities/Common.h>
#include <bcos-utilities/FixedBytes.h>
#include <servant/Application.h>
#include <functional>
#include <optional>
#include <utility>

namespace bcos::txpool
{
class MemPoolImpl;
}  // namespace bcos::txpool

/// Forward-declared: this header only holds a shared_ptr to it (whose deleter is type-erased at
/// construction) and the context enum above. Including the whole validator would pull the
/// scheduler, ledger and nonce-checker headers into every translation unit that links rpc.
namespace bcos::txvalidator
{
class TxValidator;
}  // namespace bcos::txvalidator

namespace bcos::rpc
{
class NodeService
{
public:
    using Ptr = std::shared_ptr<NodeService>;
    NodeService(bcos::ledger::LedgerInterface::Ptr _ledger,
        std::shared_ptr<bcos::scheduler::SchedulerInterface> _scheduler,
        bcos::txpool::TxPoolInterface::Ptr _txpool,
        bcos::consensus::ConsensusInterface::Ptr _consensus,
        bcos::sync::BlockSyncInterface::Ptr _sync, bcos::protocol::BlockFactory::Ptr _blockFactory,
        std::shared_ptr<bcos::engine::AnyEngineService> _engineService)
      : m_ledger(std::move(_ledger)),
        m_scheduler(std::move(_scheduler)),
        m_txpool(std::move(_txpool)),
        m_consensus(std::move(_consensus)),
        m_sync(std::move(_sync)),
        m_blockFactory(std::move(_blockFactory)),
        m_engineService(std::move(_engineService))
    {}
    ~NodeService() = default;

    bcos::ledger::LedgerInterface::Ptr ledger() { return m_ledger; }
    std::shared_ptr<bcos::scheduler::SchedulerInterface> scheduler() { return m_scheduler; }
    bcos::txpool::TxPoolInterface::Ptr txpool() { return m_txpool; }
    bcos::consensus::ConsensusInterface::Ptr consensus() { return m_consensus; }
    bcos::sync::BlockSyncInterface::Ptr sync() { return m_sync; }
    bcos::protocol::BlockFactory::Ptr blockFactory() { return m_blockFactory; }

    bcos::txpool::TxPoolInterface& txpoolRef() { return *m_txpool; }

    std::shared_ptr<bcos::engine::AnyEngineService>& engineService() { return m_engineService; }
    std::shared_ptr<bcos::engine::AnyEngineService> const& engineService() const
    {
        return m_engineService;
    }

    /// The DebugSelfProduce driver (config.ini [debug] enable) and the Engine driver: the
    /// in-process mempool that sendRawTransaction routes to instead of txpool. Owned by the
    /// Initializer, which outlives this NodeService, so a raw pointer is safe. Unset
    /// (nullptr) in normal mode and on tars-built nodes.
    void setMemPool(bcos::txpool::MemPoolImpl& _memPool) noexcept { m_memPool = &_memPool; }
    bool memPoolAvailable() const noexcept { return m_memPool != nullptr; }
    bcos::txpool::MemPoolImpl* memPool() const noexcept { return m_memPool; }

    /// Admission for the mempool path, set by the same wiring that sets the mempool above. The
    /// txpool path does not read it: a transaction going to the txpool is judged by the
    /// validator that pool owns, through submitTransaction.
    ///
    /// @param context PoolAdmission, or EESTReplay when [executor] eest_replay_mode is on --
    /// the context selects a column of the routing table and nothing else.
    void setAdmissionValidator(std::shared_ptr<txvalidator::TxValidator> _validator,
        txvalidator::AdmissionContext _context) noexcept
    {
        m_admissionValidator = std::move(_validator);
        m_admissionContext = _context;
    }
    std::shared_ptr<txvalidator::TxValidator> const& admissionValidator() const noexcept
    {
        return m_admissionValidator;
    }
    txvalidator::AdmissionContext admissionContext() const noexcept { return m_admissionContext; }

    /// EL-mode transaction gossip ([ethereum] tx_gossip): the announcement hook
    /// eth_sendRawTransaction invokes AFTER a successful mempool admission, with the
    /// transaction hash, its EIP-2718 type byte, the wire size and the exact wire
    /// envelope (the EIP-4844 network wrapper for a blob transaction). Type-erased so
    /// this header names no devp2p type; unset = no gossip wiring (OP / single-node /
    /// tars builds), in which case the RPC entry skips the call.
    using TxGossipAnnouncer =
        std::function<void(crypto::HashType const&, uint8_t, uint64_t, bcos::bytes const&)>;
    void setTxGossipAnnouncer(TxGossipAnnouncer announcer) noexcept
    {
        m_txGossipAnnouncer = std::move(announcer);
    }
    TxGossipAnnouncer const& txGossipAnnouncer() const noexcept { return m_txGossipAnnouncer; }

    /// Type-erased read handle over the MPT node storage for eth_getProof (M8.3): key = node
    /// hash, value = the node's raw RLP encoding, physically stored as ordinary state rows —
    /// StateKey{"/mpt/", <32 raw digest bytes>}, i.e. "/mpt/:" + digest = 38 bytes in the
    /// default column family. Build those keys ONLY with bcos-storage
    /// KeyPrefixes.h::mptNodeStateKey; the physical form is produced and parsed solely by
    /// StateKeyResolver.
    using MPTNodeReader = bcos::storage2::AnyStorage<bcos::h256, bcos::bytes>;

    /// The handle owns its key-translating adapter (storage2::makeMPTNodeReader), but the
    /// storage underneath it is borrowed — owned by the Initializer, which must outlive this
    /// NodeService. AIR wires it in AirNodeInitializer (Initializer::mptNodeReader over the
    /// committed state backend); a tars-built NodeService has no local storage, leaves it
    /// unset, and eth_getProof answers "MPT not enabled on this node".
    /// shared_ptr because AnyStorage itself is move-only and not default-constructible.
    void setMPTNodeReader(std::shared_ptr<MPTNodeReader> _reader) noexcept
    {
        m_mptNodeReader = std::move(_reader);
    }
    std::shared_ptr<MPTNodeReader> mptNodeReader() const noexcept { return m_mptNodeReader; }

    /// Type-erased read handle over the LATEST COMMITTED state plane of GlobalStateStorage
    /// (eth_getStorageAt's fork-a-view path): StateKey -> Entry, no MPT types.
    using StateStorage =
        bcos::storage2::AnyStorage<bcos::executor_v1::StateKey, bcos::executor_v1::StateValue>;

    /// Forks a fresh COMMITTED view of GlobalStateStorage and returns a handle that OWNS the
    /// forked view. Each call is a consistent point-in-time snapshot of the committed plane
    /// (cache -> committed backend) — in-flight uncommitted pending layers stay invisible, so
    /// "latest" means the last committed block, the same plane the ledger / scheduler serve
    /// for getBalance / getTransactionCount / getCode. The concrete storage is borrowed from
    /// the Initializer, so the provider must not outlive it (AIR wiring in
    /// AirNodeInitializer; a tars-built NodeService leaves it unset).
    using StateStorageProvider = std::function<std::shared_ptr<StateStorage>()>;

    void setStateStorageProvider(StateStorageProvider _provider) noexcept
    {
        m_stateStorageProvider = std::move(_provider);
    }
    StateStorageProvider const& stateStorageProvider() const noexcept
    {
        return m_stateStorageProvider;
    }

    /// The OP Engine lane's read facade (D1 §10.2): `latest` is the Engine tracker's head,
    /// blocks above the finalized tip are served from the scheduler's unfinalized window and
    /// state reads at those heights from the head chain's view. Set only on an OP node with
    /// [op_engine_rpc] (AirNodeInitializer, from EngineServiceInitializer::buildOp); null
    /// everywhere else, and every endpoint then reads the ledger exactly as before. Owns what
    /// it reads (the engine service through an aliasing shared_ptr into its holder, the
    /// scheduler through a shared_ptr), so it carries no borrow contract.
    void setOpCanonicalReader(bcos::engine::OpCanonicalReader::Ptr _reader) noexcept
    {
        m_opCanonicalReader = std::move(_reader);
    }
    bcos::engine::OpCanonicalReader::Ptr const& opCanonicalReader() const noexcept
    {
        return m_opCanonicalReader;
    }

    /// blockTag semantics: how many blocks behind "latest" the "safe" / "finalized" tags
    /// point to (wired from [web3_rpc] safe_block_depth / finalized_block_depth). Default 0
    /// — PBFT commits are final, so safe/finalized equal "latest" unless configured. Ignored
    /// on the OP lane (opCanonicalReader set): there the tags are the Engine tracker's.
    void setSafeBlockDepth(protocol::BlockNumber _depth) noexcept { m_safeBlockDepth = _depth; }
    protocol::BlockNumber safeBlockDepth() const noexcept { return m_safeBlockDepth; }
    void setFinalizedBlockDepth(protocol::BlockNumber _depth) noexcept
    {
        m_finalizedBlockDepth = _depth;
    }
    protocol::BlockNumber finalizedBlockDepth() const noexcept { return m_finalizedBlockDepth; }

    /// OP DA size caps, read by OpEngineService during payload assembly. The producer is the
    /// miner_setMaxDASize RPC handler (MinerEndpoint), registered only for a listener whose
    /// own enable_miner_api key ([engine_rpc] or [web3_rpc]) is set and wired here by
    /// AirNodeInitializer::initNodeService — that key is the gate; the handler's
    /// MethodNotFound on null daCaps() is just the Ethereum-only-node fallback.
    void setDaCaps(std::shared_ptr<bcos::engine::DACaps> caps) noexcept
    {
        m_daCaps = std::move(caps);
    }
    std::shared_ptr<bcos::engine::DACaps> daCaps() const noexcept { return m_daCaps; }
    /// MPT pruning retention window (storage.mpt_prune_window; pathdb spec §4.8), wired from
    /// the node config so historical-state endpoints can distinguish "state root pruned on
    /// schedule" from an unexpected node-storage miss. <= 0 (default): pruning disabled.
    void setMPTPruneWindow(std::int64_t _window) noexcept { m_mptPruneWindow = _window; }
    std::int64_t mptPruneWindow() const noexcept { return m_mptPruneWindow; }

    /// A genesis executor.version=2 node (the Engine driver, or [debug] enable): blob
    /// transactions arrive in their network wrapper and carry a sidecar (KZG-checked at the RPC
    /// entry). Wired by AirNodeInitializer::initNodeService from the node config.
    /// Blob ADMISSION keys on the executor version (see setExecutorVersion), not on this flag.
    void setEthereumELMode(bool _enabled) noexcept { m_ethereumELMode = _enabled; }
    bool ethereumELMode() const noexcept { return m_ethereumELMode; }

    /// Eth Engine log filters retain returned logs through the configured rollback window.
    /// The Engine prewrite commits headers, transaction hashes and receipts in the same state
    /// batch. The provider reads those rows from one committed version.
    // Caps newFilter({}) initial MultiGet and memory (~400 KiB/filter, well under the 4 MiB
    // per-filter cap) even when [ethereum].reorg_window is set up to 100,000.
    static constexpr protocol::BlockNumber c_maxEthLogReorgDepth = 4096;
    void setEthLogReorgPolicy(protocol::BlockNumber depth, StateStorageProvider snapshot) noexcept
    {
        m_ethLogReorgDepth = depth;
        m_ethLogSnapshot = std::move(snapshot);
    }
    protocol::BlockNumber ethLogReorgDepth() const noexcept { return m_ethLogReorgDepth; }
    StateStorageProvider const& ethLogSnapshot() const noexcept { return m_ethLogSnapshot; }

    /// The chain's executor_version (SYS_CONFIG), resolved by the Initializer at boot and wired
    /// by AirNodeInitializer. The RPC blob gate keys on it: executor_version==2 is the pure
    /// Ethereum executor, which admits EIP-4844; 0 defaults to refusal.
    void setExecutorVersion(int _version) noexcept { m_executorVersion = _version; }
    int executorVersion() const noexcept { return m_executorVersion; }

    void setDevp2pProtocolVersion(uint64_t version) noexcept { m_devp2pProtocolVersion = version; }
    std::optional<uint64_t> devp2pProtocolVersion() const noexcept
    {
        return m_devp2pProtocolVersion;
    }

    /// The chain's EIP-7840 blob fork schedule (cancun/prague/bpo1/bpo2 activation times, in
    /// seconds), wired by AirNodeInitializer from [fork_timestamps]. eth_blobBaseFee needs it to
    /// pick the base-fee update fraction for the head block: the per-block schedule the block
    /// verifier stamps into a LedgerConfig is not available on the RPC path, and a v2 genesis
    /// records no evmc_revision row either, so this is the only schedule source the RPC has.
    /// All entries default to "not scheduled", which yields no blob schedule (pre-Cancun).
    void setBlobForkTimes(bcos::protocol::BlobForkTimes _forks) noexcept
    {
        m_blobForkTimes = _forks;
    }
    bcos::protocol::BlobForkTimes const& blobForkTimes() const noexcept { return m_blobForkTimes; }

    void setLedgerPrx(bcostars::LedgerServicePrx const& _ledgerPrx) { m_ledgerPrx = _ledgerPrx; }

    bool unreachable()
    {
        return !bcostars::checkConnection(
            "NodeService", "unreachable", m_ledgerPrx, nullptr, false);
    }

private:
    bcos::ledger::LedgerInterface::Ptr m_ledger;
    std::shared_ptr<bcos::scheduler::SchedulerInterface> m_scheduler;
    bcos::txpool::TxPoolInterface::Ptr m_txpool;
    bcos::consensus::ConsensusInterface::Ptr m_consensus;
    bcos::sync::BlockSyncInterface::Ptr m_sync;
    bcos::protocol::BlockFactory::Ptr m_blockFactory;

    std::shared_ptr<bcos::engine::AnyEngineService> m_engineService;

    /// MPT node reader handle (owns its adapter, borrows the underlying storage); see
    /// setMPTNodeReader() for the lifetime contract.
    std::shared_ptr<MPTNodeReader> m_mptNodeReader;

    /// Latest-state view provider (owns each forked view, borrows the GlobalStateStorage);
    /// see setStateStorageProvider() for the lifetime contract.
    StateStorageProvider m_stateStorageProvider;

    /// blockTag semantics: "safe"/"finalized" point latest - depth blocks behind. Default 0
    /// = "latest" (PBFT: a committed block is final); operators opt into a lag via config.
    protocol::BlockNumber m_safeBlockDepth = 0;
    protocol::BlockNumber m_finalizedBlockDepth = 0;

    /// Raw pointer to the single-node-consensus mempool (see setMemPool for lifetime).
    bcos::txpool::MemPoolImpl* m_memPool = nullptr;

    /// MPT pruning retention window; see setMPTPruneWindow.
    std::int64_t m_mptPruneWindow = -1;
    /// Ethereum L1 EL mode; see setEthereumELMode.
    bool m_ethereumELMode = false;
    protocol::BlockNumber m_ethLogReorgDepth = 0;
    StateStorageProvider m_ethLogSnapshot;
    /// The chain's executor_version; see setExecutorVersion. 0 = unknown / pre-Ethereum.
    int m_executorVersion = 0;
    std::optional<uint64_t> m_devp2pProtocolVersion;
    bcos::protocol::BlobForkTimes m_blobForkTimes{};

    /// Shared, unlike the mempool above: the validator is built for this path alone and nothing
    /// else keeps it alive. Null until set, which is every mode that has no mempool.
    std::shared_ptr<txvalidator::TxValidator> m_admissionValidator;
    txvalidator::AdmissionContext m_admissionContext = txvalidator::AdmissionContext::PoolAdmission;

    /// EL-mode tx-gossip announce hook; see setTxGossipAnnouncer. Empty when unwired.
    TxGossipAnnouncer m_txGossipAnnouncer;

    /// Shared OP DA caps (see setDaCaps); nullptr on Ethereum-only nodes.
    std::shared_ptr<bcos::engine::DACaps> m_daCaps;

    /// OP-lane read facade (see setOpCanonicalReader); nullptr on every other lane.
    bcos::engine::OpCanonicalReader::Ptr m_opCanonicalReader;

    bcostars::LedgerServicePrx m_ledgerPrx;
};

class NodeServiceFactory
{
public:
    using Ptr = std::shared_ptr<NodeServiceFactory>;
    NodeServiceFactory() = default;
    virtual ~NodeServiceFactory() = default;
    NodeService::Ptr buildNodeService(std::string const& _chainID, std::string const& _groupID,
        bcos::group::ChainNodeInfo::Ptr _nodeInfo, bcos::tool::NodeConfig::Ptr _nodeConfig);

    void setEngineService(std::shared_ptr<bcos::engine::AnyEngineService> _engineService)
    {
        m_engineService = std::move(_engineService);
    }

    template <typename T, typename S, typename... Args>
    std::pair<std::shared_ptr<T>, S> createServicePrx(bcos::protocol::ServiceType _type,
        bcos::group::ChainNodeInfo::Ptr _nodeInfo, bcos::tool::NodeConfig::Ptr _nodeConfig,
        const Args&... _args)
    {
        auto withoutTarsFramework = _nodeConfig->withoutTarsFramework();
        auto serviceName = _nodeInfo->serviceName(_type);
        if (serviceName.size() == 0)
        {
            return std::make_pair(nullptr, nullptr);
        }
        auto prx = bcostars::createServantProxy<S>(serviceName);
        auto client = std::make_shared<T>(prx, _args...);

        return std::make_pair(client, prx);
    }

private:
    std::shared_ptr<bcos::engine::AnyEngineService> m_engineService;
};
}  // namespace bcos::rpc
