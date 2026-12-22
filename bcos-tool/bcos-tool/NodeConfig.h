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
 * @brief configuration for the node
 * @file NodeConfig.h
 * @author: yujiechen
 * @date 2021-06-10
 */
#pragma once
#include "bcos-framework/engine/Constants.h"
#include "bcos-framework/ledger/GenesisConfig.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include "bcos-framework/security/CloudKmsType.h"
#include "bcos-framework/security/KeyEncryptionType.h"
#include "bcos-framework/security/StorageEncryptionType.h"
#include <bcos-crypto/interfaces/crypto/KeyFactory.h>
#include <bcos-framework/Common.h>
#include <bcos-framework/protocol/Protocol.h>
#include <bcos-utilities/LogStream.h>
#include <util/tc_clientsocket.h>
#include <boost/property_tree/ini_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#define NodeConfig_LOG(LEVEL) BCOS_LOG(LEVEL) << LOG_BADGE("NodeConfig")
namespace bcos::tool
{
/// Who decides the next block. NodeConfig::blockDriver() derives it from the lane (genesis
/// executor.version) and the hidden config.ini [debug] section; nothing else chooses it.
enum class BlockDriver : std::uint8_t
{
    PBFT,               // FISCO consensus (txpool + sealer + PBFT/rPBFT)
    Engine,             // an external consensus client over the authenticated Engine API
    DebugSelfProduce,   // the in-process single-node driver
    DebugFollowDevp2p,  // OP lane only: download, verify and commit op-geth blocks over devp2p
};

/// Field set of the authenticated Engine API listener section ([engine_rpc]). It has no enable
/// key: the listener runs whenever blockDriver() is Engine.
struct EngineRpcConfig
{
    std::string listenIP = "127.0.0.1";
    int listenPort = 8551;
    int requestBodySizeLimit = 10485760;
    int batchRequestSizeLimit = 8;
    std::string jwtSecretFile;
    int32_t clockSkewSecs = 60;
    bool enableMinerApi = false;
    bool enableDebugApi = false;
    bool enableTraceApi = false;
    // OP lane only: how many blocks newPayload may sit above the finalized (backend) tip before
    // it answers SYNCING. Range [16, 4096].
    std::int64_t unfinalizedWindow = engine::c_defaultUnfinalizedWindow;
};

class NodeConfig
{
public:
    constexpr static ssize_t DEFAULT_CACHE_SIZE = 32 * 1024 * 1024;
    constexpr static ssize_t DEFAULT_MIN_CONSENSUS_TIME_MS = 3000;
    constexpr static ssize_t DEFAULT_MAX_SEAL_TIME_MS = 600000;
    constexpr static ssize_t DEFAULT_PIPELINE_SIZE = 50;
    constexpr static uint64_t DEFAULT_WEB3_RPC_GAS_CAP = 50'000'000;
    using Ptr = std::shared_ptr<NodeConfig>;
    NodeConfig();

    NodeConfig(const NodeConfig&) = default;
    NodeConfig(NodeConfig&&) = default;
    NodeConfig& operator=(const NodeConfig&) = default;
    NodeConfig& operator=(NodeConfig&&) = default;
    explicit NodeConfig(bcos::crypto::KeyFactory::Ptr _keyFactory);
    virtual ~NodeConfig() = default;

    virtual void loadConfig(std::string const& _configPath, bool enforceChainConfig = false,
        bool enforceGroupId = true);
    virtual void loadServiceConfig(boost::property_tree::ptree const& _pt);
    virtual void loadRpcServiceConfig(boost::property_tree::ptree const& _pt);
    virtual void loadGatewayServiceConfig(boost::property_tree::ptree const& _pt);
    virtual void loadEngineRpcConfig(boost::property_tree::ptree const& _pt);
    virtual void loadDebugConfig(boost::property_tree::ptree const& _pt);

    virtual void loadWithoutTarsFrameworkConfig(boost::property_tree::ptree const& _pt);

    virtual void loadNodeServiceConfig(
        std::string const& _nodeID, boost::property_tree::ptree const& _pt, bool _require = false);

    virtual void loadTarsProxyConfig(const std::string& _tarsProxyConf);

    virtual void loadServiceTarsProxyConfig(
        const std::string& _serviceSectionName, boost::property_tree::ptree const& _pt);

    virtual void loadGenesisConfig(std::string const& _genesisConfigPath);

    virtual void loadConfigFromString(std::string const& _content);

    virtual void loadGenesisConfigFromString(std::string const& _content);

    virtual void loadConfig(boost::property_tree::ptree const& _pt,
        bool _enforceChainConfig = false, bool _enforceGroupId = true);
    virtual void loadGenesisConfig(boost::property_tree::ptree const& _genesisConfig);

    // Keys that have no effect any more, found by the last loadGenesisConfig and loadConfig
    // (genesis first), each spelled "<file> [section] key" and logged as one WARN at load.
    std::vector<std::string> deadKeys() const;

    // the txpool configurations
    size_t txpoolLimit() const;
    int64_t txsExpirationTime() const;
    bool checkBlockLimit() const;

    bool smCryptoType() const;
    std::string const& chainId() const;
    std::string const& groupId() const;
    size_t blockLimit() const;

    /// OP-lane fork schedule from the genesis [op_fork_timestamps] section: activation times
    /// in SECONDS, keyed per block by the L2 block timestamp exactly as op-node keys
    /// rollup.json's *_time fields. Present iff the section is present, which
    /// validateL2Invariants binds both ways to executor.version >= OPSTACK_EXECUTOR_VERSION.
    /// An unset isthmus_time keeps Isthmus as the zero-start baseline (existing chains); a
    /// set one activates the full Bedrock..Karst ladder (Bedrock is genesis, no entry).
    std::optional<ledger::OpForkSchedule> const& opForkSchedule() const;

    /// The chain's EIP-1559 triple from the genesis [op_eip1559] section, or nullopt when the
    /// section is absent (the engine then prices with c_legacyOpEip1559Params). Chain-level and
    /// genesis-frozen: two nodes disagreeing about it would price the same height differently,
    /// so it is part of the genesis pin via generateGenesisData.
    std::optional<ledger::OpEip1559Params> const& opEip1559() const;

    std::string const& privateKeyPath() const;
    std::string const& hsmLibPath() const;
    int const& keyIndex() const;
    int const& encKeyIndex() const;
    std::string const& password() const;

    size_t minSealTime() const;
    bool allowFreeNodeSync() const;
    size_t checkPointTimeoutInterval() const;
    size_t pipelineSize() const;
    bool pipelineAdmissionEnabled() const { return m_pipelineAdmissionEnabled; }
    size_t pipelinePerPeerCapacity() const { return m_pipelinePerPeerCapacity; }
    size_t pipelineLruCapacity() const { return m_pipelineLruCapacity; }
    size_t pipelineMaxPeers() const { return m_pipelineMaxPeers; }

    std::string const& storagePath() const;
    std::string const& stateDBPath() const;
    std::string const& blockDBPath() const;
    std::string const& storageType() const;
    size_t keyPageSize() const;
    bool keyPageSizeConfigured() const;
    void setKeyPageSize(size_t _keyPageSize);
    int maxWriteBufferNumber() const;
    bool enableStatistics() const;
    int maxBackgroundJobs() const;
    // RocksDB table-cache bound: -1 (default) keeps every touched SST open; >= 64 bounds it.
    int maxOpenFiles() const;
    size_t writeBufferSize() const;
    int minWriteBufferNumberToMerge() const;
    size_t blockCacheSize() const;
    bool enableRocksDBBlob() const;
    // MPT pruning (pathdb spec §4.8): retention window in blocks, -1 = disabled (default,
    // archive behavior).
    std::int64_t mptPruneWindow() const;
    // Whether the startup rebuild also DELETES the pre-existing unreachable "/mpt/" garbage it
    // finds (init Phase 3). Default false: the scan is skipped entirely (only a hint is
    // logged — counting the garbage would itself cost the full-table scan).
    bool mptPruneSweepGarbage() const;
    // One-shot offline hex→binary account-table migration at boot
    // ([storage] migrate_account_tables_to_binary, default false). Safe to leave on: once the
    // layout flag in the state DB says "bin" the boot skips the scan entirely.
    bool migrateAccountTablesToBinary() const;
    std::string const& storageDBName() const;
    std::string const& stateDBName() const;
    bool enableArchive() const;
    bool syncArchivedBlocks() const;
    bool enableSeparateBlockAndState() const;
    std::string const& archiveListenIP() const;
    uint16_t archiveListenPort() const;

    bcos::crypto::KeyFactory::Ptr keyFactory();

    bcos::ledger::LedgerConfig::Ptr ledgerConfig();

    std::string const& consensusType() const;
    size_t txGasLimit() const;
    std::string const& genesisData() const;

    std::int64_t epochSealerNum() const;
    std::int64_t epochBlockNum() const;

    bool isAuthCheck() const;
    bool isSerialExecute() const;
    size_t vmCacheSize() const;

    std::string const& authAdminAddress() const;

    std::string const& rpcServiceName() const;
    std::string const& gatewayServiceName() const;

    std::string const& schedulerServiceName() const;
    std::string const& executorServiceName() const;
    std::string const& txpoolServiceName() const;

    std::string const& nodeName() const;

    std::string getDefaultServiceName(
        std::string const& _nodeName, std::string const& _serviceName) const;

    // the rpc configurations
    const std::string& rpcListenIP() const;
    uint16_t rpcListenPort() const;
    uint32_t rpcFilterTimeout() const;
    uint32_t rpcMaxProcessBlock() const;
    /// [rpc] filter_max_block_range: the one-shot eth_getLogs / getLogs range cap
    uint32_t rpcMaxBlockRange() const;
    bool rpcSmSsl() const;
    bool rpcDisableSsl() const;
    /// [rpc] ipc_enable: the local attach socket under storage.data_path (default true)
    bool rpcIpcEnable() const { return m_rpcIpcEnable; }

    // the web3 rpc configurations
    bool enableWeb3Rpc() const;
    const std::string& web3RpcListenIP() const;
    uint16_t web3RpcListenPort() const;
    uint32_t web3FilterTimeout() const;
    uint32_t web3MaxProcessBlock() const;
    /// [web3_rpc] filter_max_block_range: the one-shot eth_getLogs / eth_getFilterLogs cap
    uint32_t web3MaxBlockRange() const;
    uint32_t web3BatchRequestSizeLimit() const;
    uint32_t web3HttpBodySizeLimit() const;
    uint64_t web3GasCap() const { return m_web3GasCap; }
    bool web3EnableCors() const;
    std::string web3CorsAllowedOrigins() const;
    std::string web3CorsAllowedMethods() const;
    std::string web3CorsAllowedHeaders() const;
    int32_t web3CorsMaxAge() const;
    bool web3CorsAllowCredentials() const;
    bool web3SyncTransaction() const;

    // blockTag semantics: how many blocks behind "latest" the "safe" / "finalized" tags
    // point to. Default 0 — PBFT has no finalization window (a committed block is already
    // final), so safe/finalized equal "latest" unless an operator opts into a lag.
    uint32_t web3SafeBlockDepth() const;
    uint32_t web3FinalizedBlockDepth() const;

    // thread pool configuration
    size_t ioThreadCount() const;
    size_t tbbThreadCount() const;

    // Who decides the next block. OP lane (executor.version >= 3): Engine, or
    // DebugFollowDevp2p under [debug] follow_devp2p. v2: DebugSelfProduce under [debug]
    // enable, else Engine. v1: DebugSelfProduce under [debug] enable, else PBFT. v0: PBFT.
    // Throws InvalidConfig for a combination the lane refuses ([debug] enable off v1/v2,
    // follow_devp2p off the OP lane, both together). Reads both files: call it after both are
    // loaded.
    BlockDriver blockDriver() const;

    // Engine API listener: runs whenever blockDriver() is Engine and reads [engine_rpc].
    // The lane decides the method set it serves (v2: the L1 Engine API, v3: OpEngineService).
    bool servesEngineApi() const;
    EngineRpcConfig const& engineApiListener() const;
    // the OP miner namespace (miner_setMaxDASize) on the Engine API listener: [engine_rpc]
    // enable_miner_api, read on the OP lane only. enableMinerApi() is the web3 listener's
    // own switch ([web3_rpc] enable_miner_api); neither reaches the other port.
    bool engineApiMinerApi() const;
    bool enableMinerApi() const;
    // the geth debug namespace (debug_dbGet/debug_getRawHeader/debug_executePayload), scoped
    // per listener like miner. Off by default: it serves the fault-proof preimage oracle
    // (kona-host), not general clients. engineApiDebugApi() gates the Engine API listener
    // ([engine_rpc] enable_debug_api), enableDebugApi() the web3 listener ([web3_rpc]
    // enable_debug_api); neither reaches the other port.
    bool engineApiDebugApi() const;
    bool enableDebugApi() const;
    // Read-only call tracing over retained state; no archive requirement, per listener.
    bool engineApiTraceApi() const;
    bool enableTraceApi() const;
    // OP unfinalized window ([engine_rpc] unfinalized_window, see EngineRpcConfig).
    std::int64_t opUnfinalizedWindow() const;

    // The DebugSelfProduce driver's block parameters, from the hidden [debug] section:
    // block_interval (ms, default 1000), produce_empty_blocks (default true), fee_recipient
    // (default the zero address), prev_randao (32-byte hex; empty = the hash of a fixed seed),
    // fixed_timestamp (seconds; 0 = wall clock). [debug] enable selects the driver itself.
    uint64_t debugBlockInterval() const;
    bool debugProduceEmptyBlocks() const;
    const std::string& debugFeeRecipient() const;
    const std::string& debugPrevRandao() const;
    std::uint64_t debugFixedTimestamp() const;

    // Ethereum L1 EL mode: executor.version=2 under the Engine driver (derived from
    // blockDriver(), nothing configures it). The node is an Ethereum execution-layer client:
    // devp2p sync ([ethereum] network keys; no bootnodes = no peers) and the Engine API run
    // side by side, both committing through EthereumBlockVerifier — no FISCO gateway / PBFT /
    // txpool pipeline.
    bool ethereumELModeEnabled() const;
    // [ethereum] op_block_time_seconds: the OP chain's block cadence in seconds (rollup.json
    // block_time; 2 on every superchain chain). Feeds the header validator's soft
    // block-interval check. Default 2, accepted range [1, 60].
    uint64_t opBlockTimeSeconds() const;
    // [ethereum] op_sync_lag_blocks: how far behind the peer's UNSAFE head the OP-EL sync
    // caps its download (a tip-reorg-avoidance heuristic only — it does NOT track the OP
    // safe/finalized head, which L1 batch derivation defines and which can lag the unsafe
    // head by a whole sequencing window). Default 64, accepted range [0, 10000];
    // 0 = download right up to the peer's tip.
    uint64_t opSyncLagBlocks() const;
    // path to the bootnodes file (enode:// list, geth-style); default ./bootnodes.json
    const std::string& ethereumBootnodesFile() const;
    // eth/68 transaction gossip ([ethereum] tx_gossip, default true): dedicated outbound
    // sessions that exchange pooled transactions with bootnode peers and admit what
    // arrives into the engine mempool. Uses a derived node identity so these sessions
    // can coexist with block sync. Only meaningful in EL mode.
    bool ethereumTxGossipEnabled() const;
    // path to a file holding the 32-byte secp256k1 node private key (hex, optional
    // 0x prefix); empty => auto-generate a persistent key next to the FISCO node key
    // on first start (conf/node.rlpx.key) so the RLPx identity survives restarts
    const std::string& ethereumNodeKeyFile() const;
    uint32_t ethereumMaxBatchSize() const;
    // --- peer serving ---
    // [ethereum] serve_peers (default true): run the inbound RLPx listener and serve
    // headers/bodies/receipts (eth/69, eth/70) to peers; listen_port (default 30303) is
    // the listener's TCP port; max_peers (default 50) caps inbound + outbound sessions.
    bool ethereumServePeers() const;
    uint16_t ethereumListenPort() const;
    size_t ethereumMaxPeers() const;
    // the Ethereum-lane chain id ([chain] chain_id in config.genesis, executor.version >= 2);
    // 0 = unset (never a mainnet fallback)
    uint64_t ethereumChainId() const;
    // EL-mode fork schedule ([fork_timestamps] in config.genesis): L1 PoS chains fork on
    // timestamps (not block heights); 0 means active from genesis, and an absent
    // schedule reads as UINT64_MAX ("not active") — never 0.
    uint64_t ethereumForkLondonTime() const;
    uint64_t ethereumForkParisTime() const;
    uint64_t ethereumForkShanghaiTime() const;
    uint64_t ethereumForkCancunTime() const;
    uint64_t ethereumForkPragueTime() const;
    uint64_t ethereumForkOsakaTime() const;
    uint64_t ethereumForkBpo1Time() const;
    uint64_t ethereumForkBpo2Time() const;
    // The merge (TTD) block number ([fork_timestamps].merge_block in config.genesis):
    // blocks below it follow PoW header rules (non-zero difficulty, ommers allowed),
    // from it onward PoS rules. 0 = PoS from genesis. REQUIRED whenever a
    // [fork_timestamps] section is present — there is no chain-agnostic default.
    uint64_t ethereumMergeBlock() const;
    // Optional operator-pinned finalized checkpoint ([ethereum].finalized_checkpoint in
    // config.ini, "<number>:<0xHASH>"): the committed block at `number` must carry
    // `hash` — a mismatch means the bootnodes serve a wrong fork and is fatal.
    struct EthereumFinalizedCheckpoint
    {
        uint64_t number = 0;
        bcos::crypto::HashType hash;
    };
    std::optional<EthereumFinalizedCheckpoint> const& ethereumFinalizedCheckpoint() const;
    // EIP-6110 deposit contract address ([ethereum] deposit_contract_address in
    // config.ini), consumed by the Prague+ requestsHash cross-check in
    // EthereumBlockVerifier. Defaults to the Ethereum mainnet deposit contract.
    bcos::Address const& ethereumDepositContractAddress() const;
    // EL shallow-reorg window ([ethereum] reorg_window in config.ini): how many committed
    // blocks a reorg may rewind. Every commit journals its pre-block flat-state values
    // (EthereumChainRollback.h) so the chain can roll back up to this depth. Requires
    // storage.mpt_prune_window to be -1 or >= this value (validated in
    // validateELModeInvariants). Default 256.
    std::int64_t ethereumReorgWindow() const;
    // Ethereum-lane (L1 and OP) engine mempool sizing ([ethereum] mempool_capacity /
    // mempool_tx_lifetime_minutes in config.ini): how many transactions the in-process
    // pool holds and how many minutes one lives before expiry. Defaults 5120 / 30.
    size_t ethereumMempoolCapacity() const;
    std::int64_t ethereumMempoolTxLifetimeMinutes() const;
    // [ethereum] mempool_max_txs_per_sender: how many of one sender's transactions the
    // engine mempool holds at once; 0 = unlimited. Default 64 (geth has no such cap on
    // executable transactions; its AccountQueue bounds gapped ones at 64).
    size_t ethereumMempoolMaxTxsPerSender() const;
    // --- discovery ---
    // [ethereum] discovery / discovery_port / dns_discovery_url / max_discovered_peers:
    // devp2p node discovery for the L1 EL lane (discv4 over UDP + the EIP-1459 DNS node
    // list). Bonded discovered nodes are dialed only to fetch a chain the consensus client
    // named. Only meaningful when ethereumELModeEnabled().
    bool ethereumDiscoveryEnabled() const;
    uint16_t ethereumDiscoveryPort() const;
    // enrtree:// URL of this chain's node list; empty (default) = DNS discovery off.
    std::string const& ethereumDnsDiscoveryUrl() const;
    // cap on discovered candidates handed to the dialer per sync round
    size_t ethereumMaxDiscoveredPeers() const;
    // --- end discovery ---

    // config for cert
    const std::string& certPath();
    void setCertPath(const std::string& _certPath);

    const std::string& caCert();
    void setCaCert(const std::string& _caCert);

    const std::string& nodeCert();
    void setNodeCert(const std::string& _nodeCert);

    const std::string& nodeKey();
    void setNodeKey(const std::string& _nodeKey);

    const std::string& smCaCert() const;
    void setSmCaCert(const std::string& _smCaCert);

    const std::string& smNodeCert() const;
    void setSmNodeCert(const std::string& _smNodeCert);
    bool enableLegacySmCertChain() const;

    const std::string& smNodeKey() const;
    void setSmNodeKey(const std::string& _smNodeKey);

    const std::string& enSmNodeCert() const;
    void setEnSmNodeCert(const std::string& _enSmNodeCert);

    const std::string& enSmNodeKey() const;
    void setEnSmNodeKey(const std::string& _enSmNodeKey);

    bool enableLRUCacheStorage() const;
    ssize_t cacheSize() const;

    uint32_t compatibilityVersion() const;
    std::string compatibilityVersionStr() const;

    bool storageSecurityEnable() const;
    std::string storageSecuirtyKeyCenterUrl() const;
    std::string storageSecurityCipherDataKey() const;

    security::KeyEncryptionType keyEncryptionType() const;
    security::StorageEncryptionType storageEncryptionType() const;
    security::CloudKmsType cloudKmsType() const;
    std::string bcosKmsKeySecurityCipherDataKey() const;
    std::string keyEncryptionUrl() const;

    bool enableSendBlockStatusByTree() const;
    bool enableSendTxByTree() const;
    std::int64_t treeWidth() const;

    int sendTxTimeout() const;

    bool withoutTarsFramework() const;
    void setWithoutTarsFramework(bool _withoutTarsFramework);
    void getTarsClientProxyEndpoints(
        const std::string& _clientPrx, std::vector<tars::TC_Endpoint>& _endPoints);

    struct BaselineSchedulerConfig
    {
        bool parallel = false;
        int grainSize = 0;
    };
    BaselineSchedulerConfig const& baselineSchedulerConfig() const;

    struct TarsRPCConfig
    {
        std::string host;
        uint16_t port = 0;
    };
    TarsRPCConfig const& tarsRPCConfig() const;

    bool checkTransactionSignature() const;
    /// [executor] eest_replay_mode. Node-local and NOT part of the genesis config: it changes
    /// which checks admission runs on this node, never what the chain agrees on.
    bool eestReplayMode() const { return m_eestReplayMode; }
    bool singlePointConsensus() const;
    const bytes& forceSender() const;

    ledger::GenesisConfig const& genesisConfig() const;

    bool isValidPort(int port);

    bool enableTxsFromFreeNode() const;
    bool preStoreBackpressureEnabled() const;
    size_t preStoreMaxInflight() const;
    int executorVersion() const;

protected:
    virtual void loadChainConfig(boost::property_tree::ptree const& _pt, bool _enforceGroupId);
    virtual void loadWeb3ChainConfig(boost::property_tree::ptree const& _pt);
    virtual void loadRpcConfig(boost::property_tree::ptree const& _pt);
    virtual void loadWeb3RpcConfig(boost::property_tree::ptree const& _pt);
    virtual void loadCertConfig(boost::property_tree::ptree const& _pt);
    virtual void loadTxPoolConfig(boost::property_tree::ptree const& _pt);
    virtual void loadSecurityConfig(boost::property_tree::ptree const& _pt);
    virtual void loadSealerConfig(boost::property_tree::ptree const& _pt);
    virtual void loadStorageSecurityConfig(boost::property_tree::ptree const& _pt);
    virtual void loadSyncConfig(boost::property_tree::ptree const& _pt);
    virtual void loadEthereumConfig(boost::property_tree::ptree const& _pt);

    virtual void loadStorageConfig(boost::property_tree::ptree const& _pt);
    virtual void loadConsensusConfig(boost::property_tree::ptree const& _pt);

    virtual void loadOthersConfig(boost::property_tree::ptree const& _pt);

    virtual void loadLedgerConfig(boost::property_tree::ptree const& _genesisConfig);

    // load config.genesis
    void loadExecutorConfig(boost::property_tree::ptree const& _pt);
    // EL-mode timestamp fork schedule ([fork_timestamps] in config.genesis)
    void loadForkTimestamps(boost::property_tree::ptree const& _genesisConfig);
    // OP-lane fork schedule ([op_fork_timestamps] in config.genesis)
    void loadOpForkTimestamps(boost::property_tree::ptree const& _genesisConfig);
    // OP-lane chain EIP-1559 parameters ([op_eip1559] in config.genesis)
    void loadOpEip1559(boost::property_tree::ptree const& _genesisConfig);

    // load config.ini
    void loadExecutorNormalConfig(boost::property_tree::ptree const& _pt);

    std::string getServiceName(boost::property_tree::ptree const& _pt,
        std::string const& _configSection, std::string const& _objName,
        std::string const& _defaultValue = "", bool _require = true);
    void checkService(std::string const& _serviceType, std::string const& _serviceName);

    // [features] section loader — exposed to the LoaderProbe test harness like the other
    // per-section loaders.
    void loadGenesisFeatures(boost::property_tree::ptree const& ptree);

private:
    // A6.5: Ethereum-lane genesis alloc parsing (the lane is gated by executor.version >= 2)
    void loadAllocs(boost::property_tree::ptree const& _genesisConfig);
    void loadEthGenesisHeader(boost::property_tree::ptree const& _genesisConfig);
    void validateL2Invariants();

public:
    // Cross-file invariants: blockDriver()'s lane refusals, the v2 Engine driver's
    // [fork_timestamps], the OP-lane mpt_prune_window gate, eest_replay_mode's lane and the EL
    // reorg/prune window pairing. Reads BOTH files' members, so the node initializers call it
    // after both are loaded — deliberately NOT part of the config.ini loaders, because tools
    // load config.ini before config.genesis.
    void validateELModeInvariants() const;

    // Reject storage_security.enable=true on executor_version >= 1 (RocksDBStorage2 commits
    // unencrypted rows while the legacy Ledger reads the same RocksDB through RocksDBStorage and
    // attempts decryption). Shared by validateELModeInvariants() (config.genesis) and
    // LedgerInitializer::build() (on-chain executor_version for upgraded v0 chains).
    void validateStorageSecurityForExecutorVersion(
        int executorVersion, std::string_view source = "executor.version") const;

private:
    bcos::consensus::ConsensusNodeList parseConsensusNodeList(
        boost::property_tree::ptree const& _pt, std::string const& _sectionName,
        std::string const& _subSectionName);

    virtual int64_t checkAndGetValue(boost::property_tree::ptree const& _pt,
        std::string const& _value, std::string const& _defaultValue);


    bcos::crypto::KeyFactory::Ptr m_keyFactory;
    // txpool related configuration
    size_t m_txpoolLimit{};
    int64_t m_txsExpirationTime{};
    bool m_checkBlockLimit = true;
    // permit txs from free node or not
    bool m_enableTxsFromFreeNode = false;
    // pre-store backpressure tunables
    bool m_preStoreBackpressureEnabled = true;
    size_t m_preStoreMaxInflight = 1024;
    // TODO: the block sync module need some configurations?

    // chain configuration
    size_t m_blockLimit{};

    // sealer configuration
    size_t m_minSealTime = 0;
    bool m_allowFreeNode = false;
    size_t m_checkPointTimeoutInterval{};
    size_t m_pipelineSize = 50;
    bool m_pipelineAdmissionEnabled = true;
    size_t m_pipelinePerPeerCapacity = 64;
    size_t m_pipelineLruCapacity = 256;
    size_t m_pipelineMaxPeers = 1024;

    // for security
    std::string m_privateKeyPath;

    std::string m_hsmLibPath;
    int m_keyIndex{};
    int m_encKeyIndex{};
    std::string m_password;

    // for security cloudkms bcoskms hsm configuration
    security::KeyEncryptionType m_keyEncryptionType = security::KeyEncryptionType::LEGACY;
    security::StorageEncryptionType m_storageEncryptionType =
        security::StorageEncryptionType::LEGACY;
    // key url
    std::string m_KeyEncryptionUrl;
    // cloude kms type, 0: AWS, 1: Aliyun...
    security::CloudKmsType m_cloudKmsType = security::CloudKmsType::AWS;
    // bcos kms data key
    std::string m_bcosKmsKeySecurityCipherDataKey;

    // storage security configuration
    bool m_storageSecurityEnable{};
    std::string m_storageSecurityUrl;
    // unsigned short m_storageSecurityKeyCenterPort{};
    std::string m_storageSecurityCipherDataKey;

    // ledger configuration
    bcos::ledger::LedgerConfig::Ptr m_ledgerConfig;
    std::string m_genesisData;

    // Genesis config
    ledger::GenesisConfig m_genesisConfig;

    // storage configuration
    std::string m_storagePath;
    std::string m_storageType = "RocksDB";
    size_t m_keyPageSize = 0;
    bool m_keyPageSizeConfigured = false;
    bool m_enableDBStatistics = false;
    int m_maxWriteBufferNumber = 3;
    int m_maxBackgroundJobs = 3;
    int m_maxOpenFiles = 256;
    size_t m_writeBufferSize = 64 << 21;
    int m_minWriteBufferNumberToMerge = 2;
    size_t m_blockCacheSize = 128 << 20;
    bool m_enableRocksDBBlob = false;
    // MPT pruning (pathdb spec §4.8): a node whose refcount hits 0 at block b is deleted once
    // block b + mptPruneWindow commits; state roots in [head - N, head] stay fully reachable.
    std::int64_t m_mptPruneWindow = -1;  // -1 = disabled (default, archive behavior)
    // Startup garbage sweep (init Phase 3): delete pre-existing unreachable "/mpt/" rows while
    // booting. Default off — the boot skips the scan entirely and only logs a hint (counting
    // the garbage would itself cost the full-table scan).
    bool m_mptPruneSweepGarbage = false;
    // One-shot boot-time migration of the account tables to the binary encoding
    // (libinitializer/AccountTableMigration). Hex-only executor lanes refuse it at boot.
    bool m_migrateAccountTablesToBinary = false;

    bool m_enableArchive = false;
    bool m_syncArchivedBlocks = false;
    bool m_enableSeparateBlockAndState = false;
    std::string m_stateDBPath;
    std::string m_blockDBPath;
    std::string m_archiveListenIP;
    uint16_t m_archiveListenPort = 0;

    std::string m_storageDBName = "storage";
    std::string m_stateDBName = "state";

    // executor config
    size_t m_vmCacheSize = 1024;
    BaselineSchedulerConfig m_baselineSchedulerConfig;
    TarsRPCConfig m_tarsRPCConfig;

    // Pro and Max versions run do not apply to tars admin site
    bool m_withoutTarsFramework = {false};

    // service name to tars endpoints
    std::unordered_map<std::string, std::vector<tars::TC_Endpoint>> m_tarsSN2EndPoints;

    std::string m_rpcServiceName;
    std::string m_gatewayServiceName;

    // the serviceName of other modules
    std::string m_schedulerServiceName;
    std::string m_executorServiceName;
    std::string m_txpoolServiceName;
    std::string m_nodeName;

    // config for rpc
    std::string m_rpcListenIP;
    uint16_t m_rpcListenPort{};
    uint32_t m_rpcFilterTimeout{};
    uint32_t m_rpcMaxProcessBlock{};
    uint32_t m_rpcMaxBlockRange{};
    bool m_rpcSmSsl{};
    bool m_rpcDisableSsl = false;
    bool m_rpcIpcEnable = true;

    // config fro web3 rpc
    bool m_enableWeb3Rpc = false;
    std::string m_web3RpcListenIP;
    uint16_t m_web3RpcListenPort{};
    uint32_t m_web3FilterTimeout{};
    uint32_t m_web3MaxProcessBlock{};
    uint32_t m_web3MaxBlockRange{};
    uint32_t m_web3BatchRequestSizeLimit{};
    uint32_t m_web3HttpBodySizeLimit{};
    uint64_t m_web3GasCap = DEFAULT_WEB3_RPC_GAS_CAP;
    // cors config for web3 rpc
    bool m_web3EnableCors = true;
    std::string m_web3CorsAllowedOrigins = "*";
    std::string m_web3CorsAllowedMethods = "GET, POST, OPTIONS";
    std::string m_web3CorsAllowedHeaders = "Content-Type, Authorization, X-Requested-With";
    int32_t m_web3CorsMaxAge = 86400;
    bool m_web3CorsAllowCredentials = true;
    bool m_web3SyncTransaction = false;
    // blockTag semantics: "safe"/"finalized" point latest - depth blocks behind. Default 0
    // (= "latest"): PBFT commits are final, so no lag unless the operator configures one.
    uint32_t m_web3SafeBlockDepth = 0;
    uint32_t m_web3FinalizedBlockDepth = 0;

    // thread pool configuration
    size_t m_ioThreadCount{};
    size_t m_tbbThreadCount{};

    // config for the Engine API listener ([engine_rpc])
    bool m_enableMinerApi = false;
    bool m_enableDebugApi = false;
    bool m_enableTraceApi = false;
    EngineRpcConfig m_engineRpc;

    // config for the hidden [debug] section (blockDriver() and the DebugSelfProduce driver)
    bool m_debugEnable = false;
    bool m_debugFollowDevp2p = false;
    uint64_t m_debugBlockInterval = 1000;
    bool m_debugProduceEmptyBlocks = true;
    std::string m_debugFeeRecipient = "0x0000000000000000000000000000000000000000";
    // 32-byte hex prevRandao; empty means derive deterministically from a seed.
    std::string m_debugPrevRandao;
    // fixed block timestamp in seconds; 0 = wall clock.
    std::uint64_t m_debugFixedTimestamp = 0;

    // config for sync
    bool m_enableSendBlockStatusByTree = false;
    bool m_enableSendTxByTree = false;
    std::uint32_t m_treeWidth = 3;

    // config for Ethereum L1 EL-mode self-sync ([ethereum] in config.ini)
    uint64_t m_opBlockTimeSeconds = 2;
    uint64_t m_opSyncLagBlocks = 64;
    std::string m_ethereumBootnodesFile = "./bootnodes.json";
    // [ethereum] tx_gossip: eth/68 pooled-transaction gossip with bootnode peers.
    bool m_ethereumTxGossip = true;
    std::string m_ethereumNodeKeyFile;
    uint32_t m_ethereumMaxBatchSize = 192;
    // --- peer serving ---
    bool m_ethereumServePeers = true;
    uint16_t m_ethereumListenPort = 30303;
    size_t m_ethereumMaxPeers = 50;
    uint64_t m_ethereumMergeBlock = 0;
    std::optional<EthereumFinalizedCheckpoint> m_ethereumFinalizedCheckpoint;
    // [ethereum] reorg_window: EL shallow-reorg depth bound (see ethereumReorgWindow()).
    std::int64_t m_ethereumReorgWindow = 256;
    // [ethereum] mempool_capacity / mempool_tx_lifetime_minutes: engine mempool sizing
    // (the L1 and OP lanes; see ethereumMempoolCapacity()).
    size_t m_ethereumMempoolCapacity = 5120;
    std::int64_t m_ethereumMempoolTxLifetimeMinutes = 30;
    size_t m_ethereumMempoolMaxTxsPerSender = 64;
    // --- discovery ---
    bool m_ethereumDiscovery = true;
    uint16_t m_ethereumDiscoveryPort = 30303;
    std::string m_ethereumDnsDiscoveryUrl;
    size_t m_ethereumMaxDiscoveredPeers = 8;
    // --- end discovery ---
    // EIP-6110 deposit contract ([ethereum] deposit_contract_address in config.ini) for the
    // Prague+ requestsHash cross-check. Defaults to the Ethereum mainnet deposit contract —
    // the same address scheduler_v1::c_mainnetDepositContractAddress pins (Sepolia:
    // 0x7f02c3e3c98b133055b8b348b2ac625669182295).
    bcos::Address m_ethereumDepositContractAddress{
        std::string("0x00000000219ab540356cBB839Cbe05303d7705Fa")};
    // The Ethereum-lane chain id, copied from config.genesis's [chain] chain_id
    // (validateL2Invariants) on executor.version >= 2. 0 = unset: a read on a FISCO lane is
    // obviously invalid rather than silently Ethereum mainnet.
    uint64_t m_ethereumChainId = 0;
    // The EL-mode fork schedule ([fork_timestamps] in config.genesis) lives on
    // m_genesisConfig.m_ethereumForkSchedule; the REQUIRED pre-Prague ladder
    // (london..prague) is part of the genesis pin, while the post-Prague tail
    // (osaka/bpo1/bpo2) is deliberately not pinned — those forks activate after
    // genesis and must stay configurable (EIP-2124 fork-id handshake catches
    // divergence). The ethereumFork*Time() getters declared above forward to it;
    // an absent schedule reads as UINT64_MAX ("not active") for every fork —
    // never 0 (0 is the "active from genesis" sentinel).

    // config for cert
    std::string m_certPath;

    std::string m_caCert;
    std::string m_nodeCert;
    std::string m_nodeKey;

    std::string m_smCaCert;
    std::string m_smNodeCert;
    std::string m_smNodeKey;
    std::string m_enSmNodeCert;
    std::string m_enSmNodeKey;
    bool m_enableLegacySmCertChain = false;

    bool m_enableLRUCacheStorage = true;
    ssize_t m_cacheSize = DEFAULT_CACHE_SIZE;  // 32MB for default

    // others config
    int m_sendTxTimeout = -1;
    int64_t checkAndGetValue(const boost::property_tree::ptree& _pt, const std::string& _key);

    // experimental
    bool m_checkTransactionSignature = true;
    bool m_eestReplayMode = false;
    bool m_singlePointConsensus = false;
    bytes m_forceSender;

    std::vector<std::string> m_deadConfigKeys;
    std::vector<std::string> m_deadGenesisKeys;
};

std::string generateGenesisData(
    ledger::GenesisConfig const& genesisConfig, ledger::LedgerConfig const& ledgerConfig);

}  // namespace bcos::tool
