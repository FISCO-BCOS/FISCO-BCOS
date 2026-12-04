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
 * @file EthEndpoint.h
 * @author: kyonGuo
 * @date 2024/3/21
 */

#pragma once
#include <bcos-framework/ledger/Ledger.h>
#include <bcos-mempool/MemPoolImpl.h>
#include <bcos-rpc/groupmgr/GroupManager.h>
#include <bcos-rpc/jsonrpc/JsonRpcInterface.h>
#include <bcos-rpc/web3jsonrpc/Web3FilterSystem.h>
#include <bcos-tool/NodeConfig.h>
#include <json/json.h>
#include <variant>

namespace bcos::rpc
{

/**
 * eth entry point to match 'eth_' methods
 */
class EthEndpoint
{
public:
    EthEndpoint(NodeService::Ptr nodeService, FilterSystem::Ptr filterSystem, bool syncTransaction,
        uint64_t gasCap = tool::NodeConfig::DEFAULT_WEB3_RPC_GAS_CAP);
    virtual ~EthEndpoint() = default;

    task::Task<void> protocolVersion(const Json::Value&, Json::Value&);
    task::Task<void> syncing(const Json::Value&, Json::Value&);
    task::Task<void> coinbase(const Json::Value&, Json::Value&);
    task::Task<void> chainId(const Json::Value&, Json::Value&);
    task::Task<void> mining(const Json::Value&, Json::Value&);
    task::Task<void> hashrate(const Json::Value&, Json::Value&);
    task::Task<void> gasPrice(const Json::Value&, Json::Value&);
    task::Task<void> accounts(const Json::Value&, Json::Value&);
    task::Task<void> blockNumber(const Json::Value&, Json::Value&);
    task::Task<void> getBalance(const Json::Value&, Json::Value&);
    task::Task<void> getStorageAt(const Json::Value&, Json::Value&);
    task::Task<void> getTransactionCount(const Json::Value&, Json::Value&);
    task::Task<void> getBlockTxCountByHash(const Json::Value&, Json::Value&);
    task::Task<void> getBlockTxCountByNumber(const Json::Value&, Json::Value&);
    task::Task<void> getUncleCountByBlockHash(const Json::Value&, Json::Value&);
    task::Task<void> getUncleCountByBlockNumber(const Json::Value&, Json::Value&);
    task::Task<void> getCode(const Json::Value&, Json::Value&);
    task::Task<void> sign(const Json::Value&, Json::Value&);
    task::Task<void> signTransaction(const Json::Value&, Json::Value&);
    task::Task<void> sendTransaction(const Json::Value&, Json::Value&);
    task::Task<void> sendRawTransaction(const Json::Value&, Json::Value&);
    task::Task<void> call(const Json::Value&, Json::Value&);
    task::Task<void> estimateGas(const Json::Value&, Json::Value&);
    task::Task<void> getBlockByHash(const Json::Value&, Json::Value&);
    task::Task<void> getBlockByNumber(const Json::Value&, Json::Value&);
    task::Task<void> getTransactionByHash(const Json::Value&, Json::Value&);
    task::Task<void> getTransactionByBlockHashAndIndex(const Json::Value&, Json::Value&);
    task::Task<void> getTransactionByBlockNumberAndIndex(const Json::Value&, Json::Value&);
    task::Task<void> getTransactionReceipt(const Json::Value&, Json::Value&);
    task::Task<void> getUncleByBlockHashAndIndex(const Json::Value&, Json::Value&);
    task::Task<void> getUncleByBlockNumberAndIndex(const Json::Value&, Json::Value&);
    task::Task<void> newFilter(const Json::Value&, Json::Value&);
    task::Task<void> newBlockFilter(const Json::Value&, Json::Value&);
    task::Task<void> newPendingTransactionFilter(const Json::Value&, Json::Value&);
    task::Task<void> uninstallFilter(const Json::Value&, Json::Value&);
    task::Task<void> getFilterChanges(const Json::Value&, Json::Value&);
    task::Task<void> getFilterLogs(const Json::Value&, Json::Value&);
    task::Task<void> getLogs(const Json::Value&, Json::Value&);
    task::Task<std::tuple<protocol::BlockNumber, bool>> getBlockNumberByTag(
        std::string_view blockTag);
    task::Task<std::tuple<protocol::BlockNumber, protocol::BlockNumber>> getBlockNumberAndHeadByTag(
        std::string_view blockTag,
        std::optional<engine::OpCanonicalReader::HeadReadView>* selected = nullptr);
    task::Task<void> maxPriorityFeePerGas(const Json::Value&, Json::Value&);
    // Ethereum/OP lane only (requireEthereumLane / executor_version >= 2): geth-standard
    // methods with no meaning on the legacy FISCO lane.
    task::Task<void> blobBaseFee(const Json::Value&, Json::Value&);
    task::Task<void> feeHistory(const Json::Value&, Json::Value&);
    task::Task<void> getBlockReceipts(const Json::Value&, Json::Value&);
    // Ethereum/OP lanes: the local mempool snapshot grouped by sender and nonce.
    task::Task<void> txpoolStatus(const Json::Value&, Json::Value&);
    task::Task<void> txpoolContent(const Json::Value&, Json::Value&);
    task::Task<void> getProof(const Json::Value&, Json::Value&);

private:
    NodeService::Ptr m_nodeService;
    FilterSystem::Ptr m_filterSystem;
    bool m_syncTransaction;
    uint64_t const m_callGasCap;

    /// eth_getTransactionReceipt's result for @p hash; throws when the tx or receipt is absent.
    task::Task<Json::Value> receiptJson(crypto::HashType const& hash);
    /// The Eth or Op mempool split by sealability (empty when this node has no mempool).
    task::Task<std::vector<txpool::PooledTransaction>> pooledTransactions(std::string_view method);

    /// Everything one block-tag resolution needs, gathered once so eth_getBlockByNumber,
    /// eth_getLogs / eth_newFilter and the state endpoints cannot diverge: `latest`, the
    /// static [web3_rpc] depths, the engine lane's forkchoice safe/finalized and whether an
    /// unset forkchoice value fails closed. On the OP lane (NodeService::opCanonicalReader,
    /// D1 §10.2) latest is the tracker head, safe/finalized are the tracker's with the
    /// finalized (backend) tip as their fallback and the depths are ignored; on the Eth
    /// engine lane an unset value fails closed (-32000 header not found); off the engine
    /// lanes the static depths apply.
    struct TagContext
    {
        protocol::BlockNumber latest = 0;
        protocol::BlockNumber safeDepth = 0;
        protocol::BlockNumber finalizedDepth = 0;
        std::optional<protocol::BlockNumber> safe;
        std::optional<protocol::BlockNumber> finalized;
        bool failClosedOnMissingForkchoice = false;
    };
    task::Task<TagContext> tagContext();

    using HeadReadView = engine::OpCanonicalReader::HeadReadView;
    task::Task<protocol::BlockNumber> ledgerBlockNumberByHash(
        crypto::HashType hash, int32_t notFoundCode);
    task::Task<protocol::BlockNumber> blockNumberInView(
        std::string_view blockTag, HeadReadView const& view);

    /// OP reads the transaction, receipt and requested block rows from one canonical view.
    /// Other lanes look up the transaction and receipt through the ledger.
    task::Task<std::optional<bcos::engine::OpCanonicalReader::ChainTransaction>> lookupTransaction(
        crypto::HashType const& hash, int32_t blockFlags);

    /// The (header block, MPT node reader) pair a state read at @p blockNumber resolves its
    /// root and trie from: the ledger row and the committed-plane reader at or below the
    /// finalized tip (or off the OP lane), the head chain's window block and a reader over
    /// its chain view above it.
    struct StateReadContext
    {
        protocol::Block::Ptr block;
        std::shared_ptr<NodeService::MPTNodeReader> mptReader{};
        std::shared_ptr<NodeService::StateStorage> stateStorage{};
    };
    enum class BlockReadPurpose
    {
        State,
        Receipts
    };
    static constexpr auto c_receiptBlockFlags =
        ledger::HEADER | ledger::TRANSACTIONS | ledger::RECEIPTS;
    static constexpr int32_t blockReadFlags(BlockReadPurpose purpose)
    {
        return purpose == BlockReadPurpose::Receipts ? c_receiptBlockFlags : ledger::HEADER;
    }
    task::Task<StateReadContext> stateReadContext(protocol::BlockNumber blockNumber,
        std::optional<HeadReadView>* selected = nullptr,
        BlockReadPurpose purpose = BlockReadPurpose::State);

    struct SelectedStateBlock
    {
        protocol::BlockNumber number;
        protocol::BlockNumber head;
        StateReadContext state;
    };
    /// When legacyLatest is supplied, let the caller handle a legacy selector that names
    /// the head. Preserve its captured OP view without loading a header or taking its readers.
    /// Object selectors always load from the selected block.
    task::Task<SelectedStateBlock> selectStateBlock(Json::Value const& selector,
        std::optional<HeadReadView>* legacyLatest = nullptr,
        BlockReadPurpose purpose = BlockReadPurpose::State);
    task::Task<SelectedStateBlock> selectStateBlockByHash(
        crypto::HashType hash, bool requireCanonical, BlockReadPurpose purpose);
    task::Task<SelectedStateBlock> selectEthReceiptsInSnapshot(
        std::variant<protocol::BlockNumber, crypto::HashType> selector);

    /// The flat state plane behind `latest`: the OP head chain's view, else the node's
    /// committed-plane provider (NodeService::stateStorageProvider); null when neither is
    /// wired (tars-built NodeService).
    task::Task<std::shared_ptr<NodeService::StateStorage>> latestStateStorage();

    /// Read a flat account field from the same block selected for the latest MPT read.
    task::Task<std::optional<storage::Entry>> latestAccountField(
        StateReadContext const& context, std::string_view address, std::string_view field);

    /// An OP window block by hash (any branch), with @p blockFlag rows.
    task::Task<protocol::Block::Ptr> unfinalizedBlockByHash(
        crypto::HashType const& blockHash, int32_t blockFlag);
    /// eth_getTransactionByBlock*AndIndex's result from a block's own transaction and
    /// receipt rows; null for an index out of range.
    static Json::Value transactionAtIndex(
        protocol::Block& block, uint64_t transactionIndex, crypto::HashType const& blockHash);

    /// @param gasUsed when non-null, set to the receipt's gasUsed.
    /// @param isEstimate true for eth_estimateGas (sizes the budget from the target header and
    ///        refuses an unreadable one rather than substituting a constant).
    /// @param budgetUsed when non-null, set to the gas limit the transaction was actually run
    ///        with. The budget rule (the RPC cap, an explicit `gas`, the target block's limit,
    ///        and the `gas == 0` treatment) is decided in one place, here; a caller that needs the
    ///        number must ask for it rather than re-deriving it, or the two copies drift.
    task::Task<void> call(const Json::Value&, Json::Value&, u256* gasUsed, bool isEstimate,
        uint64_t* budgetUsed = nullptr);
};

}  // namespace bcos::rpc
