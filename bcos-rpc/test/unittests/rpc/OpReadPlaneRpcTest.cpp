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
 * @file OpReadPlaneRpcTest.cpp
 * @brief EthEndpoint routing over a fake OpCanonicalReader (D1 §10.2): which reads go to the
 *        ledger and which to the facade, on the JSON-RPC surface. The real facade over a real
 *        window is exercised end to end in engine/test/.../OpReadPlaneTest.cpp.
 */

#include "../common/RPCFixture.h"
#include <bcos-framework/engine/OpCanonicalReader.h>
#include <bcos-framework/ledger/EVMAccount.h>
#include <bcos-framework/ledger/LedgerTypeDef.h>
#include <bcos-framework/ledger/SystemConfigs.h>
#include <bcos-framework/protocol/LogEntry.h>
#include <bcos-framework/storage2/MemoryStorage.h>
#include <bcos-ledger/mpt/Account.h>
#include <bcos-ledger/mpt/EthTrieRoots.h>
#include <bcos-ledger/mpt/HashBuilder.h>
#include <bcos-ledger/mpt/MPTReadView.h>
#include <bcos-ledger/mpt/StorageValueCodec.h>
#include <bcos-rlp-protocol/BlockHeaderHash.h>
#include <bcos-rlp-protocol/EthBlockBody.h>
#include <bcos-rlp-protocol/EthBlockHeader.h>
#include <bcos-rlp-protocol/Web3Transaction.h>
#include <bcos-rpc/groupmgr/AirGroupManager.h>
#include <bcos-rpc/jsonrpc/JsonRpcFilterSystem.h>
#include <bcos-rpc/web3jsonrpc/Web3FilterSystem.h>
#include <bcos-rpc/web3jsonrpc/endpoints/EngineEndpoint.h>
#include <bcos-rpc/web3jsonrpc/utils/RpcChainPolicy.h>
#include <bcos-rpc/web3jsonrpc/utils/util.h>
#include <bcos-tars-protocol/protocol/TransactionImpl.h>
#include <bcos-tars-protocol/protocol/Web3RawTransaction.h>
#include <bcos-task/Task.h>
#include <bcos-utilities/DataConvertUtility.h>
#include <boost/test/unit_test.hpp>
#include <algorithm>
#include <array>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace bcos::test
{
namespace
{
using LogSnapshotKey = executor_v1::StateKey;
using LogSnapshotValue = executor_v1::StateValue;
using LogSnapshotRows = storage2::memory_storage::MemoryStorage<LogSnapshotKey, LogSnapshotValue,
    storage2::memory_storage::ORDERED>;

struct ObservedLogSnapshot : LogSnapshotRows
{
    std::function<void(std::string_view)> onRead;
    std::function<void(std::string_view)> onPointRead;
    std::function<void(std::string_view)> onBatchRead;

    task::Task<std::optional<LogSnapshotValue>> readOne(LogSnapshotKey key)
    {
        auto row = co_await LogSnapshotRows::readOne(key);
        auto const table = executor_v1::StateKeyView{key}.m_table;
        if (onRead)
        {
            onRead(table);
        }
        if (onPointRead)
        {
            onPointRead(table);
        }
        co_return row;
    }

    auto readSome(std::ranges::input_range auto keys)
        -> task::Task<std::vector<std::optional<LogSnapshotValue>>>
    {
        std::vector<LogSnapshotKey> keyVec;
        for (auto&& key : keys)
        {
            keyVec.emplace_back(std::forward<decltype(key)>(key));
        }
        std::string table;
        if (!keyVec.empty())
        {
            table = std::string(executor_v1::StateKeyView{keyVec.front()}.m_table);
        }
        auto rows = co_await LogSnapshotRows::readSome(std::move(keyVec));
        if (!table.empty())
        {
            if (onRead)
            {
                onRead(table);
            }
            if (onBatchRead)
            {
                onBatchRead(table);
            }
        }
        co_return rows;
    }
};

protocol::Block::Ptr copyBlock(protocol::BlockFactory& factory, protocol::Block const& block)
{
    bytes encoded;
    block.encode(encoded);
    return factory.createBlock(encoded, false, false);
}

/// A window of hand-built blocks: `headChain` maps the unfinalized heights of the head chain to
/// their hash, `window` holds every unfinalized block (both branches) by hash, `headTxs` the
/// transactions the head chain carries. Flat state can be supplied by hash when needed.
struct FakeReader : engine::OpCanonicalReader
{
    FakeReader(protocol::BlockFactory& factory, FakeLedger& ledger)
      : blockFactory(factory), committedLedger(ledger)
    {}

    struct ReadView : WindowReadView
    {
        explicit ReadView(FakeReader& reader) : reader(reader) {}

        task::Task<protocol::Block::Ptr> block(protocol::BlockNumber number, int32_t) override
        {
            ++reader.windowBlockReads;
            reader.notifyWindowRead(number);
            co_return copyBlock(reader.blockFactory, *blocks.at(number));
        }
        task::Task<std::optional<h256>> blockHash(protocol::BlockNumber number) override
        {
            ++reader.windowHashReads;
            auto it = blocks.find(number);
            if (it == blocks.end() || !it->second || !it->second->blockHeader())
            {
                co_return std::nullopt;
            }
            co_return protocol::canonicalBlockHash(*it->second->blockHeader());
        }
        task::Task<std::optional<protocol::BlockNumber>> blockNumber(h256 hash) override
        {
            for (auto const& [number, block] : blocks)
            {
                if (protocol::canonicalBlockHash(*block->blockHeader()) == hash)
                {
                    co_return number;
                }
            }
            co_return std::nullopt;
        }
        std::shared_ptr<MPTNodeReader> takeMptNodeReader(
            std::shared_ptr<StateStorage>* state) override
        {
            if (state)
            {
                *state = takeStateStorage();
            }
            return std::move(mptReader);
        }
        std::shared_ptr<StateStorage> takeStateStorage() override { return std::move(flatState); }

        FakeReader& reader;
        std::map<protocol::BlockNumber, protocol::Block::Ptr> blocks;
        std::shared_ptr<StateStorage> flatState;
        std::shared_ptr<MPTNodeReader> mptReader;
    };

    protocol::BlockFactory& blockFactory;
    FakeLedger& committedLedger;
    BlockRef finalizedRef;
    BlockRef headRef;
    std::optional<protocol::BlockNumber> safe;
    std::map<protocol::BlockNumber, h256> headChain;
    std::map<h256, protocol::Block::Ptr> window;
    std::map<h256, ChainTransaction> headTxs;
    std::map<h256, ChainTransaction> finalizedTxs;
    std::map<h256, std::shared_ptr<StateStorage>> flatStates;
    std::map<h256, std::shared_ptr<MPTNodeReader>> mptReaders;
    std::function<void()> onCaptureHeadView;
    std::function<void(protocol::BlockNumber)> onWindowRead;
    /// How many times the endpoint asked for the head, and how many views it captured: a read that
    /// resolves the tag and fetches the block out of ONE capture shows 0 head() and 1 capture.
    int headReads = 0;
    int headViewCaptures = 0;
    size_t windowBlockReads = 0;
    size_t windowHashReads = 0;
    /// A hash the window still LISTS (unfinalizedNumberOf answers) but no longer HOLDS
    /// (unfinalizedBlock null): the finalize race between an endpoint's two lookups.
    std::optional<BlockRef> evicted;

    task::Task<BlockRef> finalized() override { co_return finalizedRef; }
    task::Task<BlockRef> head() override
    {
        ++headReads;
        co_return headRef;
    }
    task::Task<protocol::BlockNumber> safeNumber() override
    {
        co_return safe.value_or(finalizedRef.number);
    }
    task::Task<HeadReadView> captureHeadView() override
    {
        ++headViewCaptures;
        auto view = std::make_unique<ReadView>(*this);
        if (auto state = flatStates.find(headRef.hash); state != flatStates.end())
        {
            view->flatState = state->second;
        }
        if (auto state = mptReaders.find(headRef.hash); state != mptReaders.end())
        {
            view->mptReader = state->second;
        }
        for (auto const& block : committedLedger.ledgerData())
        {
            if (block && block->blockHeader()->number() <= finalizedRef.number)
            {
                view->blocks.emplace(block->blockHeader()->number(), block);
            }
        }
        for (auto const& [number, hash] : headChain)
        {
            if (number > finalizedRef.number)
            {
                view->blocks.emplace(number, window.at(hash));
            }
        }
        auto snapshot = HeadReadView{.head = headRef.number,
            .safe = safe.value_or(finalizedRef.number),
            .finalized = finalizedRef.number,
            .window = std::move(view)};
        if (auto callback = std::exchange(onCaptureHeadView, {}))
        {
            callback();
        }
        co_return snapshot;
    }
    task::Task<std::optional<WindowBlockView>> captureWindowView(h256 const& hash) override
    {
        auto it = window.find(hash);
        if (it == window.end())
        {
            co_return std::nullopt;
        }
        auto view = std::make_unique<ReadView>(*this);
        auto const number = it->second->blockHeader()->number();
        view->blocks.emplace(number, it->second);
        if (auto state = flatStates.find(hash); state != flatStates.end())
        {
            view->flatState = state->second;
        }
        if (auto state = mptReaders.find(hash); state != mptReaders.end())
        {
            view->mptReader = state->second;
        }
        co_return WindowBlockView{.number = number, .window = std::move(view)};
    }
    task::Task<std::optional<h256>> canonicalHashAt(protocol::BlockNumber number) override
    {
        auto it = headChain.find(number);
        co_return it == headChain.end() ? std::nullopt : std::optional(it->second);
    }
    std::optional<protocol::BlockNumber> unfinalizedNumberOf(h256 const& hash) const override
    {
        if (evicted && evicted->hash == hash)
        {
            return evicted->number;
        }
        auto it = window.find(hash);
        return it == window.end() ? std::nullopt :
                                    std::optional(it->second->blockHeader()->number());
    }
    task::Task<protocol::Block::Ptr> unfinalizedBlock(h256 const& hash, int32_t) override
    {
        auto it = window.find(hash);
        if (it == window.end())
        {
            co_return nullptr;
        }
        auto block = it->second;
        notifyWindowRead(block->blockHeader()->number());
        co_return copyBlock(blockFactory, *block);
    }
    task::Task<std::optional<ChainTransaction>> transactionOnHeadChain(
        h256 const& txHash, int32_t blockFlag = 0) override
    {
        auto it = headTxs.find(txHash);
        if (it == headTxs.end())
        {
            it = finalizedTxs.find(txHash);
            if (it == finalizedTxs.end())
            {
                co_return std::nullopt;
            }
        }
        auto result = it->second;
        bytes encoded;
        result.receipt->encode(encoded);
        result.receipt = blockFactory.receiptFactory()->createReceipt(encoded);
        result.block = blockFlag != 0 ? copyBlock(blockFactory, *result.block) : nullptr;
        co_return result;
    }
    task::Task<std::shared_ptr<MPTNodeReader>> mptNodeReaderAt(h256 const&) override
    {
        co_return nullptr;
    }
    task::Task<std::shared_ptr<StateStorage>> stateStorageAt(h256 const& hash) override
    {
        auto it = flatStates.find(hash);
        co_return it == flatStates.end() ? nullptr : it->second;
    }

    task::Task<std::shared_ptr<StateStorage>> headStateStorage() override
    {
        auto const hash = headRef.hash;
        co_return co_await stateStorageAt(hash);
    }

    void notifyWindowRead(protocol::BlockNumber number)
    {
        if (onWindowRead)
        {
            onWindowRead(number);
        }
    }
};

struct ReadPlaneTransaction : bcostars::protocol::TransactionImpl
{
    using TransactionImpl::TransactionImpl;
    void markClean() { setTainted(false); }
};

protocol::Transaction::Ptr makeReadPlaneTx(uint64_t nonce, h256 const& hash)
{
    rpc::Web3Transaction web3;
    web3.type = rpc::TransactionType::EIP1559;
    web3.chainId = 1;
    web3.nonce = nonce;
    web3.gasLimit = 21000;
    web3.maxFeePerGas = 150;
    web3.maxPriorityFeePerGas = 20;
    web3.to.emplace(Address("0x1234567890123456789012345678901234567890"));
    web3.signatureR.resize(32);
    web3.signatureS.resize(32);
    web3.signatureR.back() = 1;
    web3.signatureS.back() = 1;
    auto tars = std::make_shared<bcostars::Transaction>(web3.takeToTarsTransaction());
    tars->extraTransactionHash.assign(hash.begin(), hash.end());
    auto tx = std::make_shared<ReadPlaneTransaction>([tars]() { return tars.get(); });
    Address const sender("0x00000000000000000000000000000000000000b1");
    tx->forceSender(bytes(sender.begin(), sender.end()));
    tx->markClean();
    return tx;
}
}  // namespace

class OpReadPlaneRpcFixture : public RPCFixture
{
public:
    OpReadPlaneRpcFixture()
    {
        rpc = factory->buildLocalRpc(groupInfo, nodeService);
        web3JsonRpc = rpc->web3JsonRpc();
        m_ledger->setSystemConfig(magic_enum::enum_name(ledger::SystemConfig::executor_version),
            std::to_string(ledger::OPSTACK_EXECUTOR_VERSION));
        nodeService->setExecutorVersion(ledger::OPSTACK_EXECUTOR_VERSION);

        // The ledger holds 0..tip (finalized); the window holds two siblings at tip+1, the
        // head chain runs through sibling B.
        tip = m_ledger->blockNumber();
        tipHash = protocol::canonicalBlockHash(*m_ledger->ledgerData().at(tip)->blockHeader());
        reader = std::make_shared<FakeReader>(*m_blockFactory, *m_ledger);
        reader->finalizedRef = {tipHash, tip};
        a = windowBlock(0xa1);
        b = windowBlock(0xb1);
        hashA = a.hash;
        hashB = b.hash;
        txA = a.txHash;
        txB = b.txHash;
        BOOST_REQUIRE_NE(hashA.hex(), hashB.hex());
        reader->window[hashA] = a.block;
        reader->window[hashB] = b.block;
        setHead(b);
        nodeService->setOpCanonicalReader(reader);
    }

    /// A window block with the transaction and receipt objects the facade hands out.
    struct WindowBlock
    {
        protocol::Block::Ptr block;
        protocol::Transaction::Ptr tx;
        protocol::TransactionReceipt::Ptr receipt;
        h256 hash;
        h256 txHash;
    };

    void setHead(WindowBlock const& head)
    {
        reader->headRef = {head.hash, tip + 1};
        reader->headChain = {{tip + 1, head.hash}};
        reader->headTxs.clear();
        reader->headTxs[head.txHash] =
            engine::OpCanonicalReader::ChainTransaction{.transaction = head.tx,
                .receipt = head.receipt,
                .blockHash = head.hash,
                .block = head.block};
    }

    void finalize(WindowBlock const& head)
    {
        m_ledger->appendBuiltBlock(head.block);
        reader->finalizedRef = {head.hash, tip + 1};
        reader->window.clear();
        reader->headChain.clear();
        reader->headTxs.clear();
        reader->finalizedTxs[head.txHash] =
            engine::OpCanonicalReader::ChainTransaction{.transaction = head.tx,
                .receipt = head.receipt,
                .blockHash = head.hash,
                .block = head.block};
    }

    /// One block at tip+1 with one transaction whose receipt carries one log; @p salt makes
    /// the header hash and the tx hash distinct per sibling.
    ///
    /// The header commits to what the body actually holds: txsRoot is the transactions-trie root
    /// of the signed envelope (what debug_getRawBlock verifies) and withdrawalsRoot is the empty
    /// list's root (the OP lane never carries withdrawals). A fabricated commitment here would
    /// make every raw-block assertion test the refusal path instead of the bytes.
    WindowBlock windowBlock(uint8_t salt, uint64_t baseFee = 100,
        std::optional<engine::OpCanonicalReader::BlockRef> parent = std::nullopt,
        std::optional<h256> stateRoot = std::nullopt)
    {
        auto const parentRef = parent.value_or(engine::OpCanonicalReader::BlockRef{tipHash, tip});
        auto const number = parentRef.number + 1;
        auto block = m_blockFactory->createBlock();
        auto header = m_blockFactory->blockHeaderFactory()->createBlockHeader();
        header->setNumber(number);
        // Whole seconds: the OP (Eth-shaped) header hash rejects a sub-second timestamp.
        header->setTimestamp(1'700'000'000'000ULL + 1000ULL * salt);
        header->setParentInfo(
            protocol::ParentInfo{.blockNumber = parentRef.number, .blockHash = parentRef.hash});
        header->setGasLimit(30'000'000);
        header->setGasUsed(21'000);
        // OP shape (isOpEthereumBlock): Holocene extraData 250/6, base fee, withdrawals
        // root; the salt keeps the sibling hashes apart through the timestamp.
        header->setExtraData(bytes{0x00, 0x00, 0x00, 0x00, 0xfa, 0x00, 0x00, 0x00, 0x06});
        header->setBaseFee(baseFee);
        header->setWithdrawalsRoot(ledger::mpt::emptyRootHash());
        header->setExcessBlobGas(0);
        header->setBlobGasUsed(0);
        if (stateRoot)
        {
            header->setStateRoot(*stateRoot);
        }

        h256 const txHash(static_cast<unsigned>(salt));
        auto tx = makeReadPlaneTx(0, txHash);
        // The signed envelope, exactly as the transactions trie keys it.
        auto const envelope = bcostars::protocol::reassembleWeb3RawTransaction(
            tx->extraTransactionBytes(), tx->signatureData());
        header->setTxsRoot(ledger::mpt::calculateTransactionsRoot(
            std::vector<bcos::bytesConstRef>{{envelope.data(), envelope.size()}}));
        header->setRLPHash(protocol::canonicalBlockHash(*header));
        block->setBlockHeader(header);
        std::vector<protocol::LogEntry> logs;
        // Four topics: the filter's empty `topics` array parses into positional sets, and a
        // log with fewer topics than positions never matches (LogMatcher::matches).
        logs.emplace_back(bytes(20, salt), h256s{h256(1U), h256(2U), h256(3U), h256(4U)}, bytes{});
        auto receipt =
            m_blockFactory->receiptFactory()->createReceipt(21'000, "", logs, 0, {}, number);
        receipt->setTransactionIndex(0);
        block->appendTransaction(tx);
        block->appendReceipt(receipt);
        block->appendTransactionMetaData(
            m_blockFactory->createTransactionMetaData(txHash, std::string{}));
        return WindowBlock{.block = block,
            .tx = tx,
            .receipt = receipt,
            .hash = protocol::canonicalBlockHash(*header),
            .txHash = txHash};
    }

    Json::Value call(std::string const& method, Json::Value params = Json::arrayValue)
    {
        Json::Value req;
        req["jsonrpc"] = "2.0";
        req["id"] = 1;
        req["method"] = method;
        req["params"] = std::move(params);
        std::promise<bytes> promise;
        web3JsonRpc->onRPCRequest(
            printJson(req), [&promise](bytes resp, boost::beast::http::status) {
                promise.set_value(std::move(resp));
            });
        auto const raw = promise.get_future().get();
        Json::Value value;
        Json::Reader().parse(std::string(raw.begin(), raw.end()), value);
        return value;
    }
    static Json::Value params(std::initializer_list<Json::Value> values)
    {
        Json::Value out(Json::arrayValue);
        for (auto const& v : values)
        {
            out.append(v);
        }
        return out;
    }
    Json::Value blockByNumber(std::string const& tag)
    {
        return call("eth_getBlockByNumber", params({tag, false}))["result"];
    }

    Rpc::Ptr rpc;
    Web3JsonRpcImpl::Ptr web3JsonRpc;
    std::shared_ptr<FakeReader> reader;
    protocol::BlockNumber tip = 0;
    h256 tipHash;
    WindowBlock a;
    WindowBlock b;
    h256 hashA;
    h256 hashB;
    h256 txA;
    h256 txB;
};

BOOST_FIXTURE_TEST_SUITE(OpReadPlaneRpcTest, OpReadPlaneRpcFixture)

BOOST_AUTO_TEST_CASE(BalanceByRetainedBlockHash)
{
    namespace mpt = ledger::mpt;
    auto const address = Address{"0x00000000000000000000000000000000000000b1"};
    using TrieNodes = storage2::memory_storage::MemoryStorage<h256, bytes>;
    auto makeBranch = [&](TrieNodes& nodes, uint8_t salt, unsigned balance) {
        mpt::Account account;
        account.balance = balance;
        auto const changes =
            std::map<h256, std::optional<bytes>>{{mpt::accountKeyHash(address), account.encode()}};
        auto trie = task::syncWait(mpt::commitTrie(nodes, mpt::emptyRootHash(), changes));
        task::syncWait(mpt::flushTrieNodes(nodes, trie.newNodes));
        auto branch = windowBlock(salt, 100, std::nullopt, trie.root);
        reader->mptReaders[branch.hash] =
            std::make_shared<engine::OpCanonicalReader::MPTNodeReader>(nodes);
        reader->window[branch.hash] = branch.block;
        return branch;
    };

    TrieNodes oldNodes;
    TrieNodes newNodes;
    auto const oldTip = makeBranch(oldNodes, 0xa2, 17);
    auto const newTip = makeBranch(newNodes, 0xb2, 34);
    setHead(newTip);

    Json::Value selector(Json::objectValue);
    selector["blockHash"] = oldTip.hash.hexPrefixed();
    auto getBalance = [&](Json::Value const& block) {
        return call("eth_getBalance", params({address.hexPrefixed(), block}));
    };
    BOOST_CHECK_EQUAL(getBalance(selector)["result"].asString(), "0x11");
    selector["requireCanonical"] = false;
    BOOST_CHECK_EQUAL(getBalance(selector)["result"].asString(), "0x11");
    selector["requireCanonical"] = true;
    BOOST_CHECK_EQUAL(getBalance(selector)["error"]["code"].asInt(), -32000);
    BOOST_CHECK_EQUAL(getBalance(oldTip.hash.hexPrefixed())["error"]["code"].asInt(), -32602);
    selector["blockHash"] = h256(1).hexPrefixed();
    BOOST_CHECK_EQUAL(getBalance(selector)["error"]["code"].asInt(), -32001);
    selector["blockHash"] = newTip.hash.hexPrefixed();
    BOOST_CHECK_EQUAL(getBalance(selector)["result"].asString(), "0x22");

    Json::Value height(Json::objectValue);
    height["blockNumber"] = toQuantity(tip + 1);
    BOOST_CHECK_EQUAL(getBalance(height)["result"].asString(), "0x22");
    setHead(oldTip);
    BOOST_CHECK_EQUAL(getBalance(height)["result"].asString(), "0x11");
    BOOST_CHECK_EQUAL(getBalance(selector)["error"]["code"].asInt(), -32000);

    // The canonical check and trie read use the same head snapshot even when a later FCU
    // changes the selected branch before the RPC finishes.
    selector["blockHash"] = oldTip.hash.hexPrefixed();
    reader->onCaptureHeadView = [&] { setHead(newTip); };
    BOOST_CHECK_EQUAL(getBalance(selector)["result"].asString(), "0x11");
    BOOST_CHECK_EQUAL(getBalance(selector)["error"]["code"].asInt(), -32000);
}

BOOST_AUTO_TEST_CASE(StateQueriesByRetainedBlockHash)
{
    namespace mpt = ledger::mpt;
    using TrieNodes = storage2::memory_storage::MemoryStorage<h256, bytes>;
    using FlatStorage = storage2::memory_storage::MemoryStorage<executor_v1::StateKey,
        executor_v1::StateValue, storage2::memory_storage::ORDERED>;
    Address const accountAddress("0x00000000000000000000000000000000000000b1");
    auto const address = accountAddress.hexPrefixed();
    h256 const slot(1U);
    auto makeBranch = [&](TrieNodes& nodes, uint8_t value) {
        auto commit = [&](h256 const& key, bytes data) {
            auto trie = task::syncWait(mpt::commitTrie(nodes, mpt::emptyRootHash(),
                std::map<h256, std::optional<bytes>>{{key, std::move(data)}}));
            task::syncWait(mpt::flushTrieNodes(nodes, trie.newNodes));
            return trie.root;
        };
        bytes const code{0x60, value};
        mpt::Account account;
        account.nonce = value;
        account.codeHash = crypto::keccak256Hash(ref(code));
        account.storageRoot = commit(mpt::slotKeyHash(slot), bytes{value});
        auto root = commit(mpt::accountKeyHash(accountAddress), account.encode());
        auto branch = windowBlock(value, 100, std::nullopt, root);
        reader->window[branch.hash] = branch.block;
        reader->mptReaders[branch.hash] =
            std::make_shared<engine::OpCanonicalReader::MPTNodeReader>(nodes);

        FlatStorage storage;
        bcos::storage::Entry codeEntry;
        codeEntry.set(std::string(code.begin(), code.end()));
        task::syncWait(storage2::writeOne(storage,
            executor_v1::StateKey{ledger::SYS_CODE_BINARY, account.codeHash.toRawString()},
            std::move(codeEntry)));
        reader->flatStates[branch.hash] =
            storage2::makeOwningAnyStorage<executor_v1::StateKey, executor_v1::StateValue>(
                std::move(storage));
        return branch;
    };
    TrieNodes firstNodes;
    TrieNodes secondNodes;
    auto const first = makeBranch(firstNodes, 0x11);
    auto const second = makeBranch(secondNodes, 0x22);
    setHead(second);
    auto const queries = [&](Json::Value const& selector) {
        return std::array{call("eth_getStorageAt", params({address, "0x1", selector})),
            call("eth_getTransactionCount", params({address, selector})),
            call("eth_getCode", params({address, selector})),
            call("eth_getProof", params({address, params({slot.hexPrefixed()}), selector}))};
    };
    auto const checkResults = [&](Json::Value const& selector, char const* quantity,
                                  char const* code, h256 const& value) {
        auto const responses = queries(selector);
        BOOST_CHECK_EQUAL(responses[0]["result"].asString(), value.hexPrefixed());
        BOOST_CHECK_EQUAL(responses[1]["result"].asString(), quantity);
        BOOST_CHECK_EQUAL(responses[2]["result"].asString(), code);
        auto const& proof = responses[3]["result"];
        BOOST_CHECK_EQUAL(proof["nonce"].asString(), quantity);
        BOOST_REQUIRE_EQUAL(proof["storageProof"].size(), 1U);
        BOOST_CHECK_EQUAL(proof["storageProof"][0U]["value"].asString(), quantity);
        BOOST_CHECK(!proof["accountProof"].empty());
        BOOST_CHECK(!proof["storageProof"][0U]["proof"].empty());
    };
    Json::Value byNumber(Json::objectValue);
    byNumber["blockNumber"] = toQuantity(tip + 1);
    checkResults(byNumber, "0x22", "0x6022", h256(0x22U));

    Json::Value byHash(Json::objectValue);
    byHash["blockHash"] = first.hash.hexPrefixed();
    auto const capturesBefore = reader->headViewCaptures;
    checkResults(byHash, "0x11", "0x6011", h256(0x11U));
    byHash["requireCanonical"] = false;
    checkResults(byHash, "0x11", "0x6011", h256(0x11U));
    BOOST_CHECK_EQUAL(reader->headViewCaptures, capturesBefore);
    byHash["requireCanonical"] = true;
    for (auto const& response : queries(byHash))
    {
        BOOST_CHECK_EQUAL(response["error"]["code"].asInt(), -32000);
    }
    byHash["blockHash"] = h256(1U).hexPrefixed();
    for (auto const& response : queries(byHash))
    {
        BOOST_CHECK_EQUAL(response["error"]["code"].asInt(), -32001);
    }
    byHash["blockHash"] = first.hash.hexPrefixed();
    setHead(first);
    checkResults(byHash, "0x11", "0x6011", h256(0x11U));
    checkResults(byNumber, "0x11", "0x6011", h256(0x11U));

    // The account trie still commits to code after its content row is lost.
    bytes const firstCode{0x60, 0x11};
    auto const firstCodeHash = crypto::keccak256Hash(ref(firstCode));
    task::syncWait(storage2::removeOne(*reader->flatStates.at(first.hash),
        executor_v1::StateKey{ledger::SYS_CODE_BINARY, firstCodeHash.toRawString()}));
    auto const missingCode = call("eth_getCode", params({address, byHash}));
    BOOST_CHECK_EQUAL(missingCode["error"]["code"].asInt(), -32004);
    BOOST_CHECK_EQUAL(
        missingCode["error"]["message"].asString(), "Code not available at selected block");
    auto const emptyCode =
        call("eth_getCode", params({"0x00000000000000000000000000000000000000b2", byHash}));
    BOOST_CHECK_EQUAL(emptyCode["result"].asString(), "0x");
}

// latest = the facade's head, finalized = its finalized tip, safe = tracker or finalized; the
// [web3_rpc] depths do not apply on this lane.
BOOST_AUTO_TEST_CASE(TagsFollowTheFacade)
{
    nodeService->setSafeBlockDepth(3);
    nodeService->setFinalizedBlockDepth(7);
    auto const headTag = toQuantity(tip + 1);
    auto const tipTag = toQuantity(tip);
    BOOST_CHECK_EQUAL(call("eth_blockNumber")["result"].asString(), headTag);
    BOOST_CHECK_EQUAL(blockByNumber("latest")["hash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(blockByNumber(headTag)["hash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(blockByNumber("finalized")["number"].asString(), tipTag);
    BOOST_CHECK_EQUAL(blockByNumber("finalized")["hash"].asString(), tipHash.hexPrefixed());
    BOOST_CHECK_EQUAL(blockByNumber("safe")["number"].asString(), tipTag);
    reader->safe = tip + 1;
    BOOST_CHECK_EQUAL(blockByNumber("safe")["hash"].asString(), hashB.hexPrefixed());
    // Finalized heights read the ledger exactly as before.
    BOOST_CHECK_EQUAL(blockByNumber(tipTag)["hash"].asString(), tipHash.hexPrefixed());
    BOOST_CHECK_EQUAL(blockByNumber("0x1")["number"].asString(), "0x1");
    // Above the head: null.
    BOOST_CHECK(blockByNumber(toQuantity(tip + 2)).isNull());
}

BOOST_AUTO_TEST_CASE(SafeBlockUsesCapturedHeadDuringReorg)
{
    setHead(a);
    reader->safe = tip + 1;
    reader->onCaptureHeadView = [&] {
        setHead(b);
        reader->safe.reset();
    };

    auto const captured = blockByNumber("safe");
    BOOST_REQUIRE(captured.isObject());
    BOOST_CHECK_EQUAL(captured["hash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK_EQUAL(blockByNumber("safe")["hash"].asString(), tipHash.hexPrefixed());
    BOOST_CHECK_EQUAL(blockByNumber("latest")["hash"].asString(), hashB.hexPrefixed());
}

// By hash: any window block, from its own rows. By number: the head chain only.
BOOST_AUTO_TEST_CASE(SideBranchByHashOnly)
{
    auto const headTag = toQuantity(tip + 1);
    auto sideBlock = call("eth_getBlockByHash", params({hashA.hexPrefixed(), true}))["result"];
    BOOST_REQUIRE(sideBlock.isObject());
    BOOST_CHECK_EQUAL(sideBlock["number"].asString(), headTag);
    BOOST_CHECK_EQUAL(sideBlock["hash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK_EQUAL(sideBlock["transactions"].size(), 1U);
    BOOST_CHECK_EQUAL(
        call("eth_getBlockTransactionCountByHash", params({hashA.hexPrefixed()}))["result"]
            .asString(),
        "0x1");
    auto sideReceipts = call("eth_getBlockReceipts", params({hashA.hexPrefixed()}))["result"];
    BOOST_REQUIRE(sideReceipts.isArray());
    BOOST_REQUIRE_EQUAL(sideReceipts.size(), 1U);
    BOOST_CHECK_EQUAL(sideReceipts[0U]["blockHash"].asString(), hashA.hexPrefixed());
    auto byIndex = call(
        "eth_getTransactionByBlockHashAndIndex", params({hashA.hexPrefixed(), "0x0"}))["result"];
    BOOST_REQUIRE(byIndex.isObject());
    BOOST_CHECK_EQUAL(byIndex["blockHash"].asString(), hashA.hexPrefixed());
    // Never by number.
    BOOST_CHECK_EQUAL(blockByNumber(headTag)["hash"].asString(), hashB.hexPrefixed());
    auto headReceipts = call("eth_getBlockReceipts", params({headTag}))["result"];
    BOOST_REQUIRE_EQUAL(headReceipts.size(), 1U);
    BOOST_CHECK_EQUAL(headReceipts[0U]["blockHash"].asString(), hashB.hexPrefixed());
    // Switch the head to A: the same reads now describe A.
    setHead(a);
    BOOST_CHECK_EQUAL(blockByNumber("latest")["hash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK_EQUAL(
        call("eth_getBlockReceipts", params({headTag}))["result"][0U]["blockHash"].asString(),
        hashA.hexPrefixed());
}

// Both finalized and unfinalized transactions use the captured head's chain view.
BOOST_AUTO_TEST_CASE(TransactionsUseTheCapturedHeadChain)
{
    auto const headTag = toQuantity(tip + 1);
    auto receiptB = call("eth_getTransactionReceipt", params({txB.hexPrefixed()}))["result"];
    BOOST_REQUIRE(receiptB.isObject());
    BOOST_CHECK_EQUAL(receiptB["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(receiptB["blockNumber"].asString(), headTag);
    auto txJson = call("eth_getTransactionByHash", params({txB.hexPrefixed()}))["result"];
    BOOST_REQUIRE(txJson.isObject());
    BOOST_CHECK_EQUAL(txJson["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK(call("eth_getTransactionReceipt", params({txA.hexPrefixed()}))["result"].isNull());
    BOOST_CHECK(call("eth_getTransactionByHash", params({txA.hexPrefixed()}))["result"].isNull());
    // A durable row that is ahead of the captured view does not show up in the response.
    h256 const ledgerTx(0xeeU);
    auto tx = makeReadPlaneTx(7, ledgerTx);
    auto receipt = m_blockFactory->receiptFactory()->createReceipt(
        21'000, "", std::vector<protocol::LogEntry>{}, 0, {}, tip);
    auto finalizedBlock = m_blockFactory->createBlock();
    finalizedBlock->setBlockHeader(m_ledger->ledgerData().at(tip)->blockHeader());
    finalizedBlock->appendTransaction(tx);
    finalizedBlock->appendTransactionMetaData(
        m_blockFactory->createTransactionMetaData(ledgerTx, std::string{}));
    finalizedBlock->appendReceipt(receipt);
    m_ledger->replaceBlock(finalizedBlock);
    m_ledger->storeTxAndReceipt(tx, receipt);
    BOOST_CHECK(
        call("eth_getTransactionReceipt", params({ledgerTx.hexPrefixed()}))["result"].isNull());
    reader->finalizedTxs[ledgerTx] = engine::OpCanonicalReader::ChainTransaction{
        .transaction = tx, .receipt = receipt, .blockHash = tipHash, .block = finalizedBlock};
    auto ledgerReceipt =
        call("eth_getTransactionReceipt", params({ledgerTx.hexPrefixed()}))["result"];
    BOOST_REQUIRE(ledgerReceipt.isObject());
    BOOST_CHECK_EQUAL(ledgerReceipt["blockHash"].asString(), tipHash.hexPrefixed());
    setHead(a);
    BOOST_CHECK(call("eth_getTransactionReceipt", params({txB.hexPrefixed()}))["result"].isNull());
    BOOST_CHECK_EQUAL(
        call("eth_getTransactionReceipt", params({txA.hexPrefixed()}))["result"]["blockHash"]
            .asString(),
        hashA.hexPrefixed());
}

// eth_getLogs over an unfinalized height scans the head chain's block; a range that ends at
// `latest` reaches it.
BOOST_AUTO_TEST_CASE(LogsOverTheWindow)
{
    auto const headTag = toQuantity(tip + 1);
    Json::Value filter(Json::objectValue);
    filter["fromBlock"] = headTag;
    filter["toBlock"] = "latest";
    filter["address"] = Json::Value(Json::arrayValue);
    filter["topics"] = Json::Value(Json::arrayValue);
    auto logs = call("eth_getLogs", params({filter}))["result"];
    BOOST_REQUIRE(logs.isArray());
    BOOST_REQUIRE_EQUAL(logs.size(), 1U);
    BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(logs[0U]["blockNumber"].asString(), headTag);
    setHead(a);
    logs = call("eth_getLogs", params({filter}))["result"];
    BOOST_REQUIRE_EQUAL(logs.size(), 1U);
    BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), hashA.hexPrefixed());
    // By block hash: the side branch's own logs.
    Json::Value byHash(Json::objectValue);
    byHash["blockHash"] = hashB.hexPrefixed();
    byHash["address"] = Json::Value(Json::arrayValue);
    byHash["topics"] = Json::Value(Json::arrayValue);
    logs = call("eth_getLogs", params({byHash}))["result"];
    BOOST_REQUIRE_EQUAL(logs.size(), 1U);
    BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), hashB.hexPrefixed());
}

BOOST_AUTO_TEST_CASE(LogRangesKeepTheirCapturedBranchDuringReorg)
{
    auto const first = tip + 1;
    auto const second = tip + 2;
    auto a2 = windowBlock(0xa2, 100, engine::OpCanonicalReader::BlockRef{hashA, first});
    auto b2 = windowBlock(0xb2, 100, engine::OpCanonicalReader::BlockRef{hashB, first});
    reader->window[a2.hash] = a2.block;
    reader->window[b2.hash] = b2.block;
    reader->headRef = {b2.hash, second};
    reader->headChain.emplace(second, b2.hash);
    reader->safe = first;

    Json::Value filter(Json::objectValue);
    filter["fromBlock"] = "safe";
    filter["toBlock"] = "latest";
    auto const id = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!id.empty());
    auto checkLogs = [&](Json::Value const& logs, h256 const& firstHash, h256 const& secondHash) {
        BOOST_REQUIRE_EQUAL(logs.size(), 2U);
        BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), firstHash.hexPrefixed());
        BOOST_CHECK_EQUAL(logs[1U]["blockHash"].asString(), secondHash.hexPrefixed());
    };

    for (auto const* method : {"eth_getLogs", "eth_getFilterLogs"})
    {
        reader->headRef = {b2.hash, second};
        reader->headChain = {{first, hashB}, {second, b2.hash}};
        reader->window[b2.hash] = b2.block;
        bool switched = false;
        reader->onWindowRead = [&](protocol::BlockNumber number) {
            if (!switched && number == first)
            {
                switched = true;
                reader->headRef = {a2.hash, second};
                reader->headChain = {{first, hashA}, {second, a2.hash}};
                reader->window.erase(b2.hash);
            }
        };
        auto const arguments =
            std::string_view(method) == "eth_getLogs" ? params({filter}) : params({id});
        auto const response = call(method, arguments);
        reader->onWindowRead = {};
        BOOST_REQUIRE(switched);
        checkLogs(response["result"], hashB, b2.hash);
        checkLogs(call(method, arguments)["result"], hashA, a2.hash);
    }
}

// The remaining rerouted reads, each against the head chain's window block: by-number index
// lookups, block tx count, the head base fee behind eth_gasPrice, eth_feeHistory's block
// source, and block filters.
BOOST_AUTO_TEST_CASE(RemainingReadsFollowTheHeadChain)
{
    auto const headTag = toQuantity(tip + 1);
    auto byIndex =
        call("eth_getTransactionByBlockNumberAndIndex", params({headTag, "0x0"}))["result"];
    BOOST_REQUIRE(byIndex.isObject());
    BOOST_CHECK_EQUAL(byIndex["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(byIndex["hash"].asString(), txB.hexPrefixed());
    // Both the window and ledger paths return JSON null for an out-of-range index.
    auto outOfRange = call("eth_getTransactionByBlockNumberAndIndex", params({headTag, "0x1"}));
    BOOST_CHECK(outOfRange["result"].isNull());
    BOOST_CHECK_EQUAL(
        call("eth_getBlockTransactionCountByNumber", params({headTag}))["result"].asString(),
        "0x1");
    // eth_gasPrice = head base fee (the window block's 100) + the OP suggested tip.
    auto const expectedGasPrice = toQuantity(
        u256(100) + u256(rpc::suggestedPriorityFeeWei(ledger::OPSTACK_EXECUTOR_VERSION)));
    BOOST_CHECK_EQUAL(call("eth_gasPrice")["result"].asString(), expectedGasPrice);
    BOOST_CHECK_EQUAL(call("eth_blobBaseFee")["result"].asString(), "0x1");
    // eth_feeHistory with newest = latest reads the window block through the block source.
    auto fees =
        call("eth_feeHistory", params({"0x1", "latest", Json::Value(Json::arrayValue)}))["result"];
    BOOST_REQUIRE(fees.isObject());
    BOOST_CHECK_EQUAL(fees["oldestBlock"].asString(), headTag);
    BOOST_REQUIRE_EQUAL(fees["baseFeePerGas"].size(), 2U);
    BOOST_CHECK_EQUAL(fees["baseFeePerGas"][0U].asString(), "0x64");
    // Switch the head: the same reads describe A.
    setHead(a);
    BOOST_CHECK_EQUAL(call("eth_getTransactionByBlockNumberAndIndex",
                          params({headTag, "0x0"}))["result"]["blockHash"]
                          .asString(),
        hashA.hexPrefixed());
}

BOOST_AUTO_TEST_CASE(FeeHistoryKeepsItsCapturedBranchDuringReorg)
{
    auto const first = tip + 1;
    auto const second = tip + 2;
    auto a2 = windowBlock(0xa2, 112, engine::OpCanonicalReader::BlockRef{hashA, first});
    auto b2 = windowBlock(0xb2, 122, engine::OpCanonicalReader::BlockRef{hashB, first});
    reader->window[a2.hash] = a2.block;
    reader->window[b2.hash] = b2.block;
    reader->headRef = {b2.hash, second};
    reader->headChain.emplace(second, b2.hash);
    bool switched = false;
    reader->onWindowRead = [&](protocol::BlockNumber number) {
        if (!switched && number == first)
        {
            switched = true;
            reader->headRef = {a2.hash, second};
            reader->headChain = {{first, hashA}, {second, a2.hash}};
            reader->window.erase(b2.hash);
        }
    };
    auto const result = call("eth_feeHistory", params({"0x2", "latest"}))["result"];
    BOOST_REQUIRE(switched);
    BOOST_REQUIRE_EQUAL(result["baseFeePerGas"].size(), 3U);
    BOOST_CHECK_EQUAL(result["baseFeePerGas"][1U].asString(), toQuantity(122));
    auto const nextResult = call("eth_feeHistory", params({"0x2", "latest"}))["result"];
    BOOST_REQUIRE_EQUAL(nextResult["baseFeePerGas"].size(), 3U);
    BOOST_CHECK_EQUAL(nextResult["baseFeePerGas"][1U].asString(), toQuantity(112));
}

BOOST_AUTO_TEST_CASE(PayloadBodiesFollowTheHeadChain)
{
    rpc::EngineEndpoint engine(nodeService);
    auto invoke = [&](auto method, Json::Value const& request) {
        Json::Value response;
        task::syncWait((engine.*method)(request, response));
        return response["result"];
    };
    auto const headTag = toQuantity(tip + 1);
    auto const byRange =
        invoke(&rpc::EngineEndpoint::getPayloadBodiesByRangeV1, params({headTag, "0x1"}));
    BOOST_REQUIRE(byRange.isArray());
    BOOST_REQUIRE_EQUAL(byRange.size(), 1U);
    BOOST_REQUIRE(byRange[0U].isObject());
    BOOST_CHECK_EQUAL(byRange[0U]["transactions"].size(), 1U);
    BOOST_CHECK(byRange[0U]["withdrawals"] == Json::Value(Json::arrayValue));
    auto const byHash = invoke(&rpc::EngineEndpoint::getPayloadBodiesByHashV1,
        params({params({hashA.hexPrefixed(), hashB.hexPrefixed(), h256(0x77U).hexPrefixed()})}));
    BOOST_REQUIRE_EQUAL(byHash.size(), 3U);
    BOOST_CHECK(byHash[0U]["withdrawals"] == Json::Value(Json::arrayValue));
    BOOST_CHECK(byHash[1U] == byRange[0U]);
    BOOST_CHECK(byHash[2U].isNull());
    BOOST_CHECK(invoke(
        &rpc::EngineEndpoint::getPayloadBodiesByRangeV1, params({toQuantity(tip + 2), "0x1"}))
            .empty());
}

BOOST_AUTO_TEST_CASE(PayloadBodiesRangeKeepsItsCapturedBranchDuringReorg)
{
    auto const first = tip + 1;
    auto const second = tip + 2;
    auto a2 = windowBlock(0xa2, 112, engine::OpCanonicalReader::BlockRef{hashA, first});
    auto b2 = windowBlock(0xb2, 122, engine::OpCanonicalReader::BlockRef{hashB, first});
    a.block->setTransaction(0, makeReadPlaneTx(1, a.txHash));
    a2.block->setTransaction(0, makeReadPlaneTx(2, a2.txHash));
    reader->window[a2.hash] = a2.block;
    reader->window[b2.hash] = b2.block;
    reader->headRef = {b2.hash, second};
    reader->headChain.emplace(second, b2.hash);

    rpc::EngineEndpoint endpoint(nodeService);
    auto fetchRange = [&] {
        Json::Value response;
        task::syncWait(
            endpoint.getPayloadBodiesByRangeV1(params({toQuantity(first), "0x2"}), response));
        return response["result"];
    };
    auto const before = fetchRange();
    BOOST_REQUIRE_EQUAL(before.size(), 2U);
    bool switched = false;
    reader->onWindowRead = [&](protocol::BlockNumber number) {
        if (!switched && number == first)
        {
            switched = true;
            reader->headRef = {a2.hash, second};
            reader->headChain = {{first, hashA}, {second, a2.hash}};
            reader->window.erase(b2.hash);
        }
    };

    auto const during = fetchRange();
    BOOST_REQUIRE(switched);
    BOOST_CHECK(during == before);
    auto const after = fetchRange();
    BOOST_REQUIRE_EQUAL(after.size(), 2U);
    BOOST_CHECK(after[0U] != before[0U]);
    BOOST_CHECK(after[1U] != before[1U]);
}

BOOST_AUTO_TEST_CASE(PollingFiltersReportFinalizedReplacement)
{
    auto const blockId = call("eth_newBlockFilter")["result"].asString();
    auto const pendingId = call("eth_newPendingTransactionFilter")["result"].asString();
    auto legacy = std::make_shared<rpc::JsonRpcFilterSystem>(*ioServicePool->getIOService(),
        rpc->groupManager(), groupId, /*filterTimeout=*/10'000, /*maxBlockProcessPerReq=*/1,
        /*maxBlockRange=*/2);
    auto const legacyId =
        u256(task::syncWait(legacy->newFilter(legacy->requestFactory()->create())));
    auto pollLegacy = [&] { return task::syncWait(legacy->getFilterChanges(legacyId)); };
    auto changes = [&](std::string const& id) {
        auto result = call("eth_getFilterChanges", params({id}))["result"];
        BOOST_REQUIRE(result.isArray());
        return result;
    };
    for (auto const& id : {blockId, pendingId})
    {
        BOOST_CHECK(changes(id).empty());
    }
    BOOST_CHECK(pollLegacy().empty());
    setHead(a);
    for (auto const& id : {blockId, pendingId})
    {
        BOOST_CHECK(changes(id).empty());
    }
    finalize(a);
    auto const blocks = changes(blockId);
    auto const transactions = changes(pendingId);
    auto const legacyLogs = pollLegacy();
    BOOST_REQUIRE_EQUAL(blocks.size(), 1U);
    BOOST_CHECK(transactions.empty());
    BOOST_REQUIRE_EQUAL(legacyLogs.size(), 1U);
    BOOST_CHECK_EQUAL(blocks[0U].asString(), hashA.hexPrefixed());
    BOOST_CHECK_EQUAL(legacyLogs[0U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK(changes(blockId).empty());
}

BOOST_AUTO_TEST_CASE(LogPollRemovesObservedSiblingAfterItIsPruned)
{
    h256 const txHash(0xccU);
    bytes const address(20, 0xcc);
    std::vector<protocol::LogEntry> const additionalLogs{
        {bytes(20, 0xdd), h256s{h256(1U)}, bytes{}}, {address, h256s{h256(9U)}, bytes{}},
        {address, h256s{h256(1U)}, bytes{0xab}}};
    b.block->appendTransaction(makeReadPlaneTx(1, txHash));
    b.block->appendTransactionMetaData(
        m_blockFactory->createTransactionMetaData(txHash, std::string{}));
    b.block->appendReceipt(m_blockFactory->receiptFactory()->createReceipt(
        21'000, "", additionalLogs, 0, {}, tip + 1));

    Json::Value filter(Json::objectValue);
    filter["fromBlock"] = toQuantity(tip + 1);
    filter["address"] =
        params({toHexStringWithPrefix(address), toHexStringWithPrefix(bytes(20, 0xa1))});
    filter["topics"] = params({h256(1U).hexPrefixed()});
    auto const logId = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!logId.empty());
    filter["topics"] = params({h256(42U).hexPrefixed()});
    auto const noMatchId = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!noMatchId.empty());

    auto const observed = call("eth_getFilterChanges", params({logId}))["result"];
    BOOST_REQUIRE_EQUAL(observed.size(), 1U);
    BOOST_CHECK_EQUAL(observed[0U]["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(observed[0U]["transactionHash"].asString(), txHash.hexPrefixed());
    BOOST_CHECK_EQUAL(observed[0U]["transactionIndex"].asString(), "0x1");
    BOOST_CHECK_EQUAL(observed[0U]["logIndex"].asString(), "0x3");
    BOOST_CHECK(!observed[0U]["removed"].asBool());
    auto const noMatchBefore = call("eth_getFilterChanges", params({noMatchId}))["result"];
    BOOST_CHECK(noMatchBefore.isArray());
    BOOST_CHECK(noMatchBefore.empty());

    setHead(a);
    finalize(a);
    auto const changes = call("eth_getFilterChanges", params({logId}))["result"];
    BOOST_REQUIRE_EQUAL(changes.size(), 2U);
    auto removed = observed[0U];
    removed["removed"] = true;
    BOOST_CHECK(changes[0U] == removed);
    BOOST_CHECK_EQUAL(changes[1U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK_EQUAL(changes[1U]["transactionHash"].asString(), txA.hexPrefixed());
    BOOST_CHECK(!changes[1U]["removed"].asBool());
    auto const noMatchAfter = call("eth_getFilterChanges", params({noMatchId}))["result"];
    BOOST_CHECK(noMatchAfter.isArray());
    BOOST_CHECK(noMatchAfter.empty());
    BOOST_CHECK(call("eth_getFilterChanges", params({logId}))["result"].empty());
}

BOOST_AUTO_TEST_CASE(DefaultLogFilterPollsReplacementAtItsInstallationHeight)
{
    auto const id =
        call("eth_newFilter", params({Json::Value(Json::objectValue)}))["result"].asString();
    BOOST_REQUIRE(!id.empty());
    auto const before = call("eth_getFilterChanges", params({id}))["result"];
    BOOST_CHECK(before.isArray());
    BOOST_CHECK(before.empty());

    setHead(a);
    auto const changes = call("eth_getFilterChanges", params({id}))["result"];
    BOOST_REQUIRE_EQUAL(changes.size(), 1U);
    BOOST_CHECK_EQUAL(changes[0U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK(!changes[0U]["removed"].asBool());
    finalize(a);
    auto const after = call("eth_getFilterChanges", params({id}))["result"];
    BOOST_CHECK(after.isArray());
    BOOST_CHECK(after.empty());
}

BOOST_AUTO_TEST_CASE(DefaultLogFilterPollsTheWholeReplacedInstallationChain)
{
    auto const a2 = windowBlock(0xa2, 100, engine::OpCanonicalReader::BlockRef{hashA, tip + 1});
    auto const b2 = windowBlock(0xb2, 100, engine::OpCanonicalReader::BlockRef{hashB, tip + 1});
    reader->window[b2.hash] = b2.block;
    reader->headRef = {b2.hash, tip + 2};
    reader->headChain.emplace(tip + 2, b2.hash);

    auto const id =
        call("eth_newFilter", params({Json::Value(Json::objectValue)}))["result"].asString();
    BOOST_REQUIRE(!id.empty());
    BOOST_CHECK(call("eth_getFilterChanges", params({id}))["result"].empty());

    // The full replacement has finalized before this client's next poll.
    m_ledger->appendBuiltBlock(a.block);
    m_ledger->appendBuiltBlock(a2.block);
    reader->headRef = {a2.hash, tip + 2};
    reader->finalizedRef = reader->headRef;
    reader->headChain.clear();
    reader->window.clear();

    auto const changes = call("eth_getFilterChanges", params({id}))["result"];
    BOOST_REQUIRE_EQUAL(changes.size(), 2U);
    BOOST_CHECK_EQUAL(changes[0U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK_EQUAL(changes[1U]["blockHash"].asString(), a2.hash.hexPrefixed());
    BOOST_CHECK(!changes[0U]["removed"].asBool());
    BOOST_CHECK(!changes[1U]["removed"].asBool());
    BOOST_CHECK(call("eth_getFilterChanges", params({id}))["result"].empty());
}

BOOST_AUTO_TEST_CASE(EthLedgerSnapshotLogPollRemovesObservedSibling)
{
    using StateKey = executor_v1::StateKey;
    using StateValue = executor_v1::StateValue;
    using State = storage2::memory_storage::MemoryStorage<StateKey, StateValue,
        storage2::memory_storage::ORDERED>;

    nodeService->setOpCanonicalReader(nullptr);
    nodeService->setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
    std::shared_ptr<rpc::NodeService::StateStorage> canonical;
    nodeService->setEthLogReorgPolicy(8, [&] { return canonical; });

    auto publish = [&](WindowBlock const& head) {
        State storage;
        auto rows = ledger::buildPrewriteBlockRows(
            head.block, nullptr, *m_blockFactory, head.hash, /*writeNonces=*/false);
        for (auto& [key, entry] : rows.rows)
        {
            task::syncWait(storage2::writeOne(storage, std::move(key), std::move(entry)));
        }
        bytes receipt;
        head.receipt->encode(receipt);
        StateValue entry;
        entry.set(std::move(receipt));
        task::syncWait(storage2::writeOne(storage,
            StateKey{ledger::SYS_HASH_2_RECEIPT, bcos::concepts::bytebuffer::toView(head.txHash)},
            std::move(entry)));
        canonical = storage2::makeOwningAnyStorage<StateKey, StateValue>(std::move(storage));
    };

    publish(b);
    Json::Value filter(Json::objectValue);
    filter["fromBlock"] = toQuantity(tip + 1);
    auto const logId = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!logId.empty());
    auto const observed = call("eth_getFilterChanges", params({logId}))["result"];
    BOOST_REQUIRE_EQUAL(observed.size(), 1U);
    BOOST_CHECK_EQUAL(observed[0U]["blockHash"].asString(), hashB.hexPrefixed());

    publish(a);
    auto const changes = call("eth_getFilterChanges", params({logId}))["result"];
    BOOST_REQUIRE_EQUAL(changes.size(), 2U);
    auto removed = observed[0U];
    removed["removed"] = true;
    BOOST_CHECK(changes[0U] == removed);
    BOOST_CHECK_EQUAL(changes[1U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK(!changes[1U]["removed"].asBool());
    BOOST_CHECK(call("eth_getFilterChanges", params({logId}))["result"].empty());
}

BOOST_AUTO_TEST_CASE(EthLogsByHashKeepsOneSnapshotAcrossBlockRows)
{
    nodeService->setOpCanonicalReader(nullptr);
    nodeService->setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
    std::shared_ptr<rpc::NodeService::StateStorage> canonical;
    nodeService->setEthLogReorgPolicy(8, [&] { return canonical; });

    auto makeSnapshot = [&](WindowBlock const& tipBlock,
                            std::function<void(std::string_view)> onRead) {
        ObservedLogSnapshot storage;
        auto rows = ledger::buildPrewriteBlockRows(
            tipBlock.block, nullptr, *m_blockFactory, tipBlock.hash, /*writeNonces=*/false);
        for (auto& [key, entry] : rows.rows)
        {
            task::syncWait(storage2::writeOne(storage, std::move(key), std::move(entry)));
        }
        bytes encodedReceipt;
        tipBlock.receipt->encode(encodedReceipt);
        LogSnapshotValue entry;
        entry.set(std::move(encodedReceipt));
        task::syncWait(storage2::writeOne(storage,
            LogSnapshotKey{
                ledger::SYS_HASH_2_RECEIPT, bcos::concepts::bytebuffer::toView(tipBlock.txHash)},
            std::move(entry)));
        storage.onRead = std::move(onRead);
        return storage2::makeOwningAnyStorage<LogSnapshotKey, LogSnapshotValue>(std::move(storage));
    };
    auto const replacement = makeSnapshot(a, {});
    Json::Value oldFilter(Json::objectValue);
    oldFilter["blockHash"] = hashB.hexPrefixed();
    Json::Value newFilter(Json::objectValue);
    newFilter["blockHash"] = hashA.hexPrefixed();

    canonical = makeSnapshot(b, {});
    auto const before = call("eth_getLogs", params({oldFilter}))["result"];
    BOOST_REQUIRE_EQUAL(before.size(), 1U);
    BOOST_CHECK_EQUAL(before[0U]["transactionHash"].asString(), b.txHash.hexPrefixed());

    for (auto table : {ledger::SYS_HASH_2_NUMBER, ledger::SYS_NUMBER_2_BLOCK_HEADER,
             ledger::SYS_NUMBER_2_TXS, ledger::SYS_HASH_2_RECEIPT})
    {
        bool switched = false;
        canonical = makeSnapshot(b, [&](std::string_view actual) {
            if (!switched && actual == table)
            {
                switched = true;
                canonical = replacement;
            }
        });
        BOOST_TEST_CONTEXT("replace the canonical block after reading " << table)
        {
            auto const observed = call("eth_getLogs", params({oldFilter}));
            BOOST_CHECK(switched);
            BOOST_CHECK(observed["result"] == before);
            auto const old = call("eth_getLogs", params({oldFilter}));
            BOOST_CHECK_EQUAL(old["error"]["code"].asInt(), Web3DefaultError);
            auto const current = call("eth_getLogs", params({newFilter}))["result"];
            BOOST_REQUIRE_EQUAL(current.size(), 1U);
            BOOST_CHECK_EQUAL(current[0U]["transactionHash"].asString(), a.txHash.hexPrefixed());
        }
    }
}

BOOST_AUTO_TEST_CASE(FailedLogPollKeepsItsCursor)
{
    Json::Value filter(Json::objectValue);
    filter["fromBlock"] = toQuantity(tip + 1);
    auto const id = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!id.empty());

    finalize(a);
    reader->onWindowRead = [](protocol::BlockNumber) {
        throw std::runtime_error("injected finalized log poll read error");
    };
    BOOST_CHECK(call("eth_getFilterChanges", params({id})).isMember("error"));
    reader->onWindowRead = {};

    auto const logs = call("eth_getFilterChanges", params({id}))["result"];
    BOOST_REQUIRE_EQUAL(logs.size(), 1U);
    BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK(call("eth_getFilterChanges", params({id}))["result"].empty());
}

BOOST_AUTO_TEST_CASE(BlockHashFilterLogsStillReadTheNamedSibling)
{
    Json::Value filter(Json::objectValue);
    filter["blockHash"] = hashB.hexPrefixed();
    auto const id = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!id.empty());
    setHead(a);

    auto const logs = call("eth_getFilterLogs", params({id}))["result"];
    BOOST_REQUIRE_EQUAL(logs.size(), 1U);
    BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(logs[0U]["transactionHash"].asString(), txB.hexPrefixed());
    BOOST_CHECK(!logs[0U]["removed"].asBool());
}

BOOST_AUTO_TEST_CASE(FinalizedLogsByHashResolveInOneView)
{
    finalize(b);
    Json::Value filter(Json::objectValue);
    filter["blockHash"] = hashB.hexPrefixed();
    auto const before = reader->headViewCaptures;
    auto const logs = call("eth_getLogs", params({filter}))["result"];
    BOOST_CHECK_EQUAL(reader->headViewCaptures, before + 1);
    BOOST_REQUIRE_EQUAL(logs.size(), 1U);
    BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(logs[0U]["blockNumber"].asString(), toQuantity(tip + 1));
    BOOST_CHECK_EQUAL(logs[0U]["transactionHash"].asString(), txB.hexPrefixed());
    BOOST_CHECK_EQUAL(logs[0U]["transactionIndex"].asString(), "0x0");
    BOOST_CHECK_EQUAL(logs[0U]["logIndex"].asString(), "0x0");
    BOOST_CHECK(!logs[0U]["removed"].asBool());

    auto const id = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!id.empty());
    auto const beforePoll = reader->headViewCaptures;
    auto const polled = call("eth_getFilterLogs", params({id}))["result"];
    BOOST_CHECK_EQUAL(reader->headViewCaptures, beforePoll + 1);
    BOOST_CHECK(polled == logs);

    auto noMatch = filter;
    noMatch["topics"].append(h256(99U).hexPrefixed());
    auto const empty = call("eth_getLogs", params({noMatch}))["result"];
    BOOST_REQUIRE(empty.isArray());
    BOOST_CHECK(empty.empty());

    b.block->clearReceipts();
    auto const unreadable = call("eth_getLogs", params({filter}));
    BOOST_CHECK(!unreadable.isMember("result"));
    BOOST_CHECK_EQUAL(unreadable["error"]["code"].asInt(), -32603);
}

BOOST_AUTO_TEST_CASE(ConcurrentLogPollReturnsThePageOnce)
{
    auto pollNode = std::make_shared<rpc::NodeService>(
        m_ledger, nullptr, nullptr, nullptr, nullptr, m_blockFactory, nullptr);
    pollNode->setOpCanonicalReader(reader);
    auto groupManager = std::make_shared<rpc::AirGroupManager>(chainId, groupInfo, pollNode);
    auto filters = std::make_shared<rpc::Web3FilterSystem>(*ioServicePool->getIOService(),
        groupManager, groupId, /*filterTimeout=*/10'000, /*maxBlockProcessPerReq=*/1,
        /*maxBlockRange=*/2);
    auto request = filters->requestFactory()->create();
    Json::Value range(Json::objectValue);
    range["fromBlock"] = toQuantity(tip + 1);
    range["toBlock"] = toQuantity(tip + 2);
    request->fromJson(range, tip + 1, 0, 0, std::nullopt, std::nullopt, false);
    auto const id = u256(task::syncWait(filters->newFilter(request)));

    auto next = windowBlock(0xa2, 100, engine::OpCanonicalReader::BlockRef{hashA, tip + 1});
    finalize(a);
    m_ledger->appendBuiltBlock(next.block);
    reader->finalizedRef = {next.hash, tip + 2};
    reader->headRef = reader->finalizedRef;

    Json::Value overlap;
    bool interleaved = false;
    reader->onWindowRead = [&](protocol::BlockNumber number) {
        if (number == tip + 1 && !std::exchange(interleaved, true))
        {
            overlap = task::syncWait(filters->getFilterChanges(id));
        }
    };
    auto const first = task::syncWait(filters->getFilterChanges(id));
    BOOST_REQUIRE_EQUAL(first.size(), 1U);
    BOOST_CHECK_EQUAL(first[0U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK(overlap.isArray());
    BOOST_CHECK(overlap.empty());

    auto const following = task::syncWait(filters->getFilterChanges(id));
    BOOST_REQUIRE_EQUAL(following.size(), 1U);
    BOOST_CHECK_EQUAL(following[0U]["blockHash"].asString(), next.hash.hexPrefixed());
}

BOOST_AUTO_TEST_CASE(LogPollRewindsMultipleBlocksAcrossPages)
{
    auto groupManager = std::make_shared<rpc::AirGroupManager>(chainId, groupInfo, nodeService);
    auto filters = std::make_shared<rpc::Web3FilterSystem>(*ioServicePool->getIOService(),
        groupManager, groupId, /*filterTimeout=*/10'000, /*maxBlockProcessPerReq=*/1,
        /*maxBlockRange=*/3);
    auto request = filters->requestFactory()->create();
    Json::Value range(Json::objectValue);
    range["fromBlock"] = toQuantity(tip + 1);
    range["toBlock"] = toQuantity(tip + 2);
    request->fromJson(range, tip + 1, 0, 0, std::nullopt, std::nullopt, false);
    auto const id = u256(task::syncWait(filters->newFilter(request)));
    auto poll = [&] { return task::syncWait(filters->getFilterChanges(id)); };

    auto const a2 = windowBlock(0xa2, 100, engine::OpCanonicalReader::BlockRef{hashA, tip + 1});
    auto const b2 = windowBlock(0xb2, 100, engine::OpCanonicalReader::BlockRef{hashB, tip + 1});
    reader->window[a2.hash] = a2.block;
    reader->window[b2.hash] = b2.block;
    reader->headRef = {b2.hash, tip + 2};
    reader->headChain.emplace(tip + 2, b2.hash);

    auto const oldFirst = poll();
    auto const oldSecond = poll();
    BOOST_REQUIRE_EQUAL(oldFirst.size(), 1U);
    BOOST_REQUIRE_EQUAL(oldSecond.size(), 1U);
    BOOST_CHECK_EQUAL(oldFirst[0U]["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK_EQUAL(oldSecond[0U]["blockHash"].asString(), b2.hash.hexPrefixed());
    BOOST_CHECK(poll().empty());

    reader->headRef = {a2.hash, tip + 2};
    reader->headChain = {{tip + 1, hashA}, {tip + 2, a2.hash}};
    auto removedFirst = oldFirst[0U];
    auto removedSecond = oldSecond[0U];
    removedFirst["removed"] = true;
    removedSecond["removed"] = true;
    auto const firstRemovalPage = poll();
    BOOST_REQUIRE_EQUAL(firstRemovalPage.size(), 1U);
    BOOST_CHECK(firstRemovalPage[0U] == removedFirst);
    auto const secondRemovalPage = poll();
    BOOST_REQUIRE_EQUAL(secondRemovalPage.size(), 1U);
    BOOST_CHECK(secondRemovalPage[0U] == removedSecond);

    auto const firstNewPage = poll();
    BOOST_REQUIRE_EQUAL(firstNewPage.size(), 1U);
    BOOST_CHECK_EQUAL(firstNewPage[0U]["blockHash"].asString(), hashA.hexPrefixed());
    BOOST_CHECK(!firstNewPage[0U]["removed"].asBool());
    auto const secondNewPage = poll();
    BOOST_REQUIRE_EQUAL(secondNewPage.size(), 1U);
    BOOST_CHECK_EQUAL(secondNewPage[0U]["blockHash"].asString(), a2.hash.hexPrefixed());
    BOOST_CHECK(!secondNewPage[0U]["removed"].asBool());
    BOOST_CHECK(poll().empty());
}

BOOST_AUTO_TEST_CASE(LogHistoryCapacityExpiresFilterInsteadOfLosingReversibleLogs)
{
    struct TestFilters : rpc::Web3FilterSystem
    {
        using FilterSystem::m_logHistoryBudget;
        using Web3FilterSystem::Web3FilterSystem;
    };
    auto groupManager = std::make_shared<rpc::AirGroupManager>(chainId, groupInfo, nodeService);
    auto filters = std::make_shared<TestFilters>(*ioServicePool->getIOService(), groupManager,
        groupId, /*filterTimeout=*/10'000, /*maxBlockProcessPerReq=*/1, /*maxBlockRange=*/2);
    auto request = filters->requestFactory()->create();
    Json::Value range(Json::objectValue);
    range["fromBlock"] = toQuantity(tip + 1);
    request->fromJson(range, tip + 1, 0, 0, std::nullopt, std::nullopt, false);
    auto makeFilter = [&] { return u256(task::syncWait(filters->newFilter(request))); };
    auto const id = makeFilter();

    // Reserve the listener's entire budget on behalf of other filters without allocating logs.
    constexpr size_t budget = 64 * 1024 * 1024;
    BOOST_REQUIRE(filters->m_logHistoryBudget->replace(0, budget));
    BOOST_CHECK_THROW(task::syncWait(filters->getFilterChanges(id)), rpc::JsonRpcException);
    BOOST_CHECK(!task::syncWait(filters->uninstallFilter(id)));
    filters->m_logHistoryBudget->release(budget);

    auto const recovered = task::syncWait(filters->getFilterChanges(makeFilter()));
    BOOST_REQUIRE_EQUAL(recovered.size(), 1U);
    BOOST_CHECK_EQUAL(recovered[0U]["blockHash"].asString(), hashB.hexPrefixed());
}

// The fake's missing committed MPT reader provides a distinct error after the correct
// block has been found on disk.
BOOST_AUTO_TEST_CASE(GetProofByHashSurvivesFinalizeRace)
{
    reader->evicted = engine::OpCanonicalReader::BlockRef{tipHash, tip};
    m_ledger->indexBlockHash(tipHash, tip);
    auto const resp =
        call("eth_getProof", params({"0x00000000000000000000000000000000000000b1",
                                 Json::Value(Json::arrayValue), tipHash.hexPrefixed()}));
    BOOST_REQUIRE(resp.isMember("error"));
    BOOST_CHECK_EQUAL(resp["error"]["message"].asString(), "MPT not enabled on this node");
}

BOOST_AUTO_TEST_CASE(GetProofByHashRejectsPrunedSibling)
{
    finalize(b);
    reader->evicted = engine::OpCanonicalReader::BlockRef{hashA, tip + 1};
    auto const resp =
        call("eth_getProof", params({"0x00000000000000000000000000000000000000b1",
                                 Json::Value(Json::arrayValue), hashA.hexPrefixed()}));
    BOOST_CHECK_EQUAL(resp["error"]["message"].asString(), "Block not found");
}

BOOST_AUTO_TEST_CASE(NegativeLedgerBlockNumberReturnsNull)
{
    h256 const hash(0xffU);
    m_ledger->indexBlockHash(hash, -1);
    auto const resp = call("eth_getBlockTransactionCountByHash", params({hash.hexPrefixed()}));
    BOOST_CHECK(!resp.isMember("error"));
    BOOST_CHECK(resp["result"].isNull());
}

BOOST_AUTO_TEST_CASE(LatestFlatStateAndPendingNonceFollowHead)
{
    using FlatStorage = storage2::memory_storage::MemoryStorage<executor_v1::StateKey,
        executor_v1::StateValue, storage2::memory_storage::ORDERED>;
    Address const sender("0x00000000000000000000000000000000000000b1");
    auto const table = ledger::account::ethLaneAccountTableName(sender);
    auto setState = [&](h256 const& hash, std::string nonce, std::string balance) {
        FlatStorage storage;
        bcos::storage::Entry nonceEntry;
        nonceEntry.set(std::move(nonce));
        task::syncWait(storage2::writeOne(storage,
            executor_v1::StateKey{table, ledger::ACCOUNT_TABLE_FIELDS::NONCE},
            std::move(nonceEntry)));
        bcos::storage::Entry balanceEntry;
        balanceEntry.set(std::move(balance));
        task::syncWait(storage2::writeOne(
            storage, executor_v1::StateKey{table, "balance"}, std::move(balanceEntry)));
        reader->flatStates[hash] =
            storage2::makeOwningAnyStorage<executor_v1::StateKey, executor_v1::StateValue>(
                std::move(storage));
    };
    setState(hashA, "1", "22");
    setState(hashB, "2", "33");

    bcos::storage::Entry finalizedNonce;
    finalizedNonce.set(std::string("0"));
    m_ledger->setStorageAt(
        sender.hex(), std::string(ledger::ACCOUNT_TABLE_FIELDS::NONCE), std::move(finalizedNonce));
    txpool::MemPoolImpl pool;
    nodeService->setMemPool(pool);
    auto const address = sender.hexPrefixed();
    auto nonce = [&](char const* tag) {
        return call("eth_getTransactionCount", params({address, tag}))["result"].asString();
    };
    BOOST_CHECK_EQUAL(nonce("pending"), "0x2");
    BOOST_CHECK_EQUAL(nonce("latest"), "0x2");
    BOOST_CHECK_EQUAL(
        call("eth_getBalance", params({address, "latest"}))["result"].asString(), "0x21");
    std::array transactions{makeReadPlaneTx(2, h256(0x82U)), makeReadPlaneTx(4, h256(0x84U))};
    pool.add(transactions);
    BOOST_CHECK_EQUAL(nonce("pending"), "0x3");  // stops at the gap before 4
    setHead(a);
    BOOST_CHECK_EQUAL(nonce("pending"), "0x1");  // nonce 2 is now queued
    BOOST_CHECK_EQUAL(
        call("eth_getBalance", params({address, "latest"}))["result"].asString(), "0x16");
}

BOOST_AUTO_TEST_CASE(LatestCodeRequiresAnExactAddress)
{
    for (auto const* address : {"0xb1", "0x0000000000000000000000000000000000000000b1",
             "0x0x000000000000000000000000000000000000b1"})
    {
        auto const response = call("eth_getCode", params({address, "latest"}));
        BOOST_CHECK_EQUAL(response["error"]["code"].asInt(), -32602);
    }
    auto const response =
        call("eth_getCode", params({"0x00000000000000000000000000000000000000b1", "latest"}));
    BOOST_CHECK_EQUAL(response["result"].asString(), "0x");
}

// REGRESSION: the raw-data endpoints used to resolve the tag/number against the LEDGER's current
// number and then read the block from the ledger. On this lane the ledger stops at the finalized
// tip, so every unfinalized block -- including "latest", the block eth_getBlockByNumber is
// serving -- answered "Block not found". They now go through the canonical plane (CanonicalReads),
// which is what this pins: the same blocks, byte for byte, that the window holds.
BOOST_AUTO_TEST_CASE(RawBlockServesUnfinalizedWindowBlocks)
{
    auto const headTag = toQuantity(tip + 1);
    auto const expected = bcostars::protocol::reassembleWeb3RawTransaction(
        b.tx->extraTransactionBytes(), b.tx->signatureData());

    // latest, the head's number, and the head's hash must all name the same block.
    auto const byLatest = call("debug_getRawBlock", params({"latest"}));
    BOOST_REQUIRE_MESSAGE(!byLatest.isMember("error"), printJson(byLatest));
    auto const byNumber = call("debug_getRawBlock", params({headTag}));
    auto const byHash = call("debug_getRawBlock", params({hashB.hexPrefixed()}));
    BOOST_REQUIRE_MESSAGE(!byNumber.isMember("error"), printJson(byNumber));
    BOOST_REQUIRE_MESSAGE(!byHash.isMember("error"), printJson(byHash));
    BOOST_CHECK_EQUAL(byLatest["result"].asString(), byNumber["result"].asString());
    BOOST_CHECK_EQUAL(byNumber["result"].asString(), byHash["result"].asString());

    // The bytes are a 4-element block whose header hashes to the published block hash and whose
    // single transaction is the signed envelope, i.e. the body reproduces the header commitments.
    auto const raw = fromHexWithPrefix(byNumber["result"].asString());
    protocol::EthBlock decoded;
    auto mutableRaw = raw;
    decoded.rlpDecode(bytesConstRef(mutableRaw.data(), mutableRaw.size()));
    bytes headerRlp;
    codec::rlp::encode(headerRlp, decoded.data().header);
    BOOST_CHECK_EQUAL(bcos::crypto::keccak256Hash(bytesConstRef(headerRlp.data(), headerRlp.size()))
                          .hexPrefixed(),
        hashB.hexPrefixed());
    BOOST_REQUIRE_EQUAL(decoded.data().transactions.size(), 1U);
    BOOST_CHECK(decoded.data().transactions[0] == expected);
    BOOST_REQUIRE(decoded.data().withdrawals.has_value());
    BOOST_CHECK(decoded.data().withdrawals->empty());

    // The per-transaction endpoint resolves the same transaction on the head chain.
    auto const oneTx = call("debug_getRawTransaction", params({txB.hexPrefixed()}));
    BOOST_REQUIRE_MESSAGE(!oneTx.isMember("error"), printJson(oneTx));
    BOOST_CHECK_EQUAL(oneTx["result"].asString(), toHexStringWithPrefix(expected));

    // A sibling on a non-head branch is still readable by hash (op-node's restore walks it),
    // and never by number -- the number always names the head chain's block.
    auto const sibling = call("debug_getRawBlock", params({hashA.hexPrefixed()}));
    BOOST_REQUIRE_MESSAGE(!sibling.isMember("error"), printJson(sibling));
    BOOST_CHECK(sibling["result"].asString() != byNumber["result"].asString());
    BOOST_CHECK_EQUAL(call("debug_getRawBlock", params({headTag}))["result"].asString(),
        byNumber["result"].asString());

    // A height above the head is still not found (the head is the canonical tip, not the
    // backend's finalized tip).
    BOOST_CHECK_EQUAL(
        call("debug_getRawBlock", params({toQuantity(tip + 2)}))["error"]["code"].asInt(), -32602);
}

// REGRESSION (review F3): the tag must be resolved and the block read out of ONE captured head
// view. Resolving through canonicalLatestNumber() and then calling canonicalBlockByNumber() reads
// the head twice and captures a second view, so a head replacement in between answers the wrong
// block (or a spurious miss). The counters pin the shared snapshot directly, and the head is moved
// at capture time so the returned block proves which view was used.
BOOST_AUTO_TEST_CASE(RawBlockLatestComesFromOneCapturedHead)
{
    setHead(a);
    reader->onCaptureHeadView = [&] { setHead(b); };
    auto const headsBefore = reader->headReads;
    auto const capturesBefore = reader->headViewCaptures;

    auto const response = call("debug_getRawBlock", params({"latest"}));
    BOOST_REQUIRE_MESSAGE(!response.isMember("error"), printJson(response));

    // One snapshot served both the tag resolution and the body: no separate head() read.
    BOOST_CHECK_EQUAL(reader->headReads - headsBefore, 0);
    BOOST_CHECK_EQUAL(reader->headViewCaptures - capturesBefore, 1);

    auto const raw = fromHexWithPrefix(response["result"].asString());
    protocol::EthBlock decoded;
    auto mutableRaw = raw;
    decoded.rlpDecode(bytesConstRef(mutableRaw.data(), mutableRaw.size()));
    bytes headerRlp;
    codec::rlp::encode(headerRlp, decoded.data().header);
    BOOST_CHECK_EQUAL(bcos::crypto::keccak256Hash(bytesConstRef(headerRlp.data(), headerRlp.size()))
                          .hexPrefixed(),
        hashA.hexPrefixed());
    // The head really did move, so the assertion above is discriminating.
    BOOST_CHECK_EQUAL(blockByNumber("latest")["hash"].asString(), hashB.hexPrefixed());
}

BOOST_AUTO_TEST_CASE(DefaultNewFilterReadsHashesWithoutDecodingBlocks)
{
    auto const blocksBefore = reader->windowBlockReads;
    auto const hashesBefore = reader->windowHashReads;

    auto const resp = call("eth_newFilter", params({Json::Value(Json::objectValue)}));
    BOOST_REQUIRE(!resp.isMember("error"));
    BOOST_CHECK(!resp["result"].asString().empty());
    BOOST_CHECK_EQUAL(reader->windowBlockReads, blocksBefore);
    BOOST_CHECK_EQUAL(reader->windowHashReads, hashesBefore + 1);
}

BOOST_AUTO_TEST_CASE(EthSnapshotNewFilterBatchesUnfinalizedHashes)
{
    nodeService->setOpCanonicalReader(nullptr);
    nodeService->setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);

    auto const b2 = windowBlock(0xb2, 100, engine::OpCanonicalReader::BlockRef{hashB, tip + 1});
    auto const b3 = windowBlock(0xb3, 100, engine::OpCanonicalReader::BlockRef{b2.hash, tip + 2});
    ObservedLogSnapshot snapshot;
    for (auto const& blk : {b, b2, b3})
    {
        auto rows = ledger::buildPrewriteBlockRows(
            blk.block, nullptr, *m_blockFactory, blk.hash, /*writeNonces=*/false);
        for (auto& [key, entry] : rows.rows)
        {
            task::syncWait(storage2::writeOne(snapshot, std::move(key), std::move(entry)));
        }
    }
    std::vector<std::string> readOneTables;
    std::vector<std::string> readSomeTables;
    snapshot.onPointRead = [&](std::string_view table) { readOneTables.emplace_back(table); };
    snapshot.onBatchRead = [&](std::string_view table) { readSomeTables.emplace_back(table); };
    auto sharedSnapshot =
        storage2::makeOwningAnyStorage<LogSnapshotKey, LogSnapshotValue>(std::move(snapshot));
    nodeService->setEthLogReorgPolicy(2, [sharedSnapshot] { return sharedSnapshot; });

    auto const resp = call("eth_newFilter", params({Json::Value(Json::objectValue)}));
    BOOST_REQUIRE(!resp.isMember("error"));
    BOOST_CHECK_EQUAL(readSomeTables.size(), 1U);
    BOOST_CHECK_EQUAL(readSomeTables[0], std::string(ledger::SYS_NUMBER_2_HASH));
    BOOST_CHECK(std::none_of(readOneTables.begin(), readOneTables.end(),
        [](std::string const& table) { return table == ledger::SYS_NUMBER_2_HASH; }));
}

BOOST_AUTO_TEST_CASE(NewFilterAdmissionHeadroomAndCapProtectActivePollers)
{
    struct TestFilters : rpc::Web3FilterSystem
    {
        using FilterSystem::m_logHistoryBudget;
        using Web3FilterSystem::Web3FilterSystem;
    };
    auto const blockBytes = rpc::LogFilterCursor::Block{}.historyBytes();
    auto const b2 = windowBlock(0xb2, 100, engine::OpCanonicalReader::BlockRef{hashB, tip + 1});
    reader->window[b2.hash] = b2.block;
    reader->headRef = {b2.hash, tip + 2};
    reader->headChain.emplace(tip + 2, b2.hash);

    auto groupManager = std::make_shared<rpc::AirGroupManager>(chainId, groupInfo, nodeService);
    auto filters = std::make_shared<TestFilters>(*ioServicePool->getIOService(), groupManager,
        groupId, /*filterTimeout=*/10'000, /*maxBlockProcessPerReq=*/10, /*maxBlockRange=*/10,
        /*maxFilters=*/4, /*logHistoryBudgetBytes=*/blockBytes * 4,
        /*perFilterHistoryBytes=*/blockBytes * 3);
    auto latestReq = filters->requestFactory()->create();
    Json::Value latestParams(Json::objectValue);
    latestParams["topics"].append(h256(99U).hexPrefixed());
    latestReq->fromJson(latestParams, tip + 2, 0, 0, std::nullopt, std::nullopt, false);

    // First default filter consumes 2 * blockBytes (50% admission limit).
    auto const activeId = u256(task::syncWait(filters->newFilter(latestReq)));
    BOOST_CHECK_EQUAL(filters->m_logHistoryBudget->usedBytes(), blockBytes * 2);

    // Second default filter is rejected at the 50% admission limit without evicting activeId.
    BOOST_CHECK_THROW(task::syncWait(filters->newFilter(latestReq)), rpc::JsonRpcException);

    // Active filter can still poll a new block up to perFilterHistoryBytes (3 * blockBytes).
    auto const b3 = windowBlock(0xb3, 100, engine::OpCanonicalReader::BlockRef{b2.hash, tip + 2});
    reader->window[b3.hash] = b3.block;
    reader->headRef = {b3.hash, tip + 3};
    reader->headChain.emplace(tip + 3, b3.hash);
    auto const polled = task::syncWait(filters->getFilterChanges(activeId));
    BOOST_CHECK(polled.isArray());
    BOOST_CHECK(polled.empty());
    BOOST_CHECK_EQUAL(filters->m_logHistoryBudget->usedBytes(), blockBytes * 3);

    // A 4th unfinalized block pushes activeId past perFilterHistoryBytes and expires it cleanly.
    auto const b4 = windowBlock(0xb4, 100, engine::OpCanonicalReader::BlockRef{b3.hash, tip + 3});
    reader->window[b4.hash] = b4.block;
    reader->headRef = {b4.hash, tip + 4};
    reader->headChain.emplace(tip + 4, b4.hash);
    BOOST_CHECK_THROW(task::syncWait(filters->getFilterChanges(activeId)), rpc::JsonRpcException);
    BOOST_CHECK_EQUAL(filters->m_logHistoryBudget->usedBytes(), 0U);

    // Max active filter count caps total filters and allows new installs after uninstall.
    auto cappedFilters = std::make_shared<TestFilters>(*ioServicePool->getIOService(), groupManager,
        groupId, /*filterTimeout=*/10'000, /*maxBlockProcessPerReq=*/10, /*maxBlockRange=*/10,
        /*maxFilters=*/2);
    auto rangeReq = cappedFilters->requestFactory()->create();
    Json::Value range(Json::objectValue);
    range["fromBlock"] = toQuantity(tip + 1);
    rangeReq->fromJson(range, tip + 4, 0, 0, std::nullopt, std::nullopt, false);
    auto const id1 = u256(task::syncWait(cappedFilters->newFilter(rangeReq)));
    auto const id2 = u256(task::syncWait(cappedFilters->newFilter(rangeReq)));
    BOOST_CHECK_THROW(task::syncWait(cappedFilters->newFilter(rangeReq)), rpc::JsonRpcException);
    BOOST_REQUIRE(task::syncWait(cappedFilters->uninstallFilter(id1)));
    auto const id3 = u256(task::syncWait(cappedFilters->newFilter(rangeReq)));
    BOOST_CHECK(id3 != id2);
}

BOOST_AUTO_TEST_CASE(PartialBlockFailsClosedOnPollAndRangeQueries)
{
    Json::Value filter(Json::objectValue);
    filter["fromBlock"] = toQuantity(tip + 1);
    auto const id = call("eth_newFilter", params({filter}))["result"].asString();
    BOOST_REQUIRE(!id.empty());

    b.block->clearReceipts();
    auto const pollErr = call("eth_getFilterChanges", params({id}));
    BOOST_CHECK(!pollErr.isMember("result"));
    BOOST_CHECK_EQUAL(pollErr["error"]["code"].asInt(), -32603);

    Json::Value range(Json::objectValue);
    range["fromBlock"] = toQuantity(tip + 1);
    range["toBlock"] = toQuantity(tip + 1);
    auto const rangeErr = call("eth_getLogs", params({range}));
    BOOST_CHECK(!rangeErr.isMember("result"));
    BOOST_CHECK_EQUAL(rangeErr["error"]["code"].asInt(), -32603);

    b.block->appendReceipt(b.receipt);
    auto const recovered = call("eth_getFilterChanges", params({id}))["result"];
    BOOST_REQUIRE_EQUAL(recovered.size(), 1U);
    BOOST_CHECK_EQUAL(recovered[0U]["blockHash"].asString(), hashB.hexPrefixed());
    BOOST_CHECK(call("eth_getFilterChanges", params({id}))["result"].empty());
}

BOOST_AUTO_TEST_CASE(BlockHashFilterDoesNotReserveHistoryOrPollOtherBlocks)
{
    struct TestFilters : rpc::Web3FilterSystem
    {
        using FilterSystem::m_logHistoryBudget;
        using Web3FilterSystem::Web3FilterSystem;
    };
    auto groupManager = std::make_shared<rpc::AirGroupManager>(chainId, groupInfo, nodeService);
    auto filters = std::make_shared<TestFilters>(*ioServicePool->getIOService(), groupManager,
        groupId, /*filterTimeout=*/10'000, /*maxBlockProcessPerReq=*/10, /*maxBlockRange=*/10);
    auto req = filters->requestFactory()->create();
    Json::Value filter(Json::objectValue);
    filter["blockHash"] = hashB.hexPrefixed();
    req->fromJson(filter, tip + 1, 0, 0, std::nullopt, std::nullopt, false);
    auto const id = u256(task::syncWait(filters->newFilter(req)));
    BOOST_CHECK_EQUAL(filters->m_logHistoryBudget->usedBytes(), 0U);

    auto const a2 = windowBlock(0xa2, 100, engine::OpCanonicalReader::BlockRef{hashA, tip + 1});
    reader->window[a2.hash] = a2.block;
    reader->headRef = {a2.hash, tip + 2};
    reader->headChain = {{tip + 1, hashA}, {tip + 2, a2.hash}};

    auto const changes = task::syncWait(filters->getFilterChanges(id));
    BOOST_CHECK(changes.isArray());
    BOOST_CHECK(changes.empty());

    auto const logs = task::syncWait(filters->getFilterLogs(id));
    BOOST_REQUIRE_EQUAL(logs.size(), 1U);
    BOOST_CHECK_EQUAL(logs[0U]["blockHash"].asString(), hashB.hexPrefixed());
}

BOOST_AUTO_TEST_CASE(LogFilterHistoryBudgetPreventsUnsignedUnderflow)
{
    rpc::LogFilterHistoryBudget budget(1024, 512);
    BOOST_CHECK(!budget.replace(100, 10));
    BOOST_CHECK_EQUAL(budget.usedBytes(), 0U);

    BOOST_CHECK(budget.replace(0, 10));
    BOOST_CHECK_EQUAL(budget.usedBytes(), 10U);
    budget.release(100);
    BOOST_CHECK_EQUAL(budget.usedBytes(), 0U);

    BOOST_CHECK(budget.replace(0, 10));
    BOOST_CHECK_EQUAL(budget.usedBytes(), 10U);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
