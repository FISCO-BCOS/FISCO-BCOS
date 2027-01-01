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
 * @brief Initializer for all the modules
 * @file Initializer.cpp
 * @author: yujiechen
 * @date 2021-06-11

 * @brief Initializer for all the modules
 * @file Initializer.cpp
 * @author: ancelmo
 * @date 2021-10-23
 */

#include "Initializer.h"
#include "AuthInitializer.h"
#include "BfsInitializer.h"
#include "CommittedNonceReader.h"
#include "EngineServiceInitializer.h"
#include "EthereumBlockHashLookup.h"
#include "EthereumSyncInitializer.h"
#include "ExternalPayloadVerifier.h"
#include "GlobalStateStorageInitializer.h"
#include "KeyPageStorageResolver.h"
#include "LedgerInitializer.h"
#include "MemPoolInitializer.h"
#include "OpAdmissionState.h"
#include "SchedulerInitializer.h"
#include "StorageInitializer.h"
#include "bcos-executor/src/executor/SwitchExecutorManager.h"
#include "bcos-framework/dispatcher/SchedulerInterface.h"
#include "bcos-framework/ledger/Ledger.h"
#include "bcos-framework/protocol/BlobSchedule.h"
#include "bcos-framework/storage/StorageInterface.h"
#include "bcos-ledger/LedgerMethods.h"
#include "bcos-ledger/mpt/MPTPruner.h"
#include "bcos-scheduler/src/TarsExecutorManager.h"
#include "bcos-single-consensus/SingleNodeConsensus.h"
#include "bcos-storage/MPTNodeReadStorage.h"
#include "bcos-storage/RocksDBStorage.h"
#include "bcos-task/Wait.h"
#include "bcos-utilities/Error.h"
#include "engine/bcos-engine/ClSyncCoordination.h"
#include "engine/bcos-engine/OpLedgerConfigRepublish.h"
#include "ethereum-executor/EthereumExecutor.h"
#include "fisco-bcos-tars-service/Common/TarsUtils.h"
#include "libinitializer/BaselineSchedulerInitializer.h"
#include "libinitializer/ProPBFTInitializer.h"
#include <TxPool.h>
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/hasher/AnyHasher.h>
#include <bcos-crypto/interfaces/crypto/CommonType.h>
#include <bcos-crypto/signature/key/KeyFactoryImpl.h>
#include <bcos-framework/executor/NativeExecutionMessage.h>
#include <bcos-framework/executor/ParallelTransactionExecutorInterface.h>
#include <bcos-framework/executor/PrecompiledTypeDef.h>
#include <bcos-framework/ledger/OpForkScheduleMetadata.h>
#include <bcos-framework/protocol/GlobalConfig.h>
#include <bcos-framework/protocol/Protocol.h>
#include <bcos-framework/protocol/ProtocolTypeDef.h>
#include <bcos-framework/rpc/RPCInterface.h>
#include <bcos-scheduler/src/ExecutorManager.h>
#include <bcos-scheduler/src/SchedulerManager.h>
#include <bcos-sync/BlockSync.h>
#include <bcos-table/src/StateStorageFactory.h>
#include <bcos-tars-protocol/client/GatewayServiceClient.h>
#include <bcos-tars-protocol/impl/TarsSerializable.h>
#include <bcos-tars-protocol/protocol/ExecutionMessageImpl.h>
#include <bcos-tool/NodeConfig.h>
#include <bcos-tool/NodeTimeMaintenance.h>
#include <bcos-transaction-executor/TransactionExecutorImpl.h>
#include <bcos-transaction-executor/precompiled/PrecompiledManager.h>
#include <bcos-transaction-scheduler/SchedulerParallelImpl.h>
#include <bcos-transaction-scheduler/SchedulerSerialImpl.h>
#include <bcos-txpool/txpool/utilities/SystemTransaction.h>
#include <opstack-executor/OpScheduler.h>
#include <opstack-executor/OpSchedulerSeam.h>
#include <rocksdb/slice.h>
#include <rocksdb/sst_file_reader.h>
#include <util/tc_clientsocket.h>
#include <boost/algorithm/string.hpp>
#include <boost/filesystem.hpp>
#include <boost/property_tree/ini_parser.hpp>
#include <cstddef>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <toml++/toml.hpp>
#include <vector>

#include <bcos-protocol/TransactionSubmitResultFactoryImpl.h>
#include <bcos-protocol/TransactionSubmitResultImpl.h>
#include <bcos-utilities/Common.h>

using namespace bcos;
using namespace bcos::tool;
using namespace bcos::protocol;
using namespace bcos::initializer;
namespace fs = boost::filesystem;

void Initializer::initAirNode(std::string const& _configFilePath, std::string const& _genesisFile,
    bcos::gateway::GatewayInterface::Ptr _gateway, const std::string& _logPath)
{
    initConfig(_configFilePath, _genesisFile, "", true);
    init(bcos::protocol::NodeArchitectureType::AIR, _configFilePath, _genesisFile, _gateway, true,
        _logPath);
}
void Initializer::initMicroServiceNode(bcos::protocol::NodeArchitectureType _nodeArchType,
    std::string const& _configFilePath, std::string const& _genesisFile,
    std::string const& _privateKeyPath, const std::string& _logPath)
{
    initConfig(_configFilePath, _genesisFile, _privateKeyPath, false);
    // AirNodeInitializer creates the shared pool for an AIR node; a Pro or MAX NodeService
    // process (both enter through NodeServiceApp::initNodeService) creates its own before
    // init() hands it to the executor manager, front, ledger and scheduler
    m_ioServicePool = std::make_shared<bcos::IOServicePool>(m_nodeConfig->ioThreadCount(), "io");
    // get gateway client
    auto keyFactory = std::make_shared<bcos::crypto::KeyFactoryImpl>();

    auto gatewayServiceName = m_nodeConfig->gatewayServiceName();
    auto withoutTarsFramework = m_nodeConfig->withoutTarsFramework();

    std::vector<tars::TC_Endpoint> endPoints;
    m_nodeConfig->getTarsClientProxyEndpoints(bcos::protocol::GATEWAY_NAME, endPoints);

    auto gatewayPrx = bcostars::createServantProxy<bcostars::GatewayServicePrx>(
        withoutTarsFramework, gatewayServiceName, endPoints);

    auto gateWay = std::make_shared<bcostars::GatewayServiceClient>(
        gatewayPrx, m_nodeConfig->gatewayServiceName(), keyFactory);
    init(_nodeArchType, _configFilePath, _genesisFile, gateWay, false, _logPath);
}

void Initializer::initConfig(std::string const& _configFilePath, std::string const& _genesisFile,
    std::string const& _privateKeyPath, bool _airVersion)
{
    auto nodeConfig =
        std::make_shared<NodeConfig>(std::make_shared<bcos::crypto::KeyFactoryImpl>());
    nodeConfig->loadGenesisConfig(_genesisFile);
    boost::property_tree::ptree config;
    boost::property_tree::read_ini(_configFilePath, config);
    nodeConfig->loadConfig(config);
    initConfig(std::move(nodeConfig), config, _privateKeyPath, _airVersion);
}

void Initializer::initConfig(NodeConfig::Ptr nodeConfig, boost::property_tree::ptree const& config,
    std::string const& _privateKeyPath, bool _airVersion)
{
    m_nodeConfig = std::move(nodeConfig);
    // Cross-file invariants (config.ini settings whose legality depends on the genesis
    // lane) — checkable only after BOTH files are loaded.
    m_nodeConfig->validateELModeInvariants();

    // init the protocol
    m_protocolInitializer = std::make_shared<ProtocolInitializer>();
    m_protocolInitializer->init(m_nodeConfig);
    auto privateKeyPath = m_nodeConfig->privateKeyPath();
    if (!_airVersion)
    {
        privateKeyPath = _privateKeyPath;
    }
    m_protocolInitializer->loadKeyPair(privateKeyPath);
    m_nodeConfig->loadNodeServiceConfig(
        m_protocolInitializer->keyPair()->publicKey()->hex(), config, false);
    if (!_airVersion)
    {
        // load the service config
        m_nodeConfig->loadServiceConfig(config);
    }
}

RocksDBOption getRocksDBOption(
    const tool::NodeConfig::Ptr& nodeConfig, bool optimizeLevelStyleCompaction = false)
{
    RocksDBOption option;
    option.maxWriteBufferNumber = nodeConfig->maxWriteBufferNumber();
    option.maxBackgroundJobs = nodeConfig->maxBackgroundJobs();
    option.writeBufferSize = nodeConfig->writeBufferSize();
    option.minWriteBufferNumberToMerge = nodeConfig->minWriteBufferNumberToMerge();
    option.blockCacheSize = nodeConfig->blockCacheSize();
    option.optimizeLevelStyleCompaction = optimizeLevelStyleCompaction;
    option.enableBlobFiles = nodeConfig->enableRocksDBBlob();
    option.enableDBStatistics = nodeConfig->enableStatistics();
    option.maxOpenFiles = nodeConfig->maxOpenFiles();
    return option;
}

std::shared_ptr<bcos::engine::AnyEngineService> Initializer::engineService()
{
    return m_engineServiceInitializer ? m_engineServiceInitializer->engineService() : nullptr;
}

bcos::engine::OpCanonicalReader::Ptr Initializer::opCanonicalReader()
{
    return m_engineServiceInitializer ? m_engineServiceInitializer->opCanonicalReader() : nullptr;
}

void Initializer::init(bcos::protocol::NodeArchitectureType _nodeArchType,
    std::string const& _configFilePath, std::string const& _genesisFile,
    bcos::gateway::GatewayInterface::Ptr _gateway, bool _airVersion,
    [[maybe_unused]] const std::string& _logPath)
{
    // Every driver other than PBFT is AIR-only. They skip txpool/pbft init and either wire
    // the in-process mempool into NodeService (AirNodeInitializer::setMemPool) or run a
    // devp2p sync client that only AirNodeInitializer builds; on a Pro/tars node the driver
    // would be half-assembled while sendRawTransaction still falls through to an
    // uninitialized txpool. Reject the combination at startup rather than leaving that
    // state reachable by a config flag.
    auto const blockDriver = m_nodeConfig->blockDriver();
    if (blockDriver != bcos::tool::BlockDriver::PBFT &&
        _nodeArchType != bcos::protocol::NodeArchitectureType::AIR)
    {
        BOOST_THROW_EXCEPTION(InvalidConfig() << errinfo_comment(
                                  "only the PBFT block driver is supported on Pro/tars "
                                  "deployments; the Engine API, EL sync, [debug] follow_devp2p "
                                  "and [debug] enable drivers need an AIR node"));
    }

    // The account-table migration rewrites the state RocksDB directly; on TiKV the chain
    // state does not live there, so the flag would migrate the wrong store.
    if (m_nodeConfig->migrateAccountTablesToBinary() &&
        !boost::iequals(m_nodeConfig->storageType(), "RocksDB"))
    {
        BOOST_THROW_EXCEPTION(
            InvalidConfig() << errinfo_comment(
                "[storage] migrate_account_tables_to_binary requires RocksDB storage (the "
                "state DB it rewrites); storage.type=" +
                m_nodeConfig->storageType() + " keeps its chain state elsewhere"));
    }

    // TBB global thread control
    auto tbbThreadCount = m_nodeConfig->tbbThreadCount();
    if (tbbThreadCount > 0)
    {
        m_tbbGlobalControl.emplace(
            oneapi::tbb::global_control::max_allowed_parallelism, tbbThreadCount);
        INITIALIZER_LOG(INFO) << LOG_DESC("TBB global_control set")
                              << LOG_KV("maxAllowedParallelism", tbbThreadCount);
    }

    // build the front service
    m_frontServiceInitializer = std::make_shared<FrontServiceInitializer>(
        m_nodeConfig, m_protocolInitializer, _gateway, m_ioServicePool);

    // build the storage
    auto stateDBPath = getStateDBPath(_airVersion);
    auto blockDBPath = getBlockDBPath(_airVersion);
    // build and init the pbft related modules
    auto consensusStoragePath = getConsensusStorageDBPath(_airVersion);
    INITIALIZER_LOG(INFO) << LOG_DESC("initNode") << LOG_KV("stateDBPath", stateDBPath)
                          << LOG_KV("enableSeparateBlockAndState",
                                 m_nodeConfig->enableSeparateBlockAndState())
                          << LOG_KV("storageType", m_nodeConfig->storageType())
                          << LOG_KV("consensusStoragePath", consensusStoragePath);

    bcos::storage::TransactionalStorageInterface::Ptr schedulerStorage = nullptr;
    bcos::storage::TransactionalStorageInterface::Ptr consensusStorage = nullptr;
    bcos::storage::TransactionalStorageInterface::Ptr airExecutorStorage = nullptr;

    // CheckpointRocksDBStorage owns the state RocksDB lifecycle.
    // Create it before the legacy storage so the old TransactionalStorageInterface
    // can share the same underlying ::rocksdb::DB.
    auto rocksDBOption = getRocksDBOption(m_nodeConfig);
    m_globalStateStorageInitializer =
        GlobalStateStorageInitializer::build(m_nodeConfig->storagePath(), rocksDBOption);

    // Node-local account-table encoding, handled inside LedgerInitializer::build (lane check
    // → layout-flag read → optional one-shot migration → mode publication, all before the
    // genesis write). The open DB handle is passed down: RocksDB's single-instance lock
    // forbids opening the state DB twice, and the ledger's decryption-aware config reads are
    // what determine the executor lane.
    AccountTableBoot accountTableBoot{.stateDB = m_globalStateStorageInitializer->rocksDB(),
        .migrateToBinary = m_nodeConfig->migrateAccountTablesToBinary()};

    if (boost::iequals(m_nodeConfig->storageType(), "RocksDB"))
    {
        // Share CheckpointRocksDBStorage's RocksDB with the legacy storage layer.
        // Ownership stays with GlobalStateStorage (MultiLayerStorage::m_latestBackend).
        m_storage = StorageInitializer::build(
            std::unique_ptr<::rocksdb::DB, std::function<void(::rocksdb::DB*)>>(
                &m_globalStateStorageInitializer->rocksDB(),
                [](::rocksdb::DB*) { /* lifetime managed by GlobalStateStorage */ }),
            m_protocolInitializer->dataEncryption());
        schedulerStorage = m_storage;
        consensusStorage = StorageInitializer::build(
            StorageInitializer::createRocksDB(consensusStoragePath, rocksDBOption),
            m_protocolInitializer->dataEncryption());
        airExecutorStorage = m_storage;
        if (m_nodeConfig->enableSeparateBlockAndState())
        {
            m_blockStorage = StorageInitializer::build(
                StorageInitializer::createRocksDB(blockDBPath, rocksDBOption),
                m_protocolInitializer->dataEncryption());
        }
    }
    else
    {
        throw std::runtime_error("storage type not support");
    }

    auto keyPageResolution =
        resolveKeyPageSize(*m_nodeConfig, *m_storage, m_globalStateStorageInitializer->rocksDB());
    INITIALIZER_LOG(INFO) << LOG_DESC("resolveKeyPageSize")
                          << LOG_KV("source", keyPageResolution.source)
                          << LOG_KV("keyPageSize", keyPageResolution.value)
                          << LOG_KV("tablesExamined", keyPageResolution.tablesExamined);

    // build ledger
    auto ledger = LedgerInitializer::build(m_protocolInitializer->blockFactory(), m_storage,
        m_nodeConfig, m_blockStorage, m_ioServicePool, std::move(accountTableBoot));
    ledger->setKeyPageSize(m_nodeConfig->keyPageSize());
    m_ledger = ledger;

    bcos::protocol::ExecutionMessageFactory::Ptr executionMessageFactory = nullptr;
    if (_nodeArchType == bcos::protocol::NodeArchitectureType::MAX)
    {
        executionMessageFactory =
            std::make_shared<bcostars::protocol::ExecutionMessageFactoryImpl>();
    }
    else
    {
        executionMessageFactory = std::make_shared<executor::NativeExecutionMessageFactory>();
    }

    auto transactionSubmitResultFactory =
        std::make_shared<protocol::TransactionSubmitResultFactoryImpl>();

    // One holder per process, written by whoever commits a block and read by transaction
    // admission. Created here because it outlives both and neither should own the other.
    //
    // Published once now, from the ledger as it stands at boot, rather than left empty until the
    // first commit: an empty holder has no chain id and admission fails closed on that, so a
    // restarted node would refuse every EIP-155 transaction until a block committed -- which on
    // a quiet chain is never, since nothing gets admitted to fill one. A malformed persisted
    // value (web3_chain_id, evmc_revision) throws here and refuses to start, the same fail-stop
    // the per-block refetch applies.
    m_ledgerConfigState = std::make_shared<bcos::ledger::LedgerConfigState>(
        task::syncWait(ledger::getLedgerConfig(*m_ledger)));

    // Read executor_version from the ledger ahead of the txpool/mempool wiring below (the
    // mempool's chain kind keys on it) and before wiring schedulers or Engine API.
    auto const onChainVersion =
        readOnChainExecutorVersion(*m_ledger, m_nodeConfig->executorVersion());
    if (onChainVersion.present)
    {
        INITIALIZER_LOG(INFO) << "Use ledger executor version: " << onChainVersion.version;
    }
    m_executorVersion = onChainVersion.version;

    // init the txpool
    m_txpoolInitializer = std::make_shared<TxPoolInitializer>(m_nodeConfig, m_protocolInitializer,
        m_frontServiceInitializer->front(), ledger, *m_ioServicePool->getIOService(),
        m_ioServicePool, m_ledgerConfigState);
    // Every engine lane has count and byte budgets. executor_version==2 runs the L1 fee market;
    // a v2 genesis also resolves the blob limit dynamically from the chain head's timestamp.
    // OP runs the same fee market without blobs, while FISCO keeps first-come-first-served
    // nonce admission and refuses blobs.
    bcos::txpool::MemPoolConfig memPoolConfig;
    memPoolConfig.capacity = m_nodeConfig->ethereumMempoolCapacity();
    memPoolConfig.txLifetimeMs = m_nodeConfig->ethereumMempoolTxLifetimeMinutes() * 60 * 1000;
    memPoolConfig.maxTxsPerSender = m_nodeConfig->ethereumMempoolMaxTxsPerSender();
    memPoolConfig.maxPendingTxsPerSender = m_nodeConfig->ethereumMempoolMaxPendingTxsPerSender();
    memPoolConfig.maxQueuedTxsPerSender = m_nodeConfig->ethereumMempoolMaxQueuedTxsPerSender();
    memPoolConfig.maxTransactionBytes = m_nodeConfig->ethereumMempoolMaxTransactionBytes();
    memPoolConfig.maxTotalTransactionBytes =
        m_nodeConfig->ethereumMempoolMaxTotalTransactionBytes();
    memPoolConfig.maxTotalBlobBytes = m_nodeConfig->ethereumMempoolMaxTotalBlobBytes();
    if (!bcos::ledger::isOpLaneVersion(m_executorVersion))
    {
        memPoolConfig.headHash = [state = m_ledgerConfigState] { return state->get()->hash(); };
    }
    else
    {
        using OpDelegate = bcos::executor_v1::opstack::OpScheduler<GlobalStateStorage>;
        memPoolConfig.headHash =
            [scheduler = std::weak_ptr{std::static_pointer_cast<OpDelegate>(m_opScheduler)}] {
                if (auto delegate = scheduler.lock())
                {
                    if (auto hash = delegate->canonicalHeadHash())
                    {
                        return *hash;
                    }
                }
                return crypto::HashType{};
            };
    }
    if (m_executorVersion == bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        memPoolConfig.chainKind = bcos::txpool::ChainKind::L1;
        if (m_nodeConfig->executorVersion() == bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
        {
            auto const forkSchedule = EthereumSyncInitializer::evmcForkSchedule(*m_nodeConfig);
            memPoolConfig.blobForks =
                bcos::protocol::BlobForkTimes{.cancunTime = forkSchedule.cancunTime,
                    .pragueTime = forkSchedule.pragueTime,
                    .bpo1Time = forkSchedule.bpo1Time,
                    .bpo2Time = forkSchedule.bpo2Time};
            memPoolConfig.headTimestampSeconds = [state = m_ledgerConfigState] {
                return static_cast<uint64_t>((std::max)(state->get()->timestamp(), int64_t{0})) /
                       1000;
            };
        }
    }
    else if (bcos::ledger::isOpLaneVersion(m_executorVersion))
    {
        // OP keeps pooled txs through finality for rewinds. Bound their retention.
        memPoolConfig.chainKind = bcos::txpool::ChainKind::Op;
    }
    m_memPoolInitializer = MemPoolInitializer::build(memPoolConfig);

    std::shared_ptr<bcos::scheduler::TarsExecutorManager> executorManager;

    bcos::executor::GlobalHashImpl::g_hashImpl = m_protocolInitializer->cryptoSuite()->hashImpl();

    auto baselineSchedulerConfig = m_nodeConfig->baselineSchedulerConfig();

    // Create shared PrecompiledManager and TransactionExecutorImpl
    // NOTE: The same scheduler and transactionExecutor shared_ptr is passed to both
    // BaselineSchedulerInitializer (legacy consensus path) and EngineServiceInitializer
    // (Engine API path). This assumes that only ONE path drives the scheduler at any
    // given time. If both paths need concurrent access, SchedulerParallelImpl::executeBlock
    // and TransactionExecutorImpl::executeTransaction must be audited for thread-safety
    // and guarded with a lock.
    m_precompiledManager = std::make_shared<executor_v1::PrecompiledManager>(
        m_protocolInitializer->cryptoSuite()->hashImpl());
    auto transactionExecutor = std::make_shared<executor_v1::TransactionExecutorImpl>(
        *m_protocolInitializer->blockFactory()->receiptFactory(),
        m_protocolInitializer->cryptoSuite()->hashImpl(), *m_precompiledManager);

    // EthereumExecutor (executor_version=2): pure-Ethereum execution layer driven through the
    // same scheduler prepare()/execute()/finish() pipeline as TransactionExecutorImpl.
    // The injected block-hash lookup resolves BLOCKHASH against the committed
    // global-storage backend (SYS_NUMBER_2_HASH via the ledger::getBlockHash
    // LedgerMethod), so it outlives any single block's execute view — matching the
    // semantics documented in EthereumExecutor.h. The lookup fails closed: a broken
    // backend or an out-of-window request reports an unknown block (zero hash).
    // It reads storage directly (no cache): one getBlockHash read per BLOCKHASH.
    // The 256-ancestor window is bounded by the current block height, which the
    // executor's execution context already knows (EthereumHost passes
    // m_block.number), so no storage read for the current height is needed.
    auto ethereumBlockHashLookup =
        [&backend = m_globalStateStorageInitializer->storage().latestBackend()](
            int64_t blockNumber, int64_t currentHeight) -> evmc::bytes32 {
        // The body lives in EthereumBlockHashLookup.h (shared with the
        // scheduler integration test so they exercise the same provider).
        return ethBlockHashLookupFromStorage(backend, blockNumber, currentHeight);
    };
    auto ethereumExecutor = std::make_shared<executor_v1::eth::EthereumExecutor>(
        *m_protocolInitializer->blockFactory()->receiptFactory(),
        std::move(ethereumBlockHashLookup));

    // A v2 genesis records no evmc_revision row: the EVM revision of a block is a function of
    // its timestamp over [fork_timestamps]. The block verifier stamps it per block itself; the
    // eth_call / eth_estimateGas dry run and the mempool's admission read it from here.
    ledger::EvmcRevisionSchedule evmcRevisionSchedule;
    if (m_nodeConfig->executorVersion() == bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        evmcRevisionSchedule = [schedule =
                                       EthereumSyncInitializer::evmcForkSchedule(*m_nodeConfig)](
                                   int64_t timestampSeconds, u256 const& difficulty) {
            return scheduler_v1::evmcRevisionForTimestamp(schedule, timestampSeconds, difficulty);
        };
    }

    // v1 engine on executor_version < 2; Eth on 2; Op on exactly 3.
    const bool engineApiForV1Only = (m_executorVersion < scheduler_v1::ETHEREUM_EXECUTOR_VERSION);
    // OP mode is the newest declared lane and everything above it (a value above the wired
    // slot count saturates onto the newest wired slot, see MultiVersionScheduler::setVersion).
    const bool opStackMode = (m_executorVersion >= scheduler_v1::OPSTACK_EXECUTOR_VERSION);
    // storage.mpt_prune_window on the OP lane is refused unless [debug] follow_devp2p by
    // NodeConfig::validateELModeInvariants (initConfig), ahead of the MPT pruner's boot-time
    // init below. L1 EL mode is supported: the devp2p sync commit path
    // (EthereumBlockVerifier::verifyAndCommit) feeds the same CommitObserver hooks as the
    // PBFT and Engine API paths (wired through EthereumSyncInitializer).

    // MPT pruning (storage.mpt_prune_window; pathdb spec §4.8): ONE pruner instance shared by
    // every baseline scheduler variant built below — MultiVersionScheduler activates exactly
    // one at a time, and the pruner's state (reference counts and the delete queue) is fully
    // in-memory, so sharing carries no cross-version conflict. Every pruner read hits
    // latestBackend() DIRECTLY: no cache layer may sit between the pruner and the physical
    // rows (MPTPruner.h contract). -1 (the default) disables pruning entirely: the schedulers
    // keep their built-in NoopCommitObserver.
    if (m_nodeConfig->mptPruneWindow() > 0)
    {
        auto& pruneBackend = m_globalStateStorageInitializer->storage().latestBackend();
        auto pruner = std::make_shared<
            ledger::mpt::MPTPruner<std::remove_reference_t<decltype(pruneBackend)>>>(
            pruneBackend, m_nodeConfig->mptPruneWindow());
        // Startup rebuild: nothing pruning-related is persisted, so init re-derives the counts
        // and the delete queue from the window's state roots, then handles pre-existing
        // unreachable "/mpt/" garbage as storage.mpt_prune_sweep_garbage directs: off (the
        // default) skips the scan entirely (init only logs a hint); on deletes the garbage in
        // SWEEP_DELETE_CHUNK batches while scanning (MPTPruner.h Phase 3). Throws
        // MPTInvariantViolation on a missing reachable node row; fails loudly at boot.
        auto const currentBlock = task::syncWait(ledger::getCurrentBlockNumber(*ledger));
        task::syncWait(pruner->init(
            currentBlock, m_executorVersion,
            [ledger](BlockNumber number) -> task::Task<std::optional<h256>> {
                auto block = co_await ledger::getBlockData(*ledger, number, ledger::HEADER);
                co_return block ? std::optional<h256>{block->blockHeader()->stateRoot()} :
                                  std::nullopt;
            },
            m_nodeConfig->mptPruneSweepGarbage(),
            [](uint64_t done, uint64_t total) {
                INITIALIZER_LOG(INFO) << LOG_DESC("MPT pruning: garbage sweep progress")
                                      << LOG_KV("deleted", done) << LOG_KV("total", total);
            }));

        INITIALIZER_LOG(INFO) << LOG_DESC("MPT pruning enabled")
                              << LOG_KV("window", m_nodeConfig->mptPruneWindow())
                              << LOG_KV("trackedNodes", pruner->trackedCount())
                              << LOG_KV("scheduledDeletions", pruner->pendingCount())
                              << LOG_KV("garbageDeleted", pruner->lastSweepDeleted());
        m_mptCommitObserver = std::move(pruner);
    }

    if (baselineSchedulerConfig.parallel)
    {
        auto parallelScheduler =
            std::make_shared<scheduler_v1::SchedulerParallelImpl<GlobalStateMutableStorage>>(
                m_ioServicePool);
        parallelScheduler->m_grainSize = baselineSchedulerConfig.grainSize;
        if (tbbThreadCount > 0)
        {
            parallelScheduler->m_maxConcurrency = tbbThreadCount;
        }
        std::tie(m_baselineSchedulerHolder, m_setBaselineSchedulerBlockNumberNotifier) =
            scheduler_v1::BaselineSchedulerInitializer::build(m_globalStateStorageInitializer,
                m_protocolInitializer->blockFactory(), parallelScheduler,
                m_txpoolInitializer->txpool(), transactionSubmitResultFactory, ledger,
                transactionExecutor, m_mptCommitObserver,
                blockDriver == bcos::tool::BlockDriver::PBFT);
        if (engineApiForV1Only)
        {
            m_engineServiceInitializer = EngineServiceInitializer::build(
                m_globalStateStorageInitializer, m_protocolInitializer->blockFactory(),
                parallelScheduler, transactionExecutor, m_memPoolInitializer->memPool(), ledger,
                m_ledgerConfigState, m_mptCommitObserver);
        }

        // executor_version=2: a dedicated pipeline instance for the EthereumExecutor baseline
        // scheduler. Only one scheduler version is active at a time (selected via
        // MultiVersionScheduler), so a dedicated instance avoids any cross-version state.
        //
        // The v2 pipeline is deliberately SERIAL-ONLY even when the node is configured for
        // parallel baseline scheduling: EthereumState::has_storage scans the account table via
        // storage2::range(), which ReadWriteSetStorage does not record in the read/write set,
        // so on SchedulerParallelImpl a chunk writing an account's storage would not be
        // ordered against a chunk reading that account's has_storage (an EIP-7610
        // CREATE-collision input) — a consensus divergence. Revisit (record the range read)
        // before v2 is allowed to run on a parallel scheduler.
        m_ethereumSerialScheduler =
            std::make_shared<scheduler_v1::SchedulerSerialImpl>(m_ioServicePool);
        m_ethereumExecutor = ethereumExecutor;
        auto const traceForkSchedule = EthereumSyncInitializer::evmcForkSchedule(*m_nodeConfig);
        std::tie(m_ethereumSchedulerHolder, m_setEthereumSchedulerBlockNumberNotifier) =
            scheduler_v1::BaselineSchedulerInitializer::build(m_globalStateStorageInitializer,
                m_protocolInitializer->blockFactory(), m_ethereumSerialScheduler,
                m_txpoolInitializer->txpool(), transactionSubmitResultFactory, ledger,
                ethereumExecutor, m_mptCommitObserver, blockDriver == bcos::tool::BlockDriver::PBFT,
                evmcRevisionSchedule,
                m_nodeConfig->executorVersion() == bcos::ledger::ETHEREUM_EXECUTOR_VERSION ?
                    &traceForkSchedule :
                    nullptr);
        // Engine-driven modes on the v2 EthereumExecutor: build the Engine API service wired
        // to the ethereum scheduler + EthereumExecutor so blocks are built with
        // Ethereum-compliant semantics. It is built when something drives it: the
        // DebugSelfProduce driver ([debug] enable) or the Engine driver (EL mode: the
        // [engine_rpc] listener next to devp2p sync). The legacy txpool/PBFT pipeline is
        // never initialized or started under either (the blockDriver guards below and in
        // start()).
        if (!engineApiForV1Only && !opStackMode &&
            (blockDriver == bcos::tool::BlockDriver::DebugSelfProduce ||
                m_nodeConfig->servesEngineApi()))
        {
            // Both v2 drivers build every block through ONE EthereumBlockVerifier behind the
            // external payload verifier (the L1 dialect: the EVM revision and the header
            // rules per block timestamp from [fork_timestamps]). Under EL mode (the Engine
            // driver) the same instance also serves the external newPayload lane and the
            // devp2p sync loop (AirNodeInitializer forwards elBlockVerifier() to
            // EthereumSyncInitializer) — the verifier's m_commitMutex serializes the two
            // commit lanes. DebugSelfProduce has no devp2p loop, so no ClSyncCoordination.
            m_elBlockVerifier = std::make_shared<scheduler_v1::EthereumBlockVerifier<
                scheduler_v1::SchedulerSerialImpl, executor_v1::eth::EthereumExecutor>>(
                *m_ethereumSerialScheduler, *ethereumExecutor,
                *m_protocolInitializer->blockFactory(), m_mptCommitObserver,
                m_nodeConfig->ethereumReorgWindow());
            std::shared_ptr<engine::engine_common::IExternalPayloadVerifier<GlobalStateStorage>>
                externalPayloadVerifier =
                    std::make_shared<ExternalPayloadVerifierImpl<GlobalStateStorage>>(
                        m_elBlockVerifier, ledger, m_protocolInitializer->blockFactory(),
                        EthereumSyncInitializer::evmcForkSchedule(*m_nodeConfig),
                        m_nodeConfig->ethereumChainId(), m_nodeConfig->ethereumMergeBlock());
            if (blockDriver == bcos::tool::BlockDriver::Engine)
            {
                // One coordination instance shared with the devp2p sync loop
                // (AirNodeInitializer forwards clSyncCoordination() to
                // EthereumSyncInitializer): the first served forkchoiceUpdated latches
                // CL-driven mode, and every SYNCING answer records a backfill target.
                m_clSyncCoordination =
                    std::make_shared<engine::engine_common::ClSyncCoordination>();
            }
            m_engineServiceInitializer =
                EngineServiceInitializer::build(m_globalStateStorageInitializer,
                    m_protocolInitializer->blockFactory(), m_ethereumSerialScheduler,
                    ethereumExecutor, m_memPoolInitializer->memPool(), ledger, m_ledgerConfigState,
                    m_mptCommitObserver, std::move(externalPayloadVerifier), m_clSyncCoordination,
                    /*allowBlobTransactions=*/m_executorVersion ==
                        bcos::ledger::ETHEREUM_EXECUTOR_VERSION);
        }
    }
    else
    {
        auto serialScheduler = std::make_shared<scheduler_v1::SchedulerSerialImpl>(m_ioServicePool);
        std::tie(m_baselineSchedulerHolder, m_setBaselineSchedulerBlockNumberNotifier) =
            scheduler_v1::BaselineSchedulerInitializer::build(m_globalStateStorageInitializer,
                m_protocolInitializer->blockFactory(), serialScheduler,
                m_txpoolInitializer->txpool(), transactionSubmitResultFactory, ledger,
                transactionExecutor, m_mptCommitObserver,
                blockDriver == bcos::tool::BlockDriver::PBFT);
        if (engineApiForV1Only)
        {
            m_engineServiceInitializer = EngineServiceInitializer::build(
                m_globalStateStorageInitializer, m_protocolInitializer->blockFactory(),
                serialScheduler, transactionExecutor, m_memPoolInitializer->memPool(), ledger,
                m_ledgerConfigState, m_mptCommitObserver);
        }

        // executor_version=2 baseline scheduler, driven by a dedicated serial pipeline.
        m_ethereumSerialScheduler =
            std::make_shared<scheduler_v1::SchedulerSerialImpl>(m_ioServicePool);
        m_ethereumExecutor = ethereumExecutor;
        auto const traceForkSchedule = EthereumSyncInitializer::evmcForkSchedule(*m_nodeConfig);
        std::tie(m_ethereumSchedulerHolder, m_setEthereumSchedulerBlockNumberNotifier) =
            scheduler_v1::BaselineSchedulerInitializer::build(m_globalStateStorageInitializer,
                m_protocolInitializer->blockFactory(), m_ethereumSerialScheduler,
                m_txpoolInitializer->txpool(), transactionSubmitResultFactory, ledger,
                ethereumExecutor, m_mptCommitObserver, blockDriver == bcos::tool::BlockDriver::PBFT,
                evmcRevisionSchedule,
                m_nodeConfig->executorVersion() == bcos::ledger::ETHEREUM_EXECUTOR_VERSION ?
                    &traceForkSchedule :
                    nullptr);
        // Engine-driven modes on the v2 EthereumExecutor (serial pipeline); see the parallel
        // branch above.
        if (!engineApiForV1Only && !opStackMode &&
            (blockDriver == bcos::tool::BlockDriver::DebugSelfProduce ||
                m_nodeConfig->servesEngineApi()))
        {
            // Both v2 drivers build every block through ONE EthereumBlockVerifier behind the
            // external payload verifier (the L1 dialect: the EVM revision and the header
            // rules per block timestamp from [fork_timestamps]). Under EL mode (the Engine
            // driver) the same instance also serves the external newPayload lane and the
            // devp2p sync loop (AirNodeInitializer forwards elBlockVerifier() to
            // EthereumSyncInitializer) — the verifier's m_commitMutex serializes the two
            // commit lanes. DebugSelfProduce has no devp2p loop, so no ClSyncCoordination.
            m_elBlockVerifier = std::make_shared<scheduler_v1::EthereumBlockVerifier<
                scheduler_v1::SchedulerSerialImpl, executor_v1::eth::EthereumExecutor>>(
                *m_ethereumSerialScheduler, *ethereumExecutor,
                *m_protocolInitializer->blockFactory(), m_mptCommitObserver,
                m_nodeConfig->ethereumReorgWindow());
            std::shared_ptr<engine::engine_common::IExternalPayloadVerifier<GlobalStateStorage>>
                externalPayloadVerifier =
                    std::make_shared<ExternalPayloadVerifierImpl<GlobalStateStorage>>(
                        m_elBlockVerifier, ledger, m_protocolInitializer->blockFactory(),
                        EthereumSyncInitializer::evmcForkSchedule(*m_nodeConfig),
                        m_nodeConfig->ethereumChainId(), m_nodeConfig->ethereumMergeBlock());
            if (blockDriver == bcos::tool::BlockDriver::Engine)
            {
                // One coordination instance shared with the devp2p sync loop
                // (AirNodeInitializer forwards clSyncCoordination() to
                // EthereumSyncInitializer): the first served forkchoiceUpdated latches
                // CL-driven mode, and every SYNCING answer records a backfill target.
                m_clSyncCoordination =
                    std::make_shared<engine::engine_common::ClSyncCoordination>();
            }
            m_engineServiceInitializer =
                EngineServiceInitializer::build(m_globalStateStorageInitializer,
                    m_protocolInitializer->blockFactory(), m_ethereumSerialScheduler,
                    ethereumExecutor, m_memPoolInitializer->memPool(), ledger, m_ledgerConfigState,
                    m_mptCommitObserver, std::move(externalPayloadVerifier), m_clSyncCoordination,
                    /*allowBlobTransactions=*/m_executorVersion ==
                        bcos::ledger::ETHEREUM_EXECUTOR_VERSION);
        }
    }

    if (opStackMode)
    {
        // Two OP drivers: op-node over the [engine_rpc] Engine API (Engine), or the devp2p
        // follow client ([debug] follow_devp2p, wired by AirNodeInitializer through
        // OpStackSyncInitializer). blockDriver() derives one of them from a genesis
        // executor.version >= 3; anything else here means the on-chain executor_version
        // moved to the OP slot under a non-OP genesis, and nothing would produce blocks.
        if (blockDriver != bcos::tool::BlockDriver::Engine &&
            blockDriver != bcos::tool::BlockDriver::DebugFollowDevp2p)
        {
            BOOST_THROW_EXCEPTION(bcos::tool::InvalidConfig() << bcos::errinfo_comment(
                                      "OP mode (executor_version==3, the OPSTACK slot) requires "
                                      "the Engine or the [debug] follow_devp2p block driver, "
                                      "which only a config.genesis executor.version >= 3 "
                                      "yields"));
        }
        // The OP lane's fork schedule comes from [op_fork_timestamps] (genesis config);
        // NodeConfig refuses an OP chain without it and a non-OP chain with it. Kept as a
        // local fail-fast so a hand-built config cannot silently run the Isthmus baseline.
        auto const& opForkSchedule = m_nodeConfig->opForkSchedule();
        if (!opForkSchedule.has_value())
        {
            BOOST_THROW_EXCEPTION(bcos::tool::InvalidConfig() << bcos::errinfo_comment(
                                      "OP mode (executor_version==3, the OPSTACK slot) requires "
                                      "an [op_fork_timestamps] section in config.genesis"));
        }
        // OP mode executes with the chain id admission judges against: the snapshot published
        // at boot, which already parsed the on-chain web3_chain_id row (TxValidator's
        // readChainView). The genesis file only seeds that row, so it is the fallback, not the
        // source -- reading it here would let an edited config.genesis execute (and EIP-155-sign)
        // with a chain id no other node uses.
        // Hold the snapshot: get() hands back a temporary shared_ptr, and chainId() returns a
        // reference into the object it owns.
        auto const chainConfig = m_ledgerConfigState->get();
        std::optional<u256> parsedChainId;
        if (auto const& snapshotChainId = chainConfig->chainId())
        {
            parsedChainId = fromBigEndian<u256>(snapshotChainId->bytes);
        }
        else
        {
            parsedChainId = ledger::parseWeb3ChainId(m_nodeConfig->genesisConfig().m_web3ChainID);
        }
        if (!parsedChainId || *parsedChainId == 0 ||
            *parsedChainId > std::numeric_limits<uint64_t>::max())
        {
            BOOST_THROW_EXCEPTION(bcos::tool::InvalidConfig() << bcos::errinfo_comment(
                                      "OP mode (executor_version>=3) requires a non-zero [chain] "
                                      "chain_id that fits uint64"));
        }
        uint64_t const opChainId = static_cast<uint64_t>(*parsedChainId);
        auto opScheduler =
            std::make_shared<bcos::evm::engine::OpSchedulerSeam<GlobalStateStorage::ViewType>>(
                *opForkSchedule, bcos::executor_v1::opstack::OpEthL1BlockInfo{});
        auto opDelegate =
            std::make_shared<bcos::executor_v1::opstack::OpScheduler<GlobalStateStorage>>(
                m_protocolInitializer->blockFactory()->receiptFactory(),
                m_protocolInitializer->cryptoSuite()->hashImpl(), opChainId, *opForkSchedule,
                m_protocolInitializer->blockFactory(), m_globalStateStorageInitializer->storage(),
                // Ledger on OpScheduler; engine keeps ledger=nullptr.
                m_ledger, m_ioServicePool, m_nodeConfig->opUnfinalizedWindow());
        // The Engine API service is the block producer only under the Engine driver. Under
        // [debug] follow_devp2p blocks arrive over devp2p and commit through
        // OpBlockVerifier (OpStackSyncInitializer), so no EngineService — and no DA-caps /
        // mempool wiring that exists only to serve it — is built.
        // The declared-ness diagnostic is hoisted OUT of that split on purpose: the same
        // preset reaches BOTH lanes — the engine substitutes it into extraData whenever
        // op-node reports zero params, and the sync validator re-prices pre-Holocene
        // headers with it (OpStackSyncInitializer::opChainConfig) — so an undeclared OP
        // chain must hear about it in either mode, not just the engine-driven one.
        auto const& declaredOpEip1559 = m_nodeConfig->genesisConfig().m_opEip1559;
        auto const opEip1559 = bcos::engine::effectiveOpEip1559(declaredOpEip1559);
        if (declaredOpEip1559.has_value())
        {
            INITIALIZER_LOG(INFO) << LOG_DESC("OP chain EIP-1559 parameters")
                                  << LOG_KV("declared", true)
                                  << LOG_KV("elasticity", opEip1559.elasticity)
                                  << LOG_KV("denominator", opEip1559.denominator)
                                  << LOG_KV("denominatorCanyon", opEip1559.denominatorCanyon);
        }
        else
        {
            // Never silent: this preset is what zero-attribute-params substitution (the
            // engine lane) and pre-Holocene header re-pricing (the el lane) fall back to,
            // and the preset need not be this chain's pair.
            INITIALIZER_LOG(WARNING)
                << LOG_DESC(
                       "OP chain declares no [op_eip1559]: preset-priced fallback "
                       "will use the OP-mainnet PRESET")
                << LOG_KV("elasticity", opEip1559.elasticity)
                << LOG_KV("denominator", opEip1559.denominator)
                << LOG_KV("denominatorCanyon", opEip1559.denominatorCanyon);
        }
        if (blockDriver == bcos::tool::BlockDriver::Engine)
        {
            m_daCaps = std::make_shared<bcos::engine::DACaps>();
            m_engineServiceInitializer = EngineServiceInitializer::buildOp(
                m_globalStateStorageInitializer, m_protocolInitializer->blockFactory(), opScheduler,
                m_memPoolInitializer->memPool(), opDelegate, m_daCaps,
                /*allowSynthesizedL1Attributes=*/false, m_nodeConfig->opUnfinalizedWindow());
            // NOTE (split): the declaredOpEip1559 wiring into the engine constructor rides
            // the engine-side PR (the OpEngineService ctor param lands there); this branch
            // keeps the config-channel reading + boot diagnostics only.
        }

        m_opScheduler = opDelegate;
        // Republish the full ledger configuration after every OP FINALIZE — the notifier fires
        // for each finalized block in ascending order, never on admit into the window
        // (see engine/OpLedgerConfigRepublish.h for why the engine must not publish the
        // scheduler's own LedgerConfig instead). On failure the previous snapshot stays, which
        // is strictly better than an empty one.
        auto republishLedgerConfig =
            bcos::engine::makeOpLedgerConfigRepublisher(m_ledgerConfigState, m_ledger,
                [](bcos::protocol::BlockNumber number, bcos::Error::Ptr error) {
                    INITIALIZER_LOG(ERROR)
                        << LOG_DESC(
                               "republish ledger config after OP commit failed; keeping "
                               "the previous snapshot")
                        << LOG_KV("number", number) << LOG_KV("error", error->errorMessage());
                });
        // The scheduler holds one notifier slot; compose so installing the RPC notifier later
        // does not drop the republish.
        opDelegate->setBlockNumberNotifier(republishLedgerConfig);
        m_setOpSchedulerBlockNumberNotifier = bcos::engine::composeOpBlockNumberNotifier(
            [opDelegate](bcos::engine::BlockNumberNotifier notifier) {
                opDelegate->setBlockNumberNotifier(std::move(notifier));
            },
            republishLedgerConfig);
    }

    executorManager = std::make_shared<bcos::scheduler::TarsExecutorManager>(
        *m_ioServicePool->getIOService(), m_nodeConfig->executorServiceName(), m_nodeConfig);
    auto factory = SchedulerInitializer::buildFactory(executorManager, ledger, schedulerStorage,
        executionMessageFactory, m_protocolInitializer->blockFactory(),
        m_txpoolInitializer->txpool(), m_protocolInitializer->txResultFactory(),
        m_protocolInitializer->cryptoSuite()->hashImpl(), m_nodeConfig->isAuthCheck(),
        m_nodeConfig->isSerialExecute(), m_nodeConfig->keyPageSize(), m_ioServicePool);

    int64_t schedulerSeq = 0;  // In Max node, this seq will be update after consensus module
                               // switch to a leader during startup
    // The dispatcher republishes the configuration after every commit, for every executor
    // version; the holder was published once at boot when it was created.
    auto multiVersionScheduler = std::make_shared<scheduler_v1::MultiVersionScheduler>(
        std::to_array<scheduler::SchedulerInterface::Ptr>(
            {std::make_shared<bcos::scheduler::SchedulerManager>(
                 schedulerSeq, factory, executorManager, m_ioServicePool),
                m_baselineSchedulerHolder(), m_ethereumSchedulerHolder(),
                // Slot 3: OP scheduler; nullptr on non-OP nodes.
                m_opScheduler}),
        m_ledgerConfigState);

    // m_executorVersion was resolved earlier (before the Engine API gate); apply it now.
    // Governance may later write executor_version on-chain; MultiVersionScheduler::setVersion
    // keeps the node running when the value names an unwired slot (fail-open by design).
    // Operators must align genesis/boot config with on-chain executor_version — runtime
    // drift is logged at ERROR when the ledger names a version this node cannot wire.
    INITIALIZER_LOG(INFO) << "Set executor version to: " << m_executorVersion;
    multiVersionScheduler->setVersion(m_executorVersion, {});
    m_scheduler = std::move(multiVersionScheduler);

    // Parse and log the effective EVMC revision once at startup when the ledger runs
    // executor_version 2 under a genesis of another lane (a runtime switch to v2): only an
    // on-chain evmc_revision row could name its revision, and no genesis writes one any more,
    // so such a node refuses to start unless an older datadir carries the row. A v2 genesis is
    // exempt: every reader derives the revision from the block timestamp via [fork_timestamps]
    // (the block verifier's fillExecutionLedgerConfig, and evmcRevisionSchedule above for the
    // eth_call / eth_estimateGas dry run and admission).
    //
    // The OP lane is outside this probe: it has no evmc_revision row either, because
    // OpScheduler derives the revision per block from [op_fork_timestamps] (via
    // opstack-executor/OpForkSpec.h). Its absence is the expected shape, not the
    // runtime-switch hazard this guard targets.
    if (m_executorVersion >= scheduler_v1::ETHEREUM_EXECUTOR_VERSION &&
        m_executorVersion < scheduler_v1::OPSTACK_EXECUTOR_VERSION &&
        m_nodeConfig->executorVersion() != bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        if (auto evmcRev = task::syncWait(ledger::getSystemConfig(
                *m_ledger, magic_enum::enum_name(ledger::SystemConfig::evmc_revision))))
        {
            // Parse here so a corrupt persisted value fails at BOOT (an explicit startup
            // failure) instead of on the first block execution, where getLedgerConfig's
            // outer catch would turn it into a per-block "Execute block failed!" loop.
            ledger::LedgerConfig probe;
            ledger::applyEVMCRevisionConfig(probe, std::get<0>(*evmcRev));
            INITIALIZER_LOG(INFO) << LOG_DESC("Effective EVMC revision (v2)")
                                  << LOG_KV("evmcRevision", std::get<0>(*evmcRev));
        }
        else
        {
            // executor_version 2 under another lane's genesis with no evmc_revision row: the
            // effective revision would fall back to a binary-side default
            // (EVMC_REVISION_DEFAULT), tying consensus to the binary. Refuse to start
            // (node-local policy — no block semantics touched) instead of defaulting.
            BOOST_THROW_EXCEPTION(
                InvalidConfig() << errinfo_comment(
                    "executor_version >= 2 but no evmc_revision system config is recorded "
                    "on-chain; the effective EVM revision would be a binary-side default. "
                    "Refusing to start — run an executor.version=2 genesis with "
                    "[fork_timestamps], or executor_version 0/1"));
        }
    }

    // Boot probe parity for the OP lane's fail-closed rows (review finding T):
    // applyLedgerConfig throws on a malformed op_eip1559_params / op_fork_schedule row,
    // and without a boot-side parse a corrupt row would only surface as the per-block
    // "Execute block failed!" loop plus -32603 on every RPC reader. Parse both rows
    // here on the OP lane so the failure is an explicit startup refusal, mirroring the
    // evmc_revision probe above. Absent rows stay legal (pre-existing OP chains). The
    // same probe refuses a node whose OWN declared material diverges from the chain's
    // recorded copy — see the two comparisons below.
    if (ledger::isOpLaneVersion(m_executorVersion))
    {
        std::optional<std::string> recordedEip1559Row;
        if (auto row = task::syncWait(ledger::getSystemConfig(
                *m_ledger, magic_enum::enum_name(ledger::SystemConfig::op_eip1559_params))))
        {
            // Throws InvalidOpEip1559Config on a malformed row — the exact parse
            // applyLedgerConfig performs on every snapshot read.
            (void)ledger::parseOpEip1559Params(std::get<0>(*row));
            recordedEip1559Row = std::get<0>(*row);
        }
        // The recorded triple is genesis-frozen; the triple THIS node prices with
        // (effectiveOpEip1559 of the local [op_eip1559], the preset when it declares
        // nothing) must equal it, or header validation and the zero-param substitution
        // run on constants the chain never recorded.
        if (auto const problem =
                ledger::opEip1559BootProbeProblem(recordedEip1559Row, m_nodeConfig->opEip1559()))
        {
            BOOST_THROW_EXCEPTION(bcos::tool::InvalidConfig() << bcos::errinfo_comment(*problem));
        }

        std::optional<std::string> recordedScheduleRow;
        if (auto row = task::syncWait(ledger::getSystemConfig(
                *m_ledger, magic_enum::enum_name(ledger::SystemConfig::op_fork_schedule))))
        {
            // opForkScheduleFromCanonical throws ledger::InvalidOpForkSchedule on a
            // malformed canonical row — the exact parse applyLedgerConfig performs.
            (void)ledger::opForkScheduleFromCanonical(std::get<0>(*row));
            recordedScheduleRow = std::get<0>(*row);
        }
        // SYS_OP_CHAIN_METADATA integrity triple: absent is legal (pre-triple chain);
        // PRESENT-but-partial/corrupt/mis-bound is an explicit startup refusal — the
        // triple exists precisely so a tampered schedule cannot survive unnoticed.
        // Scope note (deliberately conditional, not unconditional): the production Ledger
        // returns a state storage on both branches of getStateStorage(), but the
        // LedgerInterface DEFAULT returns nullptr — a non-overriding ledger SKIPS this
        // check rather than refusing, and that skip is logged loudly below rather than
        // left silent. The binding target resolves inside the helper: the config's
        // [eth_genesis_header] hash when declared, else the chain's own block-0 header —
        // a schedule-carrying genesis built by a direct-API caller (no config section)
        // boots with its tamper evidence intact instead of being refused (review F5).
        std::optional<std::string> recordedTripleSchedule;
        std::optional<crypto::HashType> configGenesisHash;
        if (auto const& genesisHeader = m_nodeConfig->genesisConfig().m_ethGenesisHeader;
            genesisHeader.has_value())
        {
            configGenesisHash = genesisHeader->m_hash;
        }
        if (auto stateStorage = m_ledger->getStateStorage())
        {
            if (auto metadata = task::syncWait(ledger::readValidatedOpForkScheduleMetadataForBoot(
                    *stateStorage, *m_protocolInitializer->blockFactory(), configGenesisHash));
                metadata.has_value())
            {
                recordedTripleSchedule = metadata->schedule;
            }
        }
        else
        {
            // Fail-visible rather than fail-open: the tamper check below then runs with
            // no triple side. The production Ledger never lands here (both getStateStorage
            // branches return a storage); only a non-overriding LedgerInterface does.
            INITIALIZER_LOG(WARNING) << LOG_DESC(
                "OP boot probe: ledger exposes no state storage — the "
                "SYS_OP_CHAIN_METADATA integrity triple cannot be read and its "
                "tamper check is SKIPPED");
        }
        // The schedule this node will actually run is its [op_fork_timestamps] shorthand,
        // resolved exactly as the genesis writer persisted it. The recorded side is the row
        // every snapshot reader consumes, else the pre-triple chain's triple, else nothing to
        // compare against; a node booted with a different schedule than the chain's recorded
        // one must refuse, or the divergence surfaces only at the next fork activation.
        auto const localSchedule = ledger::resolvedLocalOpForkScheduleCanonical(
            m_nodeConfig->genesisConfig().m_opForkSchedule);
        if (auto const problem = ledger::opForkScheduleBootProbeProblem(
                recordedScheduleRow, recordedTripleSchedule, localSchedule))
        {
            BOOST_THROW_EXCEPTION(bcos::tool::InvalidConfig() << bcos::errinfo_comment(*problem));
        }
    }

    // Set scheduler to TxPoolInitializer after scheduler is created
    m_txpoolInitializer->setScheduler(m_scheduler);

    bcos::storage::CacheStorageFactory::Ptr cacheFactory = nullptr;
    if (m_nodeConfig->enableLRUCacheStorage())
    {
        cacheFactory = std::make_shared<bcos::storage::CacheStorageFactory>(
            m_storage, m_nodeConfig->cacheSize());
        INITIALIZER_LOG(INFO) << "initNode: enableLRUCacheStorage, size: "
                              << m_nodeConfig->cacheSize();
    }
    else
    {
        INITIALIZER_LOG(INFO) << LOG_DESC("initNode: disableLRUCacheStorage");
    }

    if (_nodeArchType == bcos::protocol::NodeArchitectureType::MAX)
    {
        INITIALIZER_LOG(INFO) << LOG_DESC("waiting for connect executor")
                              << LOG_KV("nodeArchType", _nodeArchType);
        executorManager->start();  // will waiting for connecting some executors

        // init scheduler
        dynamic_cast<scheduler::SchedulerManager&>(m_scheduler->scheduler(0))
            .initSchedulerIfNotExist();
    }
    else
    {
        INITIALIZER_LOG(INFO) << LOG_DESC("create Executor")
                              << LOG_KV("nodeArchType", _nodeArchType);

        // Note: ensure that there has at least one executor before pbft/sync execute block
        auto storageFactory =
            std::make_shared<storage::StateStorageFactory>(m_nodeConfig->keyPageSize());
        std::string executorName = "executor-local";
        auto executorFactory = std::make_shared<bcos::executor::TransactionExecutorFactory>(
            m_ledger, m_txpoolInitializer->txpool(), cacheFactory, airExecutorStorage,
            executionMessageFactory, storageFactory,
            m_protocolInitializer->cryptoSuite()->hashImpl(), m_nodeConfig->vmCacheSize(),
            m_nodeConfig->isAuthCheck(), executorName, m_ioServicePool);
        auto switchExecutorManager = std::make_shared<bcos::executor::SwitchExecutorManager>(
            executorFactory, m_ioServicePool);
        executorManager->addExecutor(executorName, switchExecutorManager);
        m_switchExecutorManager = switchExecutorManager;
    }

    // build node time synchronization tool
    auto nodeTimeMaintenance = std::make_shared<NodeTimeMaintenance>();

    // build and init the pbft related modules
    if (_nodeArchType == protocol::NodeArchitectureType::AIR)
    {
        m_pbftInitializer =
            std::make_shared<PBFTInitializer>(_nodeArchType, m_nodeConfig, m_protocolInitializer,
                m_txpoolInitializer->txpool(), ledger, m_scheduler, consensusStorage,
                m_frontServiceInitializer->front(), nodeTimeMaintenance, m_ioServicePool);
        auto nodeID = m_protocolInitializer->keyPair()->publicKey();
        auto frontService = m_frontServiceInitializer->front();
        auto groupID = m_nodeConfig->groupId();
        auto blockSync =
            std::dynamic_pointer_cast<bcos::sync::BlockSync>(m_pbftInitializer->blockSync());

        auto nodeProtocolInfo = g_BCOSConfig.protocolInfo(protocol::ProtocolModuleID::NodeService);
        // registerNode when air node first start-up
        _gateway->registerNode(
            groupID, nodeID, blockSync->config()->nodeType(), frontService, nodeProtocolInfo);
        INITIALIZER_LOG(INFO) << LOG_DESC("registerNode") << LOG_KV("group", groupID)
                              << LOG_KV("node", nodeID->hex())
                              << LOG_KV("type", blockSync->config()->nodeType());
        // update the frontServiceInfo when nodeType changed
        blockSync->config()->registerOnNodeTypeChanged(
            [_gateway, groupID, nodeID, frontService, nodeProtocolInfo](protocol::NodeType _type) {
                _gateway->registerNode(groupID, nodeID, _type, frontService, nodeProtocolInfo);
                INITIALIZER_LOG(INFO) << LOG_DESC("registerNode") << LOG_KV("group", groupID)
                                      << LOG_KV("node", nodeID->hex()) << LOG_KV("type", _type);
            });
    }
    else
    {
        m_pbftInitializer =
            std::make_shared<ProPBFTInitializer>(_nodeArchType, m_nodeConfig, m_protocolInitializer,
                m_txpoolInitializer->txpool(), ledger, m_scheduler, consensusStorage,
                m_frontServiceInitializer->front(), nodeTimeMaintenance, m_ioServicePool);
    }
    if (_nodeArchType == bcos::protocol::NodeArchitectureType::MAX)
    {
        INITIALIZER_LOG(INFO) << LOG_DESC("Register switch handler in scheduler manager");
        // PBFT and scheduler are in the same process here, we just cast m_scheduler to
        // SchedulerService
        auto& schedulerServer =
            dynamic_cast<bcos::scheduler::SchedulerManager&>(m_scheduler->scheduler(0));
        auto consensus = m_pbftInitializer->pbft();
        schedulerServer.registerOnSwitchTermHandler([consensus](
                                                        bcos::protocol::BlockNumber blockNumber) {
            INITIALIZER_LOG(DEBUG)
                << LOG_BADGE("Switch")
                << "Receive scheduler switch term notify of number " + std::to_string(blockNumber);
            consensus->clearExceptionProposalState(blockNumber);
        });
    }
    // init the txpool / pbft.
    // Engine-driven modes ([debug] enable or the Engine driver)
    // bypass the legacy txpool/pbft/sealer lifecycle: PBFTInitializer is still constructed
    // above so groupInfo / NodeService wiring stays intact, but txpool and pbft (and the
    // sealer and block sync inside pbft) are never initialized or started — block production
    // is driven instead through the EngineService (by the built-in single-node driver or by
    // an external consensus client), and sendRawTransaction routes to the mempool. Skipping both
    // keeps the EngineService the sole block producer; otherwise PBFT and the engine driver
    // would write blocks to the same global storage concurrently. The front service is
    // still wired for gateway bookkeeping, but its dispatchers are inert with no peers.
    //
    // Ethereum L1 EL mode and the OP devp2p follow driver ([debug] follow_devp2p) also take
    // blocks over devp2p download (EthereumSyncInitializer / OpStackSyncInitializer), so the
    // txpool's ledger reads at init and the consensus/sync handlers pbft->init() registers
    // would serve nothing. start() below skips them under the same condition: every driver
    // but PBFT.
    if (blockDriver == bcos::tool::BlockDriver::PBFT)
    {
        // init the txpool
        m_txpoolInitializer->init();

        // Note: must init PBFT after txpool, in case of pbft calls txpool to verifyBlock before
        // txpool init finished
        m_pbftInitializer->init();
    }
    else
    {
        INITIALIZER_LOG(INFO) << LOG_DESC("skip txpool/pbft/sealer init: block driver is not PBFT")
                              << LOG_KV("driver", magic_enum::enum_name(blockDriver));
    }

    // Admission for the mempool path: the DebugSelfProduce driver, or any node serving the
    // Engine API (under EL mode: mempool admission over RPC while block import stays with
    // devp2p sync).
    // Built here and not in the txpool initializer because in these modes there is no txpool:
    // the RPC entry judges a transaction against this validator and then reserves its
    // (sender, nonce) with MemPoolImpl::tryAdd.
    //
    // These modes carry only Web3 transactions, so they omit the BCOS replay-protection
    // checker. Non-OP mempool lanes (Eth EL and v1 DebugSelfProduce) have no txpool
    // commit-time updateNonceCache hook, so they read the committed NONCE from GlobalStateStorage's
    // LRU-backed committed view (following both advances and rollbacks).
    // OP admission reads the nonce from its selected canonical head view.
    if (blockDriver == bcos::tool::BlockDriver::DebugSelfProduce || m_nodeConfig->servesEngineApi())
    {
        auto nonceReader =
            m_executorVersion < bcos::ledger::OPSTACK_EXECUTOR_VERSION ?
                makeCommittedNonceReader(m_globalStateStorageInitializer, m_executorVersion) :
                bcos::txvalidator::Web3NonceChecker::CommittedNonceReader{};
        auto web3NonceChecker =
            std::make_shared<bcos::txvalidator::Web3NonceChecker>(m_ledger, std::move(nonceReader));
        // executor_version==2 (the pure-Ethereum executor): admission must match the pool —
        // blob transactions are let through instead of refused. A v2 genesis additionally
        // bounds them by the same schedule the mempool enforces; executor_version 2 under
        // another lane's genesis keeps the Cancun default.
        bcos::txvalidator::BlobPolicy blobPolicy;
        if (m_executorVersion == bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
        {
            blobPolicy = bcos::txvalidator::BlobPolicy{.allow = true,
                .maxBlobsPerTransaction = memPoolConfig.maxBlobsPerTransaction,
                .maxBlobsPerTransactionFn = [pool = m_memPoolInitializer] {
                    return pool->memPool().maxBlobsPerTransaction();
                }};
        }
        m_memPoolValidator = std::make_shared<bcos::txvalidator::TxValidator>(
            m_protocolInitializer->cryptoSuite(), m_ledger, m_ledgerConfigState,
            /*txPoolNonceChecker=*/nullptr, std::move(web3NonceChecker),
            &bcos::txpool::isSystemTransaction, m_nodeConfig->groupId(), m_nodeConfig->chainId(),
            blobPolicy, evmcRevisionSchedule);
        m_memPoolValidator->setScheduler(m_scheduler);
        // The balance must fund the sender's already-pooled transactions as well as the new
        // one (MemPoolImpl::pendingCost): without it a sender can pool more than it can pay
        // for and the surplus fails at execution instead of at the door.
        m_memPoolValidator->setPendingCostFn(
            [memPoolInitializer = m_memPoolInitializer](std::string_view sender,
                std::string_view nonce, bcos::protocol::CostBasis basis,
                std::optional<bcos::u256> const& fromNonce) {
                return memPoolInitializer->memPool().pendingCost(sender, nonce, basis, fromNonce);
            });
        // OP: one selected head supplies the account, chain config and the rollup fee.
        if (m_executorVersion >= bcos::ledger::OPSTACK_EXECUTOR_VERSION)
        {
            using OpDelegate = bcos::executor_v1::opstack::OpScheduler<GlobalStateStorage>;
            m_memPoolValidator->setAdmissionChainStateFn(makeOpAdmissionChainState(
                std::weak_ptr{std::static_pointer_cast<OpDelegate>(m_opScheduler)},
                m_globalStateStorageInitializer, m_protocolInitializer->blockFactory(),
                *m_nodeConfig->opForkSchedule()));
        }
    }

    // init the frontService
    m_frontServiceInitializer->init(
        m_pbftInitializer->pbft(), m_pbftInitializer->blockSync(), m_txpoolInitializer->txpool());

    // The DebugSelfProduce driver ([debug] enable): the built-in single-node driver that
    // produces blocks on a timer by driving the EngineService interface like an external CL
    // (forkchoiceUpdated -> getPayload -> newPayload), bypassing txpool/sealer/pbft. The
    // EngineService owns the mempool/scheduler/commit, so the driver only needs it plus the
    // ledger (to resolve the initial head). The EngineService is the v1 one on
    // executor_version 1, and the v2 one (with the L1 payload verifier, as under the Engine
    // driver) on executor_version 2.
    //
    // The OP lane has no such driver: NodeConfig::blockDriver refuses [debug] enable on
    // executor.version >= 3.
    if (blockDriver == bcos::tool::BlockDriver::DebugSelfProduce)
    {
        // prevRandao: explicit 32-byte hex from config ([debug] prev_randao), else a
        // deterministic hash of a fixed seed (for EEST the harness pins it to the fixture's
        // currentRandom so block.prevrandao matches).
        auto const& prevRandaoCfg = m_nodeConfig->debugPrevRandao();
        auto prevRandao = [&]() -> bcos::crypto::HashType {
            if (!prevRandaoCfg.empty())
            {
                return bcos::crypto::HashType(prevRandaoCfg);
            }
            constexpr std::string_view seed = "single-node-consensus";
            return bcos::crypto::keccak256Hash(
                bytesConstRef(reinterpret_cast<byte const*>(seed.data()), seed.size()));
        }();
        if (!m_engineServiceInitializer)
        {
            BOOST_THROW_EXCEPTION(InvalidConfig() << errinfo_comment(
                                      "[debug] enable requires the EngineService to be built"));
        }
        m_singleNodeConsensus = std::make_shared<single_consensus::SingleNodeConsensus>(
            *m_engineServiceInitializer->engineService(), m_ledger,
            m_nodeConfig->debugBlockInterval(), m_nodeConfig->debugProduceEmptyBlocks(), prevRandao,
            m_nodeConfig->debugFeeRecipient(), m_nodeConfig->debugFixedTimestamp(),
            /*_l1Dialect=*/m_executorVersion == bcos::ledger::ETHEREUM_EXECUTOR_VERSION);
    }

#ifdef TOOLS
    if (m_nodeConfig->enableArchive())
    {
        INITIALIZER_LOG(INFO) << LOG_BADGE("create archive service");
        m_archiveService = std::make_shared<bcos::archive::ArchiveService>(m_storage, ledger,
            m_protocolInitializer->blockFactory(), m_blockStorage, m_nodeConfig->archiveListenIP(),
            m_nodeConfig->archiveListenPort());
    }
#endif
}

void Initializer::initNotificationHandlers(bcos::rpc::RPCInterface::Ptr _rpc)
{
    // init handlers
    auto nodeName = m_nodeConfig->nodeName();
    auto groupID = m_nodeConfig->groupId();

    auto schedulerFactory =
        dynamic_cast<scheduler::SchedulerManager&>(m_scheduler->scheduler(0)).getFactory();
    // notify blockNumber
    schedulerFactory->setBlockNumberReceiver(
        [_rpc, groupID, nodeName](bcos::protocol::BlockNumber number) {
            INITIALIZER_LOG(DEBUG) << "Notify blocknumber: " << number;
            // Note: the interface will notify blockNumber to all rpc nodes in pro/max mode
            _rpc->asyncNotifyBlockNumber(groupID, nodeName, number, [](bcos::Error::Ptr) {});
        });
    // notify transactions
    schedulerFactory->setTransactionNotifier(
        [txpool = m_txpoolInitializer->txpool()](bcos::protocol::BlockNumber _blockNumber,
            bcos::protocol::TransactionSubmitResultsPtr _result,
            std::function<void(bcos::Error::Ptr)> _callback) {
            // only response to the requester
            txpool->asyncNotifyBlockResult(_blockNumber, std::move(_result), std::move(_callback));
        });

    m_setBaselineSchedulerBlockNumberNotifier(
        [_rpc, groupID, nodeName](bcos::protocol::BlockNumber number) {
            INITIALIZER_LOG(DEBUG) << "Notify blocknumber: " << number;
            // Note: the interface will notify blockNumber to all rpc nodes in pro/max mode
            _rpc->asyncNotifyBlockNumber(groupID, nodeName, number, [](bcos::Error::Ptr) {});
        });

    // executor_version=2 (EthereumExecutor): keep the RPC block-number notifications flowing
    // when the ethereum baseline scheduler is the active executor version.
    if (m_setEthereumSchedulerBlockNumberNotifier)
    {
        m_setEthereumSchedulerBlockNumberNotifier(
            [_rpc, groupID, nodeName](bcos::protocol::BlockNumber number) {
                INITIALIZER_LOG(DEBUG) << "Notify blocknumber: " << number;
                _rpc->asyncNotifyBlockNumber(groupID, nodeName, number, [](bcos::Error::Ptr) {});
            });
    }

    // Ethereum dev blocks are committed directly by the built-in consensus driver
    // through EngineService, bypassing the scheduler's block-number callback.
    if (m_singleNodeConsensus && m_executorVersion == bcos::ledger::ETHEREUM_EXECUTOR_VERSION)
    {
        m_singleNodeConsensus->setBlockNumberNotifier(
            [weakRpc = std::weak_ptr<bcos::rpc::RPCInterface>(_rpc), groupID, nodeName](
                bcos::protocol::BlockNumber number) {
                if (auto rpc = weakRpc.lock())
                {
                    rpc->asyncNotifyBlockNumber(groupID, nodeName, number, [](bcos::Error::Ptr) {});
                }
            });
    }

    // Notify RPC after a FINALIZED OP block (the ledger advanced). Head switches inside the
    // unfinalized window are the Engine tracker's; the RPC read plane follows
    // engineService()->trackedHead() for `latest`, not this notification.
    if (m_setOpSchedulerBlockNumberNotifier)
    {
        m_setOpSchedulerBlockNumberNotifier(
            [weakRpc = std::weak_ptr<bcos::rpc::RPCInterface>(_rpc), groupID, nodeName](
                bcos::protocol::BlockNumber number) {
                if (auto rpc = weakRpc.lock())
                {
                    INITIALIZER_LOG(DEBUG) << "Notify blocknumber: " << number;
                    rpc->asyncNotifyBlockNumber(groupID, nodeName, number, [](bcos::Error::Ptr) {});
                }
            });
    }

    if (m_pbftInitializer)
    {
        m_pbftInitializer->initNotificationHandlers(_rpc);
    }
}

void Initializer::initSysContract()
{
    // The pure-Ethereum EthereumExecutor (executor_version >= 2 selects it) does not support
    // FISCO system contracts (BFS/Auth precompiles): its initSysContract block would be
    // rejected and the chain could not proceed to seal. Skip the system-contract deployment
    // entirely for v2+.
    if (m_executorVersion >= scheduler_v1::ETHEREUM_EXECUTOR_VERSION)
    {
        INITIALIZER_LOG(INFO) << LOG_DESC(
            "SysInitializer: skip system-contract deployment for ethereum executor "
            "(executor_version>=2)");
        return;
    }
    // check is it deploy first time
    protocol::BlockNumber blockNumber = -1;
    try
    {
        blockNumber = task::syncWait(ledger::getCurrentBlockNumber(*m_ledger));
    }
    catch (bcos::Error const&)
    {
        return;
    }
    if (blockNumber > SYS_CONTRACT_DEPLOY_NUMBER)
    {
        return;
    }
    auto block = m_protocolInitializer->blockFactory()->createBlock();
    block->blockHeader()->setNumber(SYS_CONTRACT_DEPLOY_NUMBER);
    block->blockHeader()->setVersion(m_nodeConfig->compatibilityVersion());
    block->blockHeader()->calculateHash(
        *m_protocolInitializer->blockFactory()->cryptoSuite()->hashImpl());

    if (m_nodeConfig->compatibilityVersion() >= static_cast<uint32_t>(BlockVersion::V3_1_VERSION))
    {
        BfsInitializer::init(
            SYS_CONTRACT_DEPLOY_NUMBER, m_protocolInitializer, m_nodeConfig, block);
    }

    if (m_nodeConfig->isAuthCheck() ||
        versionCompareTo(m_nodeConfig->compatibilityVersion(), BlockVersion::V3_3_VERSION) >= 0)
    {
        // add auth deploy func here
        AuthInitializer::init(
            SYS_CONTRACT_DEPLOY_NUMBER, m_protocolInitializer, m_nodeConfig, block);
    }


    if (block->transactionsSize() > 0) [[likely]]
    {
        std::promise<std::tuple<bcos::Error::Ptr, bcos::protocol::BlockHeader::Ptr>> executedHeader;
        m_scheduler->executeBlock(block, false,
            [&](bcos::Error::Ptr&& _error, bcos::protocol::BlockHeader::Ptr&& _header, bool) {
                if (_error)
                {
                    executedHeader.set_value({std::move(_error), nullptr});
                    return;
                }
                INITIALIZER_LOG(INFO)
                    << LOG_BADGE("SysInitializer") << LOG_DESC("scheduler execute block success!")
                    << LOG_KV("blockHash", block->blockHeader()->hash().hex());
                executedHeader.set_value({nullptr, std::move(_header)});
            });
        auto [executeError, header] = executedHeader.get_future().get();
        if (executeError || header == nullptr) [[unlikely]]
        {
            std::stringstream errorMessage("SysInitializer: scheduler executeBlock failed");
            int64_t errorCode = -1;
            if (executeError) [[likely]]
            {
                errorMessage << executeError->errorMessage();
                errorCode = executeError->errorCode();
            }
            INITIALIZER_LOG(ERROR)
                << LOG_BADGE("SysInitializer") << LOG_DESC("scheduler execute block failed")
                << LOG_KV("msg", errorMessage.str());
            BOOST_THROW_EXCEPTION(BCOS_ERROR(errorCode, errorMessage.str()));
        }

        std::promise<std::tuple<Error::Ptr, bcos::ledger::LedgerConfig::Ptr>> committedConfig;
        m_scheduler->commitBlock(
            header, [&](Error::Ptr&& _error, bcos::ledger::LedgerConfig::Ptr&& _config) {
                if (_error)
                {
                    INITIALIZER_LOG(ERROR)
                        << LOG_BADGE("SysInitializer") << LOG_KV("msg", _error->errorMessage());
                    committedConfig.set_value(std::make_tuple(std::move(_error), nullptr));
                    return;
                }
                committedConfig.set_value(std::make_tuple(nullptr, std::move(_config)));
            });
        auto [error, newConfig] = committedConfig.get_future().get();
        if (error != nullptr || newConfig->blockNumber() != SYS_CONTRACT_DEPLOY_NUMBER)
        {
            INITIALIZER_LOG(ERROR)
                << LOG_BADGE("SysInitializer") << LOG_DESC("Error in commitBlock")
                << (error ? "errorMsg" + error->errorMessage() : "")
                << LOG_KV("configNumber", newConfig->blockNumber());
            BOOST_THROW_EXCEPTION(BCOS_ERROR(-1, "SysInitializer commitBlock failed"));
        }
    }
}

void Initializer::start()
{
    // Every driver but PBFT keeps txpool/pbft (and the sealer inside pbft) dormant: the
    // Engine and DebugSelfProduce drivers produce through the EngineService; EL mode and
    // DebugFollowDevp2p also download blocks from bootnodes (EthereumSyncInitializer /
    // OpStackSyncInitializer), never from FISCO consensus/txpool.
    if (m_nodeConfig->blockDriver() == bcos::tool::BlockDriver::PBFT)
    {
        if (m_txpoolInitializer)
        {
            m_txpoolInitializer->start();
        }
        if (m_pbftInitializer)
        {
            m_pbftInitializer->start();
        }
    }

    if (m_singleNodeConsensus)
    {
        m_singleNodeConsensus->start();
    }

    if (m_frontServiceInitializer)
    {
        m_frontServiceInitializer->start();
    }
#ifdef TOOLS
    if (m_archiveService)
    {
        m_archiveService->start();
    }
#endif
}

void Initializer::stop()
{
    try
    {
        if (m_singleNodeConsensus)
        {
            m_singleNodeConsensus->stop();
        }
        if (m_frontServiceInitializer)
        {
            m_frontServiceInitializer->stop();
        }
        if (m_pbftInitializer)
        {
            m_pbftInitializer->stop();
        }
        if (m_txpoolInitializer)
        {
            m_txpoolInitializer->stop();
        }
        if (m_scheduler)
        {
            m_scheduler->stop();
        }
        // MPT pruning shutdown: the scheduler's stop() has reset its commit observer to the
        // no-op under m_commitMutex, so the pruner is quiescent — no in-flight or future
        // commit will dereference it. Dropping our reference here lets the pruner be
        // destroyed before the storage backend it reads from (member declaration order
        // already guarantees that; this makes it explicit rather than relying on it).
        if (m_mptCommitObserver)
        {
            m_mptCommitObserver.reset();
        }
#ifdef TOOLS
        if (m_archiveService)
        {
            m_archiveService->stop();
        }
#endif
    }
    catch (std::exception const& e)
    {
        std::cout << "stop bcos-node failed for " << boost::diagnostic_information(e);
        exit(-1);
    }
}


protocol::BlockNumber Initializer::getCurrentBlockNumber(
    bcos::storage::TransactionalStorageInterface::Ptr _storage)
{
    auto storage = _storage ? _storage : m_storage;
    std::promise<protocol::BlockNumber> blockNumberFuture;
    storage->asyncGetRow(ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_CURRENT_NUMBER,
        [&blockNumberFuture](Error::Ptr error, std::optional<bcos::storage::Entry>&& entry) {
            if (error)
            {
                INITIALIZER_LOG(ERROR)
                    << LOG_DESC("get block number failed") << LOG_DESC(error->errorMessage());
                blockNumberFuture.set_value(0);
            }
            else
            {
                try
                {
                    auto blockNumber =
                        boost::lexical_cast<bcos::protocol::BlockNumber>(entry->get());
                    blockNumberFuture.set_value(blockNumber);
                }
                catch (boost::bad_lexical_cast& e)
                {
                    // Ignore the exception
                    LEDGER_LOG(INFO)
                        << "Cast blockNumber failed, may be empty, set to default value 0"
                        << LOG_KV("blockNumber str", entry->get());
                    blockNumberFuture.set_value(0);
                }
            }
        });
    return blockNumberFuture.get_future().get();
}

void Initializer::prune()
{
    auto blockLimit = (protocol::BlockNumber)m_nodeConfig->blockLimit();
    bcos::protocol::BlockNumber currentBlockNumber = getCurrentBlockNumber();

    if (currentBlockNumber <= blockLimit)
    {
        return;
    }
    auto endBlockNumber = currentBlockNumber - blockLimit;
    for (bcos::protocol::BlockNumber i = blockLimit + 1; i < endBlockNumber; i++)
    {
        m_ledger->removeExpiredNonce(i, true);
        if (i % 1000 == 0 || i == endBlockNumber)
        {
            std::cout << "removed nonces of block " << i << "\r";
        }
    }
    std::cout << std::endl;
    // rocksDB compaction
    if (boost::iequals("rocksdb", m_nodeConfig->storageType()))
    {
        auto storage = std::dynamic_pointer_cast<storage::RocksDBStorage>(m_storage);
        auto& rocksDB = storage->rocksDB();
        auto startKey = rocksdb::Slice(bcos::storage::toDBKey(
            bcos::ledger::SYS_BLOCK_NUMBER_2_NONCES, std::to_string(blockLimit + 1)));
        auto endKey = rocksdb::Slice(bcos::storage::toDBKey(
            bcos::ledger::SYS_BLOCK_NUMBER_2_NONCES, std::to_string(endBlockNumber)));
        auto status = rocksDB.CompactRange(rocksdb::CompactRangeOptions(), &startKey, &endKey);
        if (!status.ok())
        {
            std::cerr << LOG_DESC("rocksDB compact range failed") << LOG_DESC(status.ToString());
        }
        std::cout << "rocksDB compact range success" << std::endl;
    }
}

std::unique_ptr<rocksdb::DB> createReadOnlyRocksDB(const std::string& path)
{
    rocksdb::Options options;
    options.create_if_missing = false;
    rocksdb::DB* db = nullptr;
    rocksdb::Status status = rocksdb::DB::OpenForReadOnly(options, path, &db);
    if (!status.ok())
    {
        std::cout << "open read only rocksDB failed: " << status.ToString() << std::endl;
        return nullptr;
    }
    return std::unique_ptr<rocksdb::DB>(db);
}

fs::path getSstFileName(const std::string& path, size_t index)
{
    const size_t SST_NUMBER_LENGTH = 6;
    // return fs::path(std::format("{}/{:#06d}.sst", path, index));
    std::stringstream ss;
    ss << path << "/" << std::setw(SST_NUMBER_LENGTH) << std::setfill('0') << index << ".sst";
    return {ss.str()};
}

bcos::Error::Ptr checkOrCreateDir(const fs::path& dir)
{
    if (!fs::exists(dir))
    {  // create directory
        if (!fs::create_directories(dir))
        {
            std::cerr << "failed to create directory " << dir << std::endl;
            return BCOS_ERROR_PTR(-1, "failed to create directory " + dir.string());
        }
    }
    else
    {
        if (!fs::is_directory(dir))
        {
            std::cerr << dir << " exists but not a directory" << std::endl;
            return BCOS_ERROR_PTR(-1, dir.string() + " exists but is not a directory");
        }
        if (!fs::is_empty(dir))
        {  // check sstPath is empty
            std::cerr << dir << " is not empty, please specific an empty directory" << std::endl;
            return BCOS_ERROR_PTR(-1, dir.string() + " is not empty");
        }
    }
    return nullptr;
}

bcos::Error::Ptr Initializer::generateSnapshot(const std::string& snapshotPath,
    bool withTxAndReceipts, const tool::NodeConfig::Ptr& nodeConfig)
{
    if (!boost::iequals(nodeConfig->storageType(), "RocksDB"))
    {
        std::cerr << "only support RocksDB storage" << std::endl;
        return BCOS_ERROR_PTR(-1, "only support RocksDB storage");
    }
    auto separatedBlockAndState = nodeConfig->enableSeparateBlockAndState();

    auto stateDBPath = nodeConfig->storagePath();
    if (separatedBlockAndState)
    {
        stateDBPath = nodeConfig->stateDBPath();
    }
    auto blockDBPath = nodeConfig->blockDBPath();
    auto snapshotRoot = snapshotPath + "/snapshot";
    fs::path stateSstPath = snapshotRoot + "/state";
    fs::path blockSstPath = snapshotRoot + "/block";
    auto err = checkOrCreateDir(stateSstPath);
    if (err)
    {
        return err;
    }
    err = checkOrCreateDir(blockSstPath);
    if (err)
    {
        return err;
    }
    // write info to meta, meta file is toml format
    std::ofstream metaFile(snapshotRoot + "/meta");
    if (!metaFile.is_open())
    {
        std::cerr << "Failed to open meta file" << std::endl;
        return BCOS_ERROR_PTR(-1, "Failed to open meta file");
    }
    metaFile << "snapshot.withTxAndReceipts = " << withTxAndReceipts << std::endl;
    metaFile << "snapshot.separatedBlockAndState = " << nodeConfig->enableSeparateBlockAndState()
             << std::endl;

    auto db = createReadOnlyRocksDB(stateDBPath);
    if (!db)
    {
        return BCOS_ERROR_PTR(-1, "open rocksDB failed");
    }
    auto stateStorage =
        StorageInitializer::build(std::move(db), m_protocolInitializer->dataEncryption());
    auto blockLimit = (protocol::BlockNumber)nodeConfig->blockLimit();
    bcos::protocol::BlockNumber currentBlockNumber = getCurrentBlockNumber(stateStorage);
    stateStorage.reset();
    metaFile << "snapshot.blockNumber = " << currentBlockNumber << std::endl;
    std::cout << "current block number: " << currentBlockNumber << std::endl;
    auto nonceStartNumber = currentBlockNumber > blockLimit ? currentBlockNumber - blockLimit : 0;
    auto validNonceStartKey = bcos::storage::toDBKey(
        bcos::ledger::SYS_BLOCK_NUMBER_2_NONCES, std::to_string(blockLimit + 1));
    auto validNonceEndKey = bcos::storage::toDBKey(
        bcos::ledger::SYS_BLOCK_NUMBER_2_NONCES, std::to_string(currentBlockNumber));
    const size_t MAX_SST_FILE_BYTE = 128 << 20;  // 128MB
    rocksdb::Options options;
    options.compression = rocksdb::kZSTD;
    auto stateSstFileWriter = rocksdb::SstFileWriter(rocksdb::EnvOptions(), options);
    auto blockSstFileWriter = rocksdb::SstFileWriter(rocksdb::EnvOptions(), options);
    size_t blockSstIndex = 0;
    auto blockSstFileName = getSstFileName(blockSstPath.string(), blockSstIndex);
    auto status = blockSstFileWriter.Open(blockSstFileName.string());
    if (!status.ok())
    {
        std::cerr << "open file " << blockSstFileName << " failed, reason: " << status.ToString()
                  << std::endl;
        return BCOS_ERROR_PTR(-1,
            "open file " + blockSstFileName.string() + " failed , reason: " + status.ToString());
    }
    size_t stateSstIndex = 0;
    std::vector<rocksdb::ExternalSstFileInfo> sstFiles;
    auto stateSstFileName = getSstFileName(stateSstPath.string(), stateSstIndex);
    status = stateSstFileWriter.Open(stateSstFileName.string());
    if (!status.ok())
    {
        std::cerr << "open file " << stateSstFileName << " failed, reason: " << status.ToString()
                  << std::endl;
        return BCOS_ERROR_PTR(-1,
            "open file " + stateSstFileName.string() + " failed , reason: " + status.ToString());
    }

    auto checkSstFileWriter = [&sstFiles](const fs::path& sstPath,
                                  rocksdb::SstFileWriter& sstFileWriter, fs::path& sstFileName,
                                  size_t& sstIndex) -> Error::Ptr {
        if (sstFileWriter.FileSize() >= MAX_SST_FILE_BYTE)
        {
            sstFiles.emplace_back();
            std::cout << sstFileName << " Finished. count: " << sstFiles.size() << std::endl;
            auto status = sstFileWriter.Finish(&sstFiles.back());
            if (!status.ok())
            {
                std::cout << "Error while finish file " << sstFileName
                          << ", Error: " << status.ToString() << std::endl;
                return BCOS_ERROR_PTR(-1, "Error while finish file " + sstFileName.string() +
                                              ", Error: " + status.ToString());
            }
            // sstFileList.emplace_back(sstFiles.back().file_path);
            ++sstIndex;
            sstFileName = getSstFileName(sstPath.string(), sstIndex);
            status = sstFileWriter.Open(sstFileName.string());
            if (!status.ok())
            {
                std::cout << "Error while opening file " << sstFileName
                          << ", Error: " << status.ToString() << std::endl;
                return BCOS_ERROR_PTR(-1, "Error while opening file " + sstFileName.string() +
                                              ", Error: " + status.ToString());
            }
        }
        return nullptr;
    };
    auto checkAndFinishSStFileWriter = [&](rocksdb::SstFileWriter& sstFileWriter,
                                           const fs::path& sstFileName,
                                           size_t& sstIndex) -> Error::Ptr {
        if (sstFileWriter.FileSize() > 0)
        {
            sstFiles.emplace_back();
            std::cout << sstFileName << " Finished. " << sstFiles.size() << std::endl;
            auto status = sstFileWriter.Finish(&sstFiles.back());
            if (!status.ok())
            {
                std::cout << "Error while finish file " << sstFileName
                          << ", Error: " << status.ToString() << std::endl;
                return BCOS_ERROR_PTR(-1, "Error while finish file " + sstFileName.string() +
                                              ", Error: " + status.ToString());
            }
            // sstFileList.emplace_back(sstFiles.back().file_path);
        }
        else
        {
            --sstIndex;
        }
        return nullptr;
    };

    {  // export state to sst
        auto error = traverseRocksDB(stateDBPath,
            [&](const rocksdb::Slice& key, const rocksdb::Slice& value) -> bcos::Error::Ptr {
                // if return true, skip the key
                if (key.starts_with("s_block_number_2_nonces"))
                {
                    if (key.compare(validNonceStartKey) < 0)
                    {  // useless nonce
                        return nullptr;
                    }
                }
                if (!separatedBlockAndState &&
                    (key.starts_with("s_hash_2_receipt") || key.starts_with("s_hash_2_tx")))
                {  // only separatedBlockAndState = false, stateDB has tx and receipt
                    if (!withTxAndReceipts)
                    {  // if not withTxAndReceipts, skip tx and receipt in state
                        return nullptr;
                    }
                    // store tx and receipt in different sst file
                    rocksdb::Status status = blockSstFileWriter.Put(key, value);
                    if (!status.ok())
                    {
                        std::cerr << "Error while adding Key: " << key.ToString()
                                  << ", Error: " << status.ToString() << std::endl;
                        return BCOS_ERROR_PTR(-1, "Error while adding Key: " + key.ToString() +
                                                      ", Error: " + status.ToString());
                    }
                    return checkSstFileWriter(
                        blockSstPath, blockSstFileWriter, blockSstFileName, blockSstIndex);
                }
                rocksdb::Status status = stateSstFileWriter.Put(key, value);
                if (!status.ok())
                {
                    std::cerr << "Error while adding Key: " << key.ToString()
                              << ", Error: " << status.ToString() << std::endl;
                    return BCOS_ERROR_PTR(-1, "Error while adding Key: " + key.ToString() +
                                                  ", Error: " + status.ToString());
                }
                return checkSstFileWriter(
                    stateSstPath, stateSstFileWriter, stateSstFileName, stateSstIndex);
            });
        if (error)
        {
            metaFile.close();
            return error;
        }
        error = checkAndFinishSStFileWriter(stateSstFileWriter, stateSstFileName, stateSstIndex);
        if (error)
        {
            metaFile.close();
            return error;
        }
        if (withTxAndReceipts && !separatedBlockAndState)
        {
            error =
                checkAndFinishSStFileWriter(blockSstFileWriter, blockSstFileName, blockSstIndex);
            if (error)
            {
                metaFile.close();
                return error;
            }
        }
        // write index to meta file
        metaFile << "snapshot.stateSstCount = " << stateSstIndex << std::endl;
    }
    if (withTxAndReceipts && separatedBlockAndState)
    {
        // open blockDB
        auto error = traverseRocksDB(blockDBPath,
            [&](const rocksdb::Slice& key, const rocksdb::Slice& value) -> bcos::Error::Ptr {
                if (key.starts_with("s_hash_2_receipt") || key.starts_with("s_hash_2_tx"))
                {
                    rocksdb::Status status = blockSstFileWriter.Put(key, value);
                    if (!status.ok())
                    {
                        std::cerr << "Error while adding Key: " << key.ToString()
                                  << ", Error: " << status.ToString() << std::endl;
                        return BCOS_ERROR_PTR(-1, "Error while adding Key: " + key.ToString() +
                                                      ", Error: " + status.ToString());
                    }

                    return checkSstFileWriter(
                        blockSstPath, blockSstFileWriter, blockSstFileName, blockSstIndex);
                }
                return nullptr;
            });
        error = checkAndFinishSStFileWriter(blockSstFileWriter, blockSstFileName, blockSstIndex);
        if (error)
        {
            metaFile.close();
            return error;
        }
    }
    if (!withTxAndReceipts)
    {  // delete the block sst path
        fs::remove_all(blockSstPath);
    }
    metaFile << "snapshot.blockSstCount = " << blockSstIndex << std::endl;
    metaFile.close();
    std::cout << "generate snapshot success, the snapshot is in " << snapshotRoot << std::endl;
    return nullptr;
}

bcos::Error::Ptr bcos::initializer::traverseRocksDB(const std::string& rockDBPath,
    const std::function<bcos::Error::Ptr(const rocksdb::Slice& key, const rocksdb::Slice& value)>&
        processor)
{
    using namespace rocksdb;
    if (!fs::exists(rockDBPath))
    {
        std::cerr << "rocksDB path " << rockDBPath << " does not exist" << std::endl;
        return BCOS_ERROR_PTR(-1, rockDBPath + " does not exist");
    }
    auto db = createReadOnlyRocksDB(rockDBPath);
    if (db == nullptr)
    {
        std::cerr << "open readonly rocksDB failed" << std::endl;
        return BCOS_ERROR_PTR(-1, "open readonly rocksDB failed");
    }
    std::cout << "Traverse RocksDB: " << rockDBPath << std::endl;
    ReadOptions readOptions;
    readOptions.snapshot = db->GetSnapshot();
    std::unique_ptr<Iterator> it(db->NewIterator(readOptions));
    for (it->SeekToFirst(); it->Valid(); it->Next())
    {
        auto err = processor(it->key(), it->value());
        if (err)
        {
            db->ReleaseSnapshot(readOptions.snapshot);
            return err;
        }
    }
    db->ReleaseSnapshot(readOptions.snapshot);
    return nullptr;
}

bcos::Error::Ptr Initializer::importSnapshot(
    const std::string& snapshotPath, const tool::NodeConfig::Ptr& nodeConfig)
{
    if (!boost::iequals(nodeConfig->storageType(), "RocksDB"))
    {
        std::cerr << "only support RocksDB storage" << std::endl;
        return BCOS_ERROR_PTR(-1, "only support RocksDB storage");
    }
    return importSnapshotToRocksDB(snapshotPath, nodeConfig);
}

bcos::Error::Ptr ingestIntoRocksDB(
    rocksdb::DB& rocksDB, const std::vector<std::string>& sstFiles, bool moveFiles)
{
    rocksdb::Options options;
    options.compression = rocksdb::kZSTD;
    auto sstFileReader = rocksdb::SstFileReader(options);
    for (const auto& sstFileName : sstFiles)
    {  // check sst file
        auto status = sstFileReader.Open(sstFileName);
        if (!status.ok())
        {
            std::cerr << "open file " << sstFileName << " failed, reason: " << status.ToString()
                      << std::endl;
            return BCOS_ERROR_PTR(
                -1, "open file " + sstFileName + " failed , reason: " + status.ToString());
        }
        status = sstFileReader.VerifyChecksum();
        if (!status.ok())
        {
            std::cerr << "verify file " << sstFileName << " failed, reason: " << status.ToString()
                      << std::endl;
            return BCOS_ERROR_PTR(
                -1, "verify file " + sstFileName + " failed , reason: " + status.ToString());
        }
    }
    std::cout << "check sst files success, ingest sst files" << std::endl;
    rocksdb::IngestExternalFileOptions info;
    info.move_files = moveFiles;
    // Ingest SST files into the DB
    rocksdb::Status status = rocksDB.IngestExternalFile(sstFiles, info);
    if (!status.ok())
    {
        std::cerr << "Error while adding file, " << status.ToString() << std::endl;
        return BCOS_ERROR_PTR(-1, "Error while adding file, " + status.ToString());
    }
    // compaction
    status = rocksDB.CompactRange(rocksdb::CompactRangeOptions(), nullptr, nullptr);
    if (!status.ok())
    {
        std::cerr << "compaction failed, " << status.ToString() << std::endl;
        return BCOS_ERROR_PTR(-1, "compaction failed, " + status.ToString());
    }
    return nullptr;
}

bcos::Error::Ptr Initializer::importSnapshotToRocksDB(
    const std::string& snapshotPath, const tool::NodeConfig::Ptr& nodeConfig)
{
    // check snapshot file and meta file
    fs::path sstPath = snapshotPath + "/state";
    if (!fs::exists(sstPath))
    {
        std::cerr << "snapshot path " << sstPath << " does not exist" << std::endl;
        return BCOS_ERROR_PTR(-1, sstPath.string() + " does not exist");
    }
    // read meta file
    fs::path metaFilePath = snapshotPath + "/meta";
    if (!fs::exists(metaFilePath))
    {
        std::cerr << "meta file " << metaFilePath << " does not exist" << std::endl;
        return BCOS_ERROR_PTR(-1, metaFilePath.string() + " does not exist");
    }
    auto tomlTable = toml::parse_file(metaFilePath.string());
    auto snapshotWithTxAndReceipts = tomlTable["snapshot"]["withTxAndReceipts"].value<bool>();
    auto snapshotBlockNumber = tomlTable["snapshot"]["blockNumber"].value<protocol::BlockNumber>();
    auto stateSstCount = tomlTable["snapshot"]["stateSstCount"].value<size_t>();
    auto blockSstCount = tomlTable["snapshot"]["blockSstCount"].value<size_t>();

    if (snapshotBlockNumber.has_value())
    {
        std::cout << "The block number of snapshot: " << snapshotBlockNumber.value() << std::endl;
    }

    // import state
    // check the destination db is empty
    auto stateDBPath = getStateDBPath(true);
    if (fs::exists(stateDBPath) && !fs::is_empty(stateDBPath))
    {
        std::cerr << "db path " << stateDBPath << " is not empty" << std::endl;
        return BCOS_ERROR_PTR(-1, stateDBPath + " is not empty");
    }
    size_t sstIndex = 0;
    if (stateSstCount.has_value())
    {
        sstIndex = stateSstCount.value();
    }
    else
    {
        std::cerr << "stateSstCount is not set" << std::endl;
        return BCOS_ERROR_PTR(-1, "stateSstCount is not set");
    }
    std::vector<std::string> sstFiles;
    for (size_t i = 0; i <= sstIndex; ++i)
    {
        auto sstFileName = getSstFileName(sstPath.string(), i);
        if (!fs::exists(sstFileName))
        {
            std::cerr << "sst file " << sstFileName << " does not exist" << std::endl;
            return BCOS_ERROR_PTR(-1, sstFileName.string() + " does not exist");
        }
        sstFiles.emplace_back(sstFileName.string());
    }
    bool moveSSTFiles = true;
    std::cout << "the snapshot will be ingested into " << stateDBPath
              << ", if yes the snapshot will be moved, if no the snapshot will be copy(yes/no)"
              << std::endl;
    std::string input;
    std::cin >> input;
    if (boost::iequals(input, "no"))
    {
        moveSSTFiles = false;
    }
    auto rocksdbOption = getRocksDBOption(nodeConfig, true);
    auto rocksDB = StorageInitializer::createRocksDB(stateDBPath, rocksdbOption);
    ingestIntoRocksDB(*rocksDB, sstFiles, moveSSTFiles);
    bcos::storage::TransactionalStorageInterface::Ptr stateStorage = nullptr;
    // import tx and receipt
    if (snapshotWithTxAndReceipts.has_value() && snapshotWithTxAndReceipts.value())
    {  // snapshot has tx and receipt
        if (blockSstCount.has_value())
        {
            sstIndex = blockSstCount.value();
        }
        else
        {
            std::cerr << "blockSstCount is not set" << std::endl;
            return BCOS_ERROR_PTR(-1, "blockSstCount is not set");
        }
        fs::path blockSstPath = snapshotPath + "/block";
        if (!fs::exists(blockSstPath))
        {
            std::cerr << "snapshot path " << blockSstPath << " does not exist" << std::endl;
            return BCOS_ERROR_PTR(-1, blockSstPath.string() + " does not exist");
        }
        std::vector<std::string> blockSstFiles;
        for (size_t i = 0; i <= sstIndex; ++i)
        {
            auto sstFileName = getSstFileName(blockSstPath.string(), i);
            if (!fs::exists(sstFileName))
            {
                std::cerr << "sst file " << sstFileName << " does not exist" << std::endl;
                return BCOS_ERROR_PTR(-1, sstFileName.string() + " does not exist");
            }
            blockSstFiles.emplace_back(sstFileName.string());
        }
        if (nodeConfig->enableSeparateBlockAndState())
        {
            auto blockDBPath = getBlockDBPath(true);
            auto blockRocksDB = StorageInitializer::createRocksDB(blockDBPath, rocksdbOption);
            if (blockRocksDB)
            {
                ingestIntoRocksDB(*blockRocksDB, blockSstFiles, moveSSTFiles);
            }
            else
            {
                std::cerr << "create blockStorage failed" << std::endl;
                return BCOS_ERROR_PTR(-1, "create blockStorage failed");
            }
        }
        else
        {  // import block into state db
            ingestIntoRocksDB(*rocksDB, blockSstFiles, moveSSTFiles);
        }
        stateStorage =
            StorageInitializer::build(std::move(rocksDB), m_protocolInitializer->dataEncryption());
        auto currentBlockNumber = getCurrentBlockNumber(stateStorage);
        std::cout << "The block number of this node: " << currentBlockNumber << std::endl;
        return nullptr;
    }
    stateStorage =
        StorageInitializer::build(std::move(rocksDB), m_protocolInitializer->dataEncryption());
    auto currentBlockNumber = getCurrentBlockNumber(stateStorage);
    std::cout << "The block number of this node: " << currentBlockNumber << std::endl;
    {  // snapshot without tx and receipt
        storage::Entry archivedNumber;
        // the archived number is the first block has full tx and receipt
        archivedNumber.set(std::to_string(currentBlockNumber + 1));
        std::promise<Error::UniquePtr> setPromise;

        stateStorage->asyncSetRow(ledger::SYS_CURRENT_STATE, ledger::SYS_KEY_ARCHIVED_NUMBER,
            archivedNumber, [&](Error::UniquePtr err) { setPromise.set_value(std::move(err)); });
        auto setError = setPromise.get_future().get();
        if (setError)
        {
            std::cerr << "set archived number failed: " << setError->errorMessage() << std::endl;
            return BCOS_ERROR_PTR(-1, "set archived number failed: " + setError->errorMessage());
        }
        std::cout << "The snapshot doesn't contain transactions and receipts, if you want the new "
                     "node to sync historic blocks, please set storage.sync_archived_blocks = true "
                     "in the configuration file."
                  << std::endl;
    }
    return nullptr;
}

std::string Initializer::getStateDBPath(bool _airVersion) const
{
    std::string stateDBPath = m_nodeConfig->enableSeparateBlockAndState() ?
                                  m_nodeConfig->stateDBPath() :
                                  m_nodeConfig->storagePath();
    if (_airVersion)
    {
        return stateDBPath;
    }
    // if the stateDBPath is absolute path, the result stateDBPath will deep
    return tars::ServerConfig::BasePath + ".." + c_fileSeparator + m_nodeConfig->groupId() +
           c_fileSeparator + stateDBPath;
}

std::string Initializer::getBlockDBPath(bool _airVersion) const
{
    std::string blockDBPath = m_nodeConfig->blockDBPath();
    if (_airVersion)
    {
        return blockDBPath;
    }
    // if the stateDBPath is absolute path, the result stateDBPath will deep
    return tars::ServerConfig::BasePath + ".." + c_fileSeparator + m_nodeConfig->groupId() +
           c_fileSeparator + blockDBPath;
}

std::shared_ptr<bcos::storage2::AnyStorage<bcos::h256, bcos::bytes>> Initializer::mptNodeReader()
{
    if (!m_globalStateStorageInitializer)
    {
        return nullptr;
    }
    // The committed plane only: block commit merges each block's node rows (with its flat
    // state, one WriteBatch) into latestBackend(), and eth_getProof targets committed
    // headers — the pending layers of the MultiLayerStorage belong to in-flight blocks and
    // must stay invisible to proofs.
    return bcos::storage2::makeMPTNodeReader(
        m_globalStateStorageInitializer->storage().latestBackend());
}

std::function<
    std::shared_ptr<bcos::storage2::AnyStorage<executor_v1::StateKey, executor_v1::StateValue>>()>
Initializer::stateStorageProvider()
{
    if (!m_globalStateStorageInitializer)
    {
        return {};
    }
    // Captures a shared_ptr (not `this`): the provider outlives this Initializer's
    // stateStorageProvider() call by design (it rides on the RPC NodeService), and the
    // GlobalStateStorageInitializer owns the storage the forked views borrow.
    auto storageInitializer = m_globalStateStorageInitializer;
    return [storageInitializer]() {
        // COMMITTED plane per request: a fresh view over cache -> committed backend, with
        // NO in-flight pending layers. eth_getStorageAt("latest") must observe the same
        // plane as getBalance / getTransactionCount / getCode (committed ledger /
        // scheduler) — Ethereum's "latest = last committed block". A fork() view (which
        // exposes in-flight uncommitted layers) stays available as an explicit opt-in for
        // operators who want the pending window visible.
        return forkCommittedStateView(storageInitializer->storage());
    };
}

std::string Initializer::getConsensusStorageDBPath(bool _airVersion) const
{
    std::string consensusStorageDBPath =
        m_nodeConfig->storagePath() + c_fileSeparator + c_consensusStorageDBName;
    if (_airVersion)
    {
        return consensusStorageDBPath;
    }
    // if the stateDBPath is absolute path, the result stateDBPath will deep
    return tars::ServerConfig::BasePath + ".." + c_fileSeparator + m_nodeConfig->groupId() +
           c_fileSeparator + c_consensusStorageDBName;
}
