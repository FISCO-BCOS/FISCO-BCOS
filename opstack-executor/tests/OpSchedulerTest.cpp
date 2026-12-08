// FISCO BCOS
// SPDX-License-Identifier: Apache-2.0

// OpSchedulerTest — execute/commit + classifyException + eth_call / callAtBlock for OpScheduler.
// Ported from the combined-branch suite. ReorgUndo codec cases stay with the reorg follow-up.
//
// 1. CommitPersistsSevenLedgerTables: deposit + 1 eip1559, executeBlock + commitBlock; announced
// commitments come from a direct probe (preBlockOpSteps → SchedulerSerialImpl →
// finalizeOpBlockResult).
// 2. ConsensusRejectionClassifiedAsOpConsensusRejected: 0x03 type byte → OpConsensusRejected.
// 3. classifyException: OpConsensusError→OpConsensusRejected / OpStorageError→OpStorageFault /
// other→UnknownError.
#include "../../transaction-scheduler/tests/StorageTreeTestUtils.h"
#include <opstack-executor/OpCommon.h>          // OpConsensusError / OpStorageError
#include <opstack-executor/OpEthBlockSteps.h>   // preBlockOpEthSteps / finalizeOpEthBlockResult
#include <opstack-executor/OpEthCommitments.h>  // OpEthExecuteBlockResult
#include <opstack-executor/OpEthDeposit.h>  // DepositTx / decodeOpDepositEnvelope / OP_DEPOSIT_TX_TYPE
#include <opstack-executor/OpEthExecutor.h>      // OpEthExecutor / OpEthBlockContext
#include <opstack-executor/OpEthL1Attributes.h>  // encodeOpEthDepositEnvelope
#include <opstack-executor/OpForkSpec.h>         // opForkSpecAt / opForkTimestampSec
#include <opstack-executor/OpScheduler.h>
#include <opstack-executor/OpSchedulerSeam.h>

#include <bcos-codec/rlp/RLPEncode.h>
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/interfaces/crypto/CryptoSuite.h>
#include <bcos-framework/engine/Errors.h>
#include <bcos-framework/ledger/EVMAccount.h>       // ethLaneAccountTableName (corrupt-row seeding)
#include <bcos-framework/ledger/FeaturesStorage.h>  // writeToStorage (feature_raw_address seeding)
#include <bcos-framework/ledger/GenesisConfig.h>
#include <bcos-framework/ledger/LedgerConfig.h>
#include <bcos-framework/protocol/Transaction.h>
#include <bcos-framework/storage2/MemoryStorage.h>
#include <bcos-framework/storage2/MultiLayerStorage.h>
#include <bcos-framework/testutils/ScopedNodeAddressTableMode.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-ledger/Ledger.h>         // real bcos::ledger::Ledger for the commit hook
#include <bcos-ledger/LedgerMethods.h>  // getBlockData (probe's parent-root lookup)
#include <bcos-ledger/mpt/HashBuilder.h>
#include <bcos-ledger/mpt/MPTBuilder.h>  // buildAndCollect (①a incremental cross-check)
#include <bcos-ledger/mpt/StateRoots.h>  // computeMptStateDelta (genesis trie)
#include <bcos-storage/CheckpointRocksDBStorage.h>
#include <bcos-storage/KeyPrefixes.h>  // mptNodeStateKey (corrupt-root seeding)
#include <bcos-storage/StateKVResolver.h>
#include <bcos-table/src/LegacyStorageWrapper.h>  // LegacyStorageWrapper<BackendMemStorage>
#include <bcos-tars-protocol/protocol/BlockFactoryImpl.h>
#include <bcos-tars-protocol/protocol/BlockHeaderFactoryImpl.h>
#include <bcos-tars-protocol/protocol/BlockHeaderImpl.h>
#include <bcos-tars-protocol/protocol/TransactionFactoryImpl.h>
#include <bcos-tars-protocol/protocol/TransactionImpl.h>
#include <bcos-tars-protocol/protocol/TransactionReceiptFactoryImpl.h>
#include <bcos-task/Wait.h>
#include <boost/exception/get_error_info.hpp>
#include <boost/filesystem.hpp>
#include <boost/test/unit_test.hpp>
#include <evmc/evmc.hpp>
#include <evmc/hex.hpp>

#include <bcos-utilities/DataConvertUtility.h>
#include <bcos-utilities/Error.h>
#include <opstack-executor/OpAdmissionRollupCost.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <ranges>
#include <string>
#include <system_error>
#include <unordered_map>
#include <vector>

using bcos::executor_v1::StateKey;
using bcos::executor_v1::StateValue;
using evmc::literals::operator""_address;
using evmc::literals::operator""_bytes32;
namespace memory_storage = bcos::storage2::memory_storage;
namespace opeth = bcos::executor_v1::opstack;

namespace
{

constexpr uint64_t kChainId = 0x2105;  // 8453 — the FISCO OP chain id (vector eip1559 chainId)
const bcos::Address kSender{"0x7e5f4552091a69125d5dfcb7b8c2659029395bdf"};  // eip1559 recovered
                                                                            // sender

// Corpus isthmus_transfer_basic.json: block.transactions[1]._op_raw (op-geth-signed eip1559
// envelope).
constexpr const char* kEip1559EnvelopeHex =
    "0x02f874822105808405f5e100847735940082520894b0b0000000000000000000000000000000000001880de"
    "0b6b3a764000080c001a0e37533ddb9f696c0b21788f1b00c78adc4a81b1d811d84e70fad672096fc924ea00ae"
    "693f4d68955a4c01ee8bab26f5be740ee416dd2556822f68b747d5aab7714";

// Minimal CheckpointStorage stub (same as the source-branch fixture: do not cross-include other
// modules' test-private headers).
template <class Key, class Value, bcos::storage2::ReadWriteStorage<Key, Value> Storage>
struct TrivialCheckpointStorage
{
    using CheckpointName = bcos::h256;

    Storage& m_storage;
    explicit TrivialCheckpointStorage(Storage& storage) noexcept : m_storage(storage) {}
    Storage& open() & { return m_storage; }
    [[noreturn]] Storage& open(CheckpointName const& /*unused*/) &
    {
        std::abort();  // this fixture never needs a historical checkpoint.
    }
    void createCheckpoint(Storage& /*unused*/, CheckpointName const& /*unused*/) {}
    void deleteCheckpoint(CheckpointName const& /*unused*/) {}
    [[nodiscard]] std::optional<CheckpointName> latestCheckpointName() const
    {
        return std::nullopt;
    }
    [[nodiscard]] std::optional<CheckpointName> oldestCheckpointName() const
    {
        return std::nullopt;
    }
};

using MutableStorage = memory_storage::MemoryStorage<StateKey, StateValue,
    memory_storage::Attribute(memory_storage::ORDERED | memory_storage::LOGICAL_DELETION)>;
using BackendMemStorage = memory_storage::MemoryStorage<StateKey, StateValue,
    memory_storage::Attribute(memory_storage::ORDERED | memory_storage::CONCURRENT),
    std::hash<StateKey>>;
using CheckpointBackend = TrivialCheckpointStorage<StateKey, StateValue, BackendMemStorage>;
using MLS = bcos::storage2::MultiLayerStorage<MutableStorage, void, CheckpointBackend>;
using ViewType = typename MLS::ViewType;

using RocksCheckpoint = bcos::storage2::rocksdb::CheckpointRocksDBStorage<StateKey, StateValue,
    bcos::storage2::rocksdb::StateKeyResolver, bcos::storage2::rocksdb::StateValueResolver>;
using LruCache = memory_storage::MemoryStorage<StateKey, StateValue,
    memory_storage::CONCURRENT | memory_storage::LRU>;
using RocksMLS = bcos::storage2::MultiLayerStorage<MutableStorage, LruCache, RocksCheckpoint>;

struct FaultyMergeMLS : RocksMLS
{
    using RocksMLS::RocksMLS;
    int failOnMergeCall = 0;
    int mergeCalls = 0;
    std::function<void(int)> onBeforeMerge;
    std::function<void(int)> onAfterMerge;

    bcos::task::Task<void> mergeFinalized(auto&... fromStorage)
    {
        auto const call = ++mergeCalls;
        if (onBeforeMerge)
        {
            onBeforeMerge(call);
        }
        if (failOnMergeCall > 0 && call == failOnMergeCall)
        {
            throw bcos::evm::engine::OpStorageError("injected finalized merge failure");
        }
        co_await RocksMLS::mergeFinalized(fromStorage...);
        if (onAfterMerge)
        {
            onAfterMerge(call);
        }
    }

    bcos::task::Task<RocksMLS::FinalizationReport> finalizeUpTo(
        bcos::crypto::HashType const& target)
    {
        auto const call = ++mergeCalls;
        if (onBeforeMerge)
        {
            onBeforeMerge(call);
        }
        if (failOnMergeCall > 0 && call == failOnMergeCall)
        {
            throw bcos::evm::engine::OpStorageError("injected finalized merge failure");
        }
        auto report = co_await RocksMLS::finalizeUpTo(target);
        if (onAfterMerge)
        {
            onAfterMerge(call);
        }
        co_return report;
    }
};

bcos::crypto::CryptoSuite::Ptr makeCryptoSuite()
{
    return std::make_shared<bcos::crypto::CryptoSuite>(
        std::make_shared<bcos::crypto::Keccak256>(), nullptr, nullptr);
}

bcos::protocol::BlockFactory::Ptr makeBlockFactory()
{
    auto cryptoSuite = makeCryptoSuite();
    auto blockHeaderFactory =
        std::make_shared<bcostars::protocol::BlockHeaderFactoryImpl>(cryptoSuite);
    auto transactionFactory =
        std::make_shared<bcostars::protocol::TransactionFactoryImpl>(cryptoSuite);
    auto receiptFactory =
        std::make_shared<bcostars::protocol::TransactionReceiptFactoryImpl>(cryptoSuite);
    return std::make_shared<bcostars::protocol::BlockFactoryImpl>(
        cryptoSuite, blockHeaderFactory, transactionFactory, receiptFactory);
}

bcos::protocol::TransactionReceiptFactory::Ptr makeReceiptFactory()
{
    return std::make_shared<bcostars::protocol::TransactionReceiptFactoryImpl>(makeCryptoSuite());
}

/// L1 attributes deposit (the isthmus_transfer_basic corpus deposit shape): to==OP_L1_BLOCK &&
/// from==OP_DEPOSITOR satisfies isOpEthL1AttributesTx. data is empty — under Isthmus (pre-Jovian)
/// preBlockOpEthSteps skips the Jovian DA-footprint shape checks; isOpEthL1AttributesTx is
/// content-only and never validates calldata (precedent: the empty-data deposit in
/// OpBlockInjectorTest passes likewise).
opeth::DepositTx makeDeposit()
{
    opeth::DepositTx dep;
    dep.sourceHash = 0x6ab967dfdd3aa359031bef6965cca32ed9a21ea969f7aeee2e58817142a645d7_bytes32;
    dep.from = 0xdeaddeaddeaddeaddeaddeaddeaddeaddead0001_address;
    dep.to = 0x4200000000000000000000000000000000000015_address;
    dep.mint = std::nullopt;
    dep.value = bcos::u256{0};
    dep.gasLimit = 0xf4240;  // 1000000 (corpus gas: "0xf4240")
    dep.isSystemTx = false;
    dep.data = {};
    return dep;
}

bcos::bytes depositEnvWithSource(evmc::bytes32 source)
{
    auto dep = makeDeposit();
    dep.sourceHash = source;
    return opeth::encodeOpEthDepositEnvelope(dep);
}

/// OP header from the corpus environment (isthmus_transfer_basic env). timestamp is stored in
/// milliseconds (FISCO convention; /1000 gives OP seconds). Commitment fields (stateRoot/txsRoot/
/// receiptsRoot/gasUsed/withdrawalsRoot/logsBloom/requestsHash) are back-filled by the caller from
/// the direct execution probe (runExecutionProbe) result — the announced header carries the true
/// commitments, so the six-field comparison verifies.
std::shared_ptr<bcostars::protocol::BlockHeaderImpl> makeHeader()
{
    auto h = std::make_shared<bcostars::protocol::BlockHeaderImpl>();
    h->setNumber(1);
    h->setTimestamp(0x3f2 * 1000);  // 0x3f2 = 1010 s (OP seconds) → 1_010_000 ms
    h->setParentInfo(bcos::protocol::ParentInfo{.blockNumber = 0,
        .blockHash =
            bcos::h256{"0x45daac1c62119a8624509cd80f0b2543f6c78fd21457213af891d8a6d8b14f74"}});
    h->setCoinbase(bcos::Address{"0x4200000000000000000000000000000000000011"});
    h->setStateRoot(bcos::h256{});
    h->setTxsRoot(bcos::h256{});
    h->setReceiptsRoot(bcos::h256{});
    h->setGasLimit(bcos::u256(0x989680));  // 10000000 (corpus currentGasLimit)
    h->setGasUsed(bcos::u256(0));
    h->setExtraData(bcos::bytes{});
    h->setPrevRandao(bcos::h256{});
    h->setBaseFee(bcos::u256(0x3a699d00));  // 981000000 (corpus currentBaseFee)
    h->setWithdrawalsRoot(bcos::h256{});
    // Seam requires blobGasUsed (Cancun+). Pre-Jovian seal omits it; announce 0.
    h->setBlobGasUsed(bcos::u256(0));
    h->setExcessBlobGas(bcos::u256(0));
    h->setParentBeaconBlockRoot(
        bcos::h256{"0x0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b0b"});
    h->setRequestsHash(bcos::h256{});
    return h;
}

/// Back-fill the announced header's commitment fields from the execution probe result
/// (finishExecute writes the same batch of fields, so verify compares equal).
void fillAnnouncedHeader(
    bcos::protocol::BlockHeader::Ptr const& header, opeth::OpEthExecuteBlockResult const& result)
{
    header->setStateRoot(result.stateRoot);
    header->setTxsRoot(result.txRoot);
    header->setReceiptsRoot(result.seal.receiptsRoot);
    header->setGasUsed(bcos::u256(result.gasUsed));
    header->setLogsBloom(
        bcos::bytesConstRef(result.seal.logsBloom.data(), result.seal.logsBloom.size()));
    if (result.seal.withdrawalsRoot.has_value())
        header->setWithdrawalsRoot(*result.seal.withdrawalsRoot);
    if (result.seal.requestsHash.has_value())
        header->setRequestsHash(*result.seal.requestsHash);
    if (result.seal.blobGasUsed.has_value())
        header->setBlobGasUsed(bcos::u256(*result.seal.blobGasUsed));
}

/// extraTransactionBytes = full envelope (the only bytes executeTransaction /
/// depositFromTransaction read). Hash is the keccak of those bytes. Engine's opEnvelopeToTars is
///
bcos::protocol::Transaction::Ptr buildFiscoTx(
    bcos::bytes const& env, bcos::crypto::Hash::Ptr const& hashImpl)
{
    auto const txHash = hashImpl->hash(env);
    bcostars::Transaction tars;
    tars.type = static_cast<tars::Char>(bcos::protocol::TransactionType::Web3Transaction);
    tars.extraTransactionHash.assign(txHash.begin(), txHash.end());
    tars.extraTransactionBytes.assign(env.begin(), env.end());
    if (!env.empty() && env[0] == opeth::OP_DEPOSIT_TX_TYPE)
    {
        tars.web3TypedTxKind = static_cast<tars::Char>(0x7e);
    }
    else if (!env.empty())
    {
        // Corpus eip1559 (kEip1559EnvelopeHex): mirror fields must match the signed envelope
        // or envelopeExecutionFieldsMismatch rejects the block.
        tars.web3TypedTxKind = static_cast<tars::Char>(env[0]);
        tars.data.nonce = "0x0";
        tars.data.gasLimit = 0x5208;  // 21000
        tars.data.to = "0xb0b0000000000000000000000000000000000001";
        tars.data.value = "0x0de0b6b3a7640000";
        tars.data.chainID = "8453";
        tars.data.maxFeePerGas = "0x77359400";
        tars.data.maxPriorityFeePerGas = "0x05f5e100";
    }
    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>(
        [tars = std::move(tars)]() mutable { return &tars; });
    if (!env.empty() && env[0] == opeth::OP_DEPOSIT_TX_TYPE)
    {
        auto const dep =
            opeth::decodeOpDepositEnvelope(bcos::bytesConstRef{env.data(), env.size()});
        tx->forceSender(bcos::bytes(dep.from.bytes, dep.from.bytes + sizeof(dep.from.bytes)));
    }
    else
    {
        tx->forceSender(kSender.asBytes());
    }
    return tx;
}

/// A one-byte 0x03 envelope — the execute hook's type-byte classification deterministically throws
/// OpConsensusError ("unsupported tx type byte", OpScheduler.h). Used to reliably drive the execute
/// hook into the consensus-rejected classification (independent of RTTI-boundary runtime behavior).
bcos::protocol::Transaction::Ptr buildUnsupportedTypeTx()
{
    bcostars::Transaction tars;
    tars.extraTransactionBytes.push_back(0x03);
    // hash() must be populated; an empty hash throws before the type gate.
    bcos::bytes hashBytes(32, 0x03);
    tars.extraTransactionHash.assign(hashBytes.begin(), hashBytes.end());
    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>(
        [tars = std::move(tars)]() mutable { return &tars; });
    return tx;
}

/// Seed the eip1559 sender account into the MLS backend (StorageStateView::exists() needs a
/// non-zero codeHash — create() + setCode(empty); a bare setBalance would be deemed non-existent).
void seedSender(MLS& mls, bcos::Address const& addr, bcos::crypto::Hash::Ptr const& hashImpl)
{
    auto view = mls.finalizedView();
    view.newMutable();
    bcos::ledger::account::EVMAccount account(
        view, addr, bcos::ledger::account::AddressTableMode::Hex);
    bcos::task::syncWait(account.create());
    bcos::task::syncWait(account.setCode({}, {}, hashImpl->emptyHash()));
    bcos::task::syncWait(account.setNonce("0"));
    bcos::task::syncWait(account.setBalance(bcos::u256(1) << 200));
    bcos::test::finalizeTreeLayer(mls, view);
}

/// Seed the SYS_TABLES meta-rows for the ledger SYS tables (each uses the SYS_VALUE field,
/// Ledger.cpp buildGenesisBlock). A real bcos::ledger::Ledger's prewriteBlock ends with
/// asyncGetTotalTransactionCount, which opens SYS_CURRENT_STATE through the Ledger's OWN
/// m_stateStorage (here: a LegacyStorageWrapper over the MLS backend, distinct from the
/// commit-hook MutableStorage that prewriteBlockToBuffer writes through). Without the SYS_TABLES
/// row the open fails (Table does not exist) and the whole prewriteBlock errors out.
void seedSysTables(auto& mls)
{
    auto view = mls.finalizedView();
    view.newMutable();
    constexpr std::string_view sysTables[] = {bcos::ledger::SYS_CURRENT_STATE,
        bcos::ledger::SYS_HASH_2_TX, bcos::ledger::SYS_HASH_2_NUMBER,
        bcos::ledger::SYS_NUMBER_2_HASH, bcos::ledger::SYS_NUMBER_2_BLOCK_HEADER,
        bcos::ledger::SYS_NUMBER_2_TXS, bcos::ledger::SYS_HASH_2_RECEIPT,
        bcos::ledger::SYS_BLOCK_NUMBER_2_NONCES};
    for (auto const& table : sysTables)
    {
        bcos::storage::Entry e;
        e.set(std::string(bcos::ledger::SYS_VALUE));
        bcos::task::syncWait(bcos::storage2::writeOne(
            view, StateKey{bcos::ledger::SYS_TABLES, std::string(table)}, std::move(e)));
    }
    bcos::test::finalizeTreeLayer(mls, view);
}

struct Fixture
{
    BackendMemStorage backendStorage{1};
    CheckpointBackend checkpointBackend{backendStorage};
    MLS multiLayerStorage{checkpointBackend};
    bcos::protocol::TransactionReceiptFactory::Ptr receiptFactory{makeReceiptFactory()};
    bcos::crypto::Hash::Ptr hashImpl{makeCryptoSuite()->hashImpl()};
    bcos::protocol::BlockFactory::Ptr blockFactory{makeBlockFactory()};
    // Default schedule: both forks unscheduled (UINT64_MAX), so every block in this fixture
    // resolves to the Isthmus baseline regardless of its timestamp.
    bcos::ledger::OpForkSchedule forkSchedule{};
    // A real Ledger wired into the scheduler's m_ledger (the commit hook now calls
    // prewriteBlockToBuffer). prewriteBlockToBuffer writes through the commit hook's MutableStorage
    // (wrapped into a fresh LegacyStorageWrapper by prewriteBlock), so the Ledger's own
    // m_stateStorage is only read by asyncGetTotalTransactionCount (SYS_CURRENT_STATE) — the
    // seedSysTables call below makes that open succeed. LegacyStorageWrapper holds a reference;
    // backendStorage is declared first and outlives it.
    std::shared_ptr<bcos::storage::LegacyStorageWrapper<BackendMemStorage>> legacyLedgerStorage;
    std::shared_ptr<bcos::ledger::Ledger> ledger;
    bcos::IOServicePool::Ptr ioServicePool{std::make_shared<bcos::IOServicePool>(1)};
    std::shared_ptr<bcos::executor_v1::opstack::OpScheduler<MLS>> scheduler;
    /// Announced hash of the last block driven at each height (linkParent / finalizeBlock).
    std::map<bcos::protocol::BlockNumber, bcos::h256> announcedHashAt;

    /// @p schedule lets a case cross an OP fork inside this fixture; the default leaves both
    /// forks unscheduled, which is what every pre-existing case relies on.
    explicit Fixture(bcos::ledger::OpForkSchedule schedule = {},
        int64_t unfinalizedWindow = bcos::engine::c_defaultUnfinalizedWindow)
      : forkSchedule(schedule),
        legacyLedgerStorage(
            std::make_shared<bcos::storage::LegacyStorageWrapper<BackendMemStorage>>(
                backendStorage)),
        ledger(std::make_shared<bcos::ledger::Ledger>(blockFactory, legacyLedgerStorage, 1000)),
        scheduler(std::make_shared<bcos::executor_v1::opstack::OpScheduler<MLS>>(receiptFactory,
            hashImpl, kChainId, forkSchedule, blockFactory, multiLayerStorage, ledger,
            ioServicePool, unfinalizedWindow))
    {
        seedSender(multiLayerStorage, kSender, hashImpl);
        seedSysTables(multiLayerStorage);
    }
};

// ── call/getCode case migration (verbatim from the deleted OpBlockSchedulerTest) ──
// Once OpScheduler absorbed OpBlockScheduler's call/getCode pure-virtual implementations, the
// original OpBlockSchedulerTest RPC-face cases (StatusAndResetNoOp / GetCodeEmpty /
// CallInvalidReturnsError / CallHappyPathInjectsRealBaseFee) moved into this suite, with the driven
// object changed to OpScheduler (f.scheduler).
const bcos::Address kCallSender{"0x1000000000000000000000000000000000000000"};

/// A genesis header carrying every field coCallLatest's buildOpBlockInfo/toBlockInfo reads
/// (baseFee=1e9 is the target value of CallHappyPath's injection assertion). @p stateRoot:
/// the scenario-B genesis trie root when historical calls must resolve block 0 (zero
/// otherwise — the pre-historical-test behaviour).
std::shared_ptr<bcostars::protocol::BlockHeaderImpl> makeCallGenesisHeader(
    bcos::h256 stateRoot = bcos::h256{})
{
    auto h = std::make_shared<bcostars::protocol::BlockHeaderImpl>();
    h->setNumber(0);
    h->setTimestamp(1000000);
    h->setParentInfo(bcos::protocol::ParentInfo{.blockNumber = 0, .blockHash = bcos::h256{}});
    h->setCoinbase(bcos::Address{});
    h->setStateRoot(stateRoot);
    h->setTxsRoot(bcos::h256{});
    h->setReceiptsRoot(bcos::h256{});
    h->setGasLimit(bcos::u256(30000000));
    h->setGasUsed(bcos::u256(0));
    h->setExtraData(bcos::bytes{});
    h->setPrevRandao(bcos::h256{});
    h->setBaseFee(bcos::u256(1000000000));
    h->setWithdrawalsRoot(bcos::h256{});
    h->setBlobGasUsed(bcos::u256(0));
    h->setExcessBlobGas(bcos::u256(0));
    h->setParentBeaconBlockRoot(bcos::h256{});
    h->setRequestsHash(bcos::h256{});
    return h;
}

/// Seed the minimal OP ledger the RPC call()/read paths need: current head (SYS_CURRENT_STATE)
/// and the block-0 header (getBlockData(HEADER) reads SYS_NUMBER_2_BLOCK_HEADER by number).
void seedCallGenesis(auto& mls, bcos::protocol::BlockHeader::Ptr const& genesisHeader)
{
    auto view = mls.finalizedView();
    view.newMutable();
    {
        bcos::storage::Entry e;
        e.set(boost::lexical_cast<std::string>(genesisHeader->number()));
        bcos::task::syncWait(bcos::storage2::writeOne(view,
            StateKey{bcos::ledger::SYS_CURRENT_STATE, bcos::ledger::SYS_KEY_CURRENT_NUMBER},
            std::move(e)));
    }
    {
        bcos::bytes buf;
        genesisHeader->encode(buf);
        bcos::storage::Entry e;
        e.set(std::move(buf));
        bcos::task::syncWait(bcos::storage2::writeOne(view,
            StateKey{bcos::ledger::SYS_NUMBER_2_BLOCK_HEADER,
                boost::lexical_cast<std::string>(genesisHeader->number())},
            std::move(e)));
    }
    bcos::test::finalizeTreeLayer(mls, view);
}

/// EIP-1559 call fixture. Avoids compiling Web3Transaction.cpp (#5496 RLP bind is out of this
/// slice). toEvmoneTransaction reads these knobs; forceSender sets the funded account.
class FakeCallTx : public bcos::protocol::Transaction
{
public:
    uint8_t m_kind = 2;
    bcos::bytes m_input;
    int64_t m_gasLimit = 5000000;
    std::optional<bcos::u256> m_gasPrice;
    std::optional<bcos::u256> m_maxFeePerGas;
    std::optional<bcos::u256> m_maxPriorityFeePerGas;
    std::optional<bcos::u256> m_maxFeePerBlobGas;
    std::string m_sender;
    std::string m_to;
    bcos::u256 m_value = 0;
    std::string m_chainId = "5";
    std::string m_nonce = "0x0";
    bcos::bytes m_extraBytes;
    bcos::protocol::Web3AccessList m_accessList;
    bcos::protocol::VersionedHashes m_blobHashes;
    bcos::protocol::AuthorizationList m_authList;

    uint8_t web3TypedTxKind() const override { return m_kind; }
    bcos::bytesConstRef input() const override
    {
        return bcos::bytesConstRef{m_input.data(), m_input.size()};
    }
    int64_t gasLimit() const override { return m_gasLimit; }
    std::optional<bcos::u256> gasPrice() const override { return m_gasPrice; }
    std::optional<bcos::u256> maxFeePerGas() const override { return m_maxFeePerGas; }
    std::optional<bcos::u256> maxPriorityFeePerGas() const override
    {
        return m_maxPriorityFeePerGas;
    }
    std::optional<bcos::u256> maxFeePerBlobGas() const override { return m_maxFeePerBlobGas; }
    std::string_view sender() const override { return m_sender; }
    std::string_view to() const override { return m_to; }
    bcos::u256 value() const override { return m_value; }
    std::string_view chainId() const override { return m_chainId; }
    std::string_view nonce() const override { return m_nonce; }
    bcos::bytesConstRef extraTransactionBytes() const override
    {
        return bcos::bytesConstRef{m_extraBytes.data(), m_extraBytes.size()};
    }
    bcos::protocol::Web3AccessList web3AccessList() const override { return m_accessList; }
    bcos::protocol::AuthorizationList authorizationList() const override { return m_authList; }
    bcos::protocol::VersionedHashes blobVersionedHashes() const override { return m_blobHashes; }

    void decode(bcos::bytesConstRef) override {}
    void encode(bcos::bytes&) const override {}
    bcos::crypto::HashType hash() const override { return {}; }
    int32_t version() const override { return 0; }
    std::string_view groupId() const override { return {}; }
    int64_t blockLimit() const override { return 0; }
    void setNonce(std::string) override {}
    std::string_view abi() const override { return {}; }
    bcos::bytesConstRef extension() const override { return {}; }
    std::string_view extraData() const override { return {}; }
    int64_t importTime() const override { return 0; }
    void setImportTime(int64_t) override {}
    uint8_t type() const override { return 1; }
    void forceSender(const bcos::bytes& sender) override
    {
        m_sender.assign(sender.begin(), sender.end());
    }
    void clearSenderAndHash() override {}
    void calculateHash(const bcos::crypto::Hash&) override {}
    bcos::bytesConstRef signatureData() const override { return {}; }
    int32_t attribute() const override { return 0; }
    void setAttribute(int32_t) override {}
};

bcos::protocol::Transaction::Ptr buildWeb3Tx(bcos::u256 maxFeePerGas,
    bcos::u256 maxPriorityFeePerGas,
    bcos::Address const& to = bcos::Address("0x811a752c8cd697e3cb27279c330ed1ada745a8d7"),
    bcos::Address const& sender = kCallSender, bool withEnvelope = true)
{
    auto tx = std::make_shared<FakeCallTx>();
    tx->m_maxFeePerGas = maxFeePerGas;
    tx->m_maxPriorityFeePerGas = maxPriorityFeePerGas;
    auto toHex = to.hex();
    if (toHex.rfind("0x", 0) != 0)
    {
        toHex = "0x" + toHex;
    }
    tx->m_to = std::move(toHex);
    tx->forceSender(sender.asBytes());
    // opValidate rejects an empty signed envelope (errc::invalid_argument). A 1-byte stub is
    // enough for L1-cost input; eth_call does not bind envelope fields.
    if (withEnvelope)
    {
        tx->m_extraBytes = {0x02};
    }
    return tx;
}

/// Minimal big-endian form (leading zero bytes trimmed) — the MPT storage-leaf value
/// transform (StorageValueCodec's rule: genesis build, MPTBuilder and proofs share it).
bcos::bytes trimmedBigEndian(bcos::bytesConstRef value)
{
    auto const* first =
        std::find_if(value.begin(), value.end(), [](bcos::byte b) { return b != 0; });
    return bcos::bytes(first, value.end());
}

/// Test-local storage-trie builder (single-contract sub-tries), used to NAME the storage
/// sub-trie root row a corrupt-trie case withholds. Encoding matches the MPT builder's leaf
/// shape (keccak(slot) → rlp(trimmedBigEndian(value))).
bcos::ledger::mpt::TrieBuildResult collectAccountStorageTrie(
    const std::map<evmc::bytes32, evmc::bytes32>& storage)
{
    std::map<bcos::h256, bcos::bytes> entries;
    for (auto const& [key, value] : storage)
    {
        if (evmc::is_zero(value))
            continue;
        bcos::bytes leaf;
        bcos::codec::rlp::encode(
            leaf, trimmedBigEndian(bcos::bytesConstRef{value.bytes, sizeof(value.bytes)}));
        entries[bcos::crypto::keccak256Hash(bcos::bytesConstRef{key.bytes, sizeof(key.bytes)})] =
            std::move(leaf);
    }
    return bcos::ledger::mpt::computeTrieRoot(entries);
}

/// Fund an EOA so opValidate passes (same create()+setCode(empty) existence pattern as seedSender).
void fundCallAccount(MLS& mls, bcos::Address const& addr, bcos::crypto::Hash::Ptr const& hashImpl,
    bcos::u256 const& balance)
{
    auto view = mls.finalizedView();
    view.newMutable();
    bcos::ledger::account::EVMAccount account(
        view, addr, bcos::ledger::account::AddressTableMode::Hex);
    bcos::task::syncWait(account.create());
    bcos::task::syncWait(account.setCode({}, {}, hashImpl->emptyHash()));
    bcos::task::syncWait(account.setNonce("0"));
    bcos::task::syncWait(account.setBalance(balance));
    bcos::test::finalizeTreeLayer(mls, view);
}

/// Direct execution probe (replaces the retired runOpBlockInjection, Task 5): assemble deposits +
/// block-order transactions + OpEthExecutor, then drive the SAME shared stages
/// OpScheduler::execute runs — preBlockOpEthSteps → SchedulerSerialImpl(serial=true) →
/// finalizeOpEthBlockResult — returning the OpEthExecuteBlockResult. The announced header is
/// back-filled from this probe's commitments so the full executeBlock's six-way verify passes
/// (equal by construction). preBlockOpEthSteps throws on block-level faults — the caller wraps
/// the probe accordingly.
///
/// The stateRoot mirrors production's rule (OpScheduler.h): for block numbers > 0 the root is
/// the INCREMENTAL buildAndCollect over the probe view's delta with the parent header's
/// stateRoot (read from the ledger rows through the view) — the genesis trie must be seeded
/// (computeAndPersistGenesisTrie + seedCallGenesis) before probing block 1. Pass
/// incrementalRoot=false for scenarios whose parent trie deliberately does not resolve
/// (missing-node fault-injection) or whose root value is never consumed: the root then comes
/// from finalize's full rebuild over the probe view alone.
opeth::OpEthExecuteBlockResult runExecutionProbe(Fixture& f, ViewType& view,
    bcos::protocol::BlockHeader const& header, std::vector<bcos::bytes> const& rawTxBytes,
    bool incrementalRoot = true)
{
    const auto& spec =
        opeth::opForkSpecAt(f.forkSchedule, opeth::opForkTimestampSec(header.timestamp()));
    // Build block-order transactions first (mirroring buildOpBlock: opEnvelopeToTars + full
    // envelope overwrite).
    std::vector<bcos::protocol::Transaction::ConstPtr> transactions;
    transactions.reserve(rawTxBytes.size());
    for (auto const& raw : rawTxBytes)
    {
        transactions.push_back(buildFiscoTx(raw, f.hashImpl));
    }
    // Deposits decoded from the envelopes (mirroring the execute hook).
    std::vector<opeth::DepositTx> deposits;
    deposits.reserve(rawTxBytes.size());
    for (std::size_t i = 0; i < rawTxBytes.size(); ++i)
        if (rawTxBytes[i][0] == opeth::OP_DEPOSIT_TX_TYPE)
            deposits.push_back(opeth::decodeOpDepositEnvelope(
                bcos::bytesConstRef{rawTxBytes[i].data(), rawTxBytes[i].size()}));
    bcos::ledger::LedgerConfig execLedgerConfig;
    execLedgerConfig.setEVMCRevision(spec.rev);
    auto sharedError = std::make_shared<opeth::OpStorageErrorSlot>();
    opeth::OpEthExecutor executor{f.receiptFactory, spec, sharedError};

    std::optional<std::string> hashErr;
    std::optional<uint16_t> daFootprintGasScalar;
    std::optional<opeth::OpRecentBlockHashes<ViewType>> hashes;
    evmc::VM vm{evmc_create_evmone()};
    bcos::task::syncWait(opeth::preBlockOpEthSteps(view, header, spec, rawTxBytes, deposits, vm,
        sharedError, hashes, hashErr, daFootprintGasScalar));
    opeth::OpEthBlockContext ctx{.fee = {},
        .blockGasLeft = static_cast<int64_t>(header.gasLimit()),
        .blockHashLookup = opeth::opEthBlockHashLookup(*hashes),
        .chainId = kChainId,
        .daFootprintGasScalar = daFootprintGasScalar};
    bcos::scheduler_v1::SchedulerSerialImpl serialScheduler(
        f.ioServicePool, /*chunkSize=*/1, /*serial=*/true);
    auto transactionsRefs =
        transactions |
        std::ranges::views::transform([](bcos::protocol::Transaction::ConstPtr const& ptr)
                                          -> bcos::protocol::Transaction const& { return *ptr; });
    auto receipts = bcos::task::syncWait(serialScheduler.executeBlock(
        view, executor, header, transactionsRefs, execLedgerConfig, ctx));
    auto result =
        bcos::task::syncWait(opeth::finalizeOpEthBlockResult(view, header, execLedgerConfig, spec,
            sharedError, std::move(receipts), rawTxBytes, ctx.cumulativeGasUsed, hashErr,
            /*skipStateRootBuild=*/incrementalRoot && header.number() > 0));
    if (incrementalRoot && header.number() > 0)
    {
        // Production's incremental root: parent header's stateRoot (from the ledger rows) +
        // buildAndCollect over the probe view's delta. The flushed node rows die with the
        // probe view (never merged) — the canonical executeBlock redoes the build.
        bcos::scheduler_v1::ViewNodeStorage<ViewType> nodeStorage(view);
        auto parentBlock = bcos::task::syncWait(bcos::ledger::getBlockData(
            view, header.number() - 1, bcos::ledger::HEADER, *f.blockFactory));
        auto const parentRoot = parentBlock->blockHeader()->stateRoot();
        auto delta = bcos::task::syncWait(bcos::ledger::mpt::buildAndCollect(nodeStorage,
            parentRoot, view, /*l2Mode=*/true, bcos::ledger::account::nodeAddressTableMode()));
        result.stateRoot = delta.stateRoot;
    }
    return result;
}

// ── Historical eth_call helpers (③ MVP + ①b node persistence) ─────────────────────────

/// A makeHeader variant with the number and baseFee parameterized (block height and its fee
/// context are the two per-height observables the historical-call tests assert on).
std::shared_ptr<bcostars::protocol::BlockHeaderImpl> makeHeaderAt(
    bcos::protocol::BlockNumber number, bcos::u256 baseFee)
{
    auto h = makeHeader();
    h->setNumber(number);
    h->setTimestamp((0x3f2 + number) * 1000);
    h->setParentInfo(
        bcos::protocol::ParentInfo{.blockNumber = number - 1, .blockHash = bcos::h256{}});
    h->setBaseFee(baseFee);
    return h;
}

/// Copy every flat row visible through @p from into @p to's top mutable layer. The
/// incremental MPT build scans the top mutable layer ONLY (buildAndCollect), so a
/// backend-merged seed is invisible to it — this re-materializes the committed state as the
/// genesis build's delta.
template <class From, class To>
bcos::task::Task<void> copyFlatRows(From& from, To& to)
{
    auto it = co_await bcos::storage2::range(from);
    while (auto kv = co_await it.next())
    {
        auto const& [k, v] = *kv;
        if (auto const* entry = std::get_if<bcos::storage::Entry>(std::addressof(v)))
            co_await bcos::storage2::writeOne(to, k, *entry);
    }
}

/// Build the scenario-B genesis trie over the seeded accounts via the production MPT builder
/// (computeMptStateDelta, parent = the empty root) and return the delta (root + newNodes).
/// The build view is discarded — the caller decides which of the nodes to persist, so the
/// corrupt-trie fault-injection cases can withhold rows.
bcos::ledger::mpt::MPTDeltaLayer buildGenesisTrieDelta(MLS& mls)
{
    auto readView = mls.finalizedView();  // read-through to the committed backend (never merged)
    auto view = mls.finalizedView();
    view.newMutable();
    bcos::task::syncWait(copyFlatRows(readView, view));
    bcos::ledger::LedgerConfig ledgerConfig;
    ledgerConfig.setExecutorVersion(bcos::ledger::OPSTACK_EXECUTOR_VERSION);
    return bcos::task::syncWait(bcos::ledger::mpt::computeMptStateDelta(
        view, bcos::ledger::mpt::emptyRootHash(), ledgerConfig));
}

/// Compute the scenario-B genesis state trie over the seeded accounts and persist every node
/// as "/mpt/" rows — the test-local mirror of Ledger::buildGenesisBlock's Ethereum-lane
/// (executor_version >= 2) genesis import. Returns the root to stamp on the genesis header.
bcos::h256 computeAndPersistGenesisTrie(MLS& mls)
{
    auto delta = buildGenesisTrieDelta(mls);
    auto view = mls.finalizedView();
    view.newMutable();
    bcos::scheduler_v1::ViewNodeStorage<ViewType> nodeStorage(view);
    bcos::task::syncWait(bcos::ledger::mpt::flushTrieNodes(nodeStorage, delta.newNodes));
    bcos::test::finalizeTreeLayer(mls, view);
    return delta.stateRoot;
}

/// Seed a contract account holding real bytecode and one storage slot (same create()+
/// setCode existence pattern as seedSender; setStorage writes the raw 32-byte slot row the
/// full-rebuild trie enumerates). The bytecode is a read-or-set getter:
/// empty calldata → return slot 0;
/// 32-byte calldata → SSTORE it to slot 0, then return slot 0.
/// An eth_call (empty calldata) returns the stored value at whatever state the call ran
/// against, and a deposit carrying a 32-byte data word flips the slot INSIDE a block —
/// ①a requires every state change to flow through a block delta (no out-of-band writes).
void seedContractWithSlot(MLS& mls, bcos::Address const& addr, bcos::h256 const& slotValue,
    bcos::crypto::Hash::Ptr const& hashImpl)
{
    auto view = mls.finalizedView();
    view.newMutable();
    bcos::ledger::account::EVMAccount account(
        view, addr, bcos::ledger::account::AddressTableMode::Hex);
    bcos::task::syncWait(account.create());
    // CALLDATASIZE; PUSH1 0x0f; JUMPI; (calldata? → setter at 0x0f)
    // PUSH1 0; SLOAD; PUSH1 0; MSTORE; PUSH1 32; PUSH1 0; RETURN;
    // JUMPDEST; PUSH1 0; CALLDATALOAD; PUSH1 0; SSTORE;
    // PUSH1 0; SLOAD; PUSH1 0; MSTORE; PUSH1 32; PUSH1 0; RETURN
    const bcos::bytes code{0x36, 0x60, 0x0f, 0x57, 0x60, 0x00, 0x54, 0x60, 0x00, 0x52, 0x60, 0x20,
        0x60, 0x00, 0xf3, 0x5b, 0x60, 0x00, 0x35, 0x60, 0x00, 0x55, 0x60, 0x00, 0x54, 0x60, 0x00,
        0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
    bcos::task::syncWait(account.setCode(code, {}, hashImpl->hash(code)));
    bcos::task::syncWait(account.setNonce("0"));
    bcos::task::syncWait(account.setBalance(bcos::u256(0)));
    evmc_bytes32 slot{};  // slot 0
    evmc_bytes32 value{};
    std::memcpy(value.bytes, slotValue.data(), sizeof(value.bytes));
    bcos::task::syncWait(account.setStorage(slot, value));
    bcos::test::finalizeTreeLayer(mls, view);
}

/// A deposit (0x7E — no signature needed) that CALLS the read-or-set contract with a 32-byte
/// data word, flipping slot 0 INSIDE the block that carries it. Replaces the retired
/// out-of-band overwriteSlot: with ①a incremental MPT, a flat write outside any block delta
/// never reaches the trie and breaks the next block's six-way stateRoot comparison.
bcos::bytes makeSetterDepositEnvelope(bcos::Address const& contract, bcos::h256 const& value)
{
    auto dep = makeDeposit();
    dep.sourceHash = 0x7c5f2f1a9b4e4d3c2b1a0987654321fedcba9876543210abcdef0123456789_bytes32;
    evmc::address to{};
    std::memcpy(to.bytes, contract.data(), sizeof(to.bytes));
    dep.to = to;
    dep.data = bcos::bytes(value.data(), value.data() + bcos::h256::SIZE);
    return opeth::encodeOpEthDepositEnvelope(dep);
}

/// Unfinalized-window glue for the header builders. makeHeaderAt leaves parentHash zero, but
/// the scheduler resolves a block's parent BY HASH (a window entry or the finalized tip), so
/// a zero parent is linked to the last block driven at height-1 BEFORE the header is hashed.
void linkParent(Fixture& f, bcos::protocol::BlockHeader& header)
{
    if (header.number() > 0 && header.parentInfo().blockHash == bcos::h256{})
    {
        if (auto it = f.announcedHashAt.find(header.number() - 1); it != f.announcedHashAt.end())
        {
            header.setParentInfo(bcos::protocol::ParentInfo{
                .blockNumber = header.number() - 1, .blockHash = it->second});
        }
    }
}

/// Remember the announced hash the scheduler keys the block on (after fillAnnouncedHeader:
/// the commitments are part of the hash).
void rememberAnnounced(Fixture& f, bcos::protocol::BlockHeader const& header)
{
    f.announcedHashAt[header.number()] = bcos::protocol::canonicalBlockHash(header);
}

/// commitBlock (= ADMIT into the window) and require success.
void commitOpBlock(Fixture& f, bcos::protocol::BlockHeader::Ptr const& executedHeader)
{
    bcos::Error::Ptr commitErr;
    bool called = false;
    f.scheduler->commitBlock(
        executedHeader, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) {
            called = true;
            commitErr = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(commitErr == nullptr,
        "commitBlock " << executedHeader->number()
                       << " failed: " << (commitErr ? commitErr->errorMessage() : ""));
}

/// finalizeUpTo(announced hash of @p header): merges the block (and its unfinalized
/// ancestors) into the backend — the window model's equivalent of the old per-block commit.
void finalizeOpBlock(Fixture& f, bcos::protocol::BlockHeader const& header)
{
    bcos::Error::Ptr err;
    bool called = false;
    f.scheduler->finalizeUpTo(bcos::protocol::canonicalBlockHash(header), [&](bcos::Error::Ptr e) {
        called = true;
        err = std::move(e);
    });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(err == nullptr,
        "finalizeUpTo " << header.number() << " failed: " << (err ? err->errorMessage() : ""));
}

/// Drive one OP block through the full scheduler path: direct execution probe → back-filled
/// announced header → executeBlock(verify=true) → commitBlock (admit) → finalizeUpTo, so the
/// block is on disk afterwards exactly as the pre-window per-block commit left it. (The body
/// mirrors the single-block driver inside CommitPersistsSevenLedgerTables — the two were NOT
/// refactored into a shared helper; this copy exists so historical-call tests can build
/// multi-block chains without touching that test.)
void driveOpBlock(Fixture& f, std::shared_ptr<bcostars::protocol::BlockHeaderImpl> header,
    std::vector<bcos::bytes> const& rawTxBytes)
{
    linkParent(f, *header);
    auto viewA = f.multiLayerStorage.finalizedView();
    viewA.newMutable();
    opeth::OpEthExecuteBlockResult result = runExecutionProbe(f, viewA, *header, rawTxBytes);
    BOOST_REQUIRE_EQUAL(result.receipts.size(), rawTxBytes.size());
    fillAnnouncedHeader(header, result);
    rememberAnnounced(f, *header);

    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(header);
    for (auto const& env : rawTxBytes)
    {
        auto fiscoTx = buildFiscoTx(env, f.hashImpl);
        BOOST_REQUIRE(fiscoTx != nullptr);
        block->appendTransaction(fiscoTx);
    }

    bcos::Error::Ptr execErr;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->executeBlock(
        block, /*verify=*/true, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            execErr = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(execErr == nullptr,
        "executeBlock " << header->number()
                        << " failed: " << (execErr ? execErr->errorMessage() : ""));
    BOOST_REQUIRE(executedHeader != nullptr);

    bcos::Error::Ptr commitErr;
    called = false;
    f.scheduler->commitBlock(
        executedHeader, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) {
            called = true;
            commitErr = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(commitErr == nullptr,
        "commitBlock " << header->number()
                       << " failed: " << (commitErr ? commitErr->errorMessage() : ""));
    finalizeOpBlock(f, *header);
}

struct ExecuteCb
{
    bcos::Error::Ptr err;
    bcos::protocol::BlockHeader::Ptr header;
};

ExecuteCb invokeExecute(Fixture& f, bcos::protocol::Block::Ptr block, bool verify)
{
    ExecuteCb out;
    bool called = false;
    f.scheduler->executeBlock(std::move(block), verify,
        [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            out.err = std::move(e);
            out.header = std::move(h);
        });
    BOOST_REQUIRE(called);
    return out;
}

bcos::protocol::Block::Ptr assembleBlock(
    Fixture& f, bcos::protocol::BlockHeader::Ptr header, std::vector<bcos::bytes> const& rawTxBytes)
{
    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(std::move(header));
    for (auto const& env : rawTxBytes)
    {
        auto fiscoTx = buildFiscoTx(env, f.hashImpl);
        BOOST_REQUIRE(fiscoTx != nullptr);
        block->appendTransaction(fiscoTx);
    }
    return block;
}

/// The probe view for a block whose parent is @p header's: the parent chain's view when the
/// parent is a window block (OpScheduler::viewAt), else the finalized plane — the same view
/// OpScheduler::coExecuteBlock stacks for it.
ViewType probeViewFor(Fixture& f, bcos::protocol::BlockHeader const& header)
{
    if (auto chain = bcos::task::syncWait(f.scheduler->viewAt(header.parentInfo().blockHash)))
    {
        chain->newMutable();
        return std::move(*chain);
    }
    auto view = f.multiLayerStorage.forkCommitted();
    view.newMutable();
    return view;
}

/// Probe against the parent's chain view, fill the announced header, then executeBlock without
/// commit (staged when verify=true).
ExecuteCb executeOpBlock(Fixture& f, std::shared_ptr<bcostars::protocol::BlockHeaderImpl> header,
    std::vector<bcos::bytes> const& rawTxBytes, bool verify)
{
    linkParent(f, *header);
    auto view = probeViewFor(f, *header);
    auto const result = runExecutionProbe(f, view, *header, rawTxBytes);
    BOOST_REQUIRE_EQUAL(result.receipts.size(), rawTxBytes.size());
    fillAnnouncedHeader(header, result);
    rememberAnnounced(f, *header);
    return invokeExecute(f, assembleBlock(f, header, rawTxBytes), verify);
}

/// Synchronous callAtBlock driver: returns the callback's (Error, receipt) pair.
std::pair<bcos::Error::Ptr, bcos::protocol::TransactionReceipt::Ptr> callAt(
    Fixture& f, bcos::protocol::Transaction::Ptr tx, bcos::protocol::BlockNumber number)
{
    bcos::Error::Ptr err;
    bcos::protocol::TransactionReceipt::Ptr receipt;
    bool called = false;
    f.scheduler->callAtBlock(
        std::move(tx), number, [&](bcos::Error::Ptr e, bcos::protocol::TransactionReceipt::Ptr r) {
            called = true;
            err = std::move(e);
            receipt = std::move(r);
        });
    BOOST_REQUIRE(called);
    return {std::move(err), std::move(receipt)};
}
}  // namespace

BOOST_AUTO_TEST_SUITE(OpSchedulerSuite)

/// After OpScheduler executeBlock + commitBlock, 7 SYS tables are persisted
/// (SYS_NUMBER_2_HASH / SYS_HASH_2_NUMBER / SYS_NUMBER_2_BLOCK_HEADER / SYS_CURRENT_STATE /
/// SYS_NUMBER_2_TXS / SYS_HASH_2_RECEIPT / SYS_HASH_2_TX). OP block execution/commit is genuinely
/// persisted via OpScheduler (not a refused stub).
BOOST_AUTO_TEST_CASE(CommitPersistsSevenLedgerTables)
{
    Fixture f;

    // The OP lane builds the incremental MPT from genesis on: block 1's build resolves its
    // parent (genesis) trie nodes, so seed the scenario-B genesis (trie nodes + header root).
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    // Corpus envelopes (same as ExecutesMinimalOpBlockEqualToDirectRouteB): deposit + eip1559.
    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    std::vector<bcos::bytes> rawTxBytes{depEnv, eipEnvBytes};

    auto header = makeHeader();

    // The execution probe yields the real commitments; back-fill the announced header (so verify's
    // six-field comparison passes). Same shared path as OpScheduler::execute (preBlockOpSteps →
    // SchedulerSerialImpl → finalizeOpBlockResult), so the full executeBlock's verify passes.
    auto viewA = f.multiLayerStorage.finalizedView();
    viewA.newMutable();
    opeth::OpEthExecuteBlockResult resultA = runExecutionProbe(f, viewA, *header, rawTxBytes);
    BOOST_REQUIRE_EQUAL(resultA.receipts.size(), rawTxBytes.size());
    fillAnnouncedHeader(header, resultA);

    // Block assembly (full envelope).
    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(header);
    auto depFiscoTx = buildFiscoTx(depEnv, f.hashImpl);
    auto eipFiscoTx = buildFiscoTx(eipEnvBytes, f.hashImpl);
    BOOST_REQUIRE(depFiscoTx != nullptr);
    BOOST_REQUIRE(eipFiscoTx != nullptr);
    block->appendTransaction(depFiscoTx);
    block->appendTransaction(eipFiscoTx);

    // executeBlock → commitBlock (slot-3 driving).
    bcos::Error::Ptr execErr;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->executeBlock(
        block, /*verify=*/true, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            execErr = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(
        execErr == nullptr, "executeBlock failed: " << (execErr ? execErr->errorMessage() : ""));
    BOOST_REQUIRE(executedHeader != nullptr);

    // O1 regression: the RPC block-number push channel. Install a counting notifier via the
    // composition-root setter; it must fire exactly once, with the FINALIZED number, after
    // finalizeUpTo merged the block (and must NOT fire on admit — the ledger has not moved).
    bcos::protocol::BlockNumber notifiedNumber = -1;
    int notifyCount = 0;
    f.scheduler->setBlockNumberNotifier([&](bcos::protocol::BlockNumber number) {
        ++notifyCount;
        notifiedNumber = number;
    });
    BOOST_CHECK_EQUAL(notifyCount, 0);

    bcos::Error::Ptr commitErr;
    called = false;
    f.scheduler->commitBlock(
        executedHeader, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) {
            called = true;
            commitErr = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(commitErr == nullptr,
        "commitBlock failed: " << (commitErr ? commitErr->errorMessage() : ""));
    BOOST_CHECK_EQUAL(notifyCount, 0);
    // Admitted, not yet on disk: the rows live in the block's window layers only.
    {
        auto pending = f.multiLayerStorage.forkCommitted();
        auto row = bcos::task::syncWait(bcos::storage2::readOne(
            pending, StateKey{bcos::ledger::SYS_NUMBER_2_HASH,
                         boost::lexical_cast<std::string>(header->number())}));
        BOOST_CHECK(!row.has_value());
    }
    finalizeOpBlock(f, *header);
    BOOST_CHECK_EQUAL(notifyCount, 1);
    BOOST_CHECK_EQUAL(notifiedNumber, header->number());

    // ── 7-table persistence assertions ──
    auto const blockNumberStr = boost::lexical_cast<std::string>(header->number());
    auto& hashImpl = *f.blockFactory->cryptoSuite()->hashImpl();
    auto view = f.multiLayerStorage.finalizedView();
    const auto expectedBlockHash = bcos::protocol::EthBlockHeader::computeHash(*header);

    auto pendingView = f.multiLayerStorage.finalizedView();
    pendingView.newMutable();
    auto const pendingNumber = header->number() + 1;
    bcos::task::syncWait(bcos::storage2::writeOne(pendingView,
        StateKey{bcos::ledger::SYS_CURRENT_STATE, bcos::ledger::SYS_KEY_CURRENT_NUMBER},
        bcos::storage::Entry{std::to_string(pendingNumber)}));
    auto const pendingId = bcos::test::attachTreeLayer(f.multiLayerStorage, pendingView);
    auto uncommitted = f.multiLayerStorage.viewAt(pendingId).value();
    BOOST_REQUIRE_EQUAL(bcos::task::syncWait(bcos::ledger::getCurrentBlockNumber(
                            uncommitted, bcos::ledger::fromStorage)),
        pendingNumber);

    auto committed = bcos::task::syncWait(f.scheduler->headViewWithRef());
    BOOST_CHECK_EQUAL(committed.number, header->number());
    BOOST_CHECK_EQUAL(committed.finalizedNumber, committed.number);
    BOOST_CHECK_EQUAL(committed.hash.hex(), expectedBlockHash.hex());
    auto const viewHash = bcos::task::syncWait(
        bcos::ledger::getBlockHash(committed.view, committed.number, bcos::ledger::fromStorage));
    BOOST_REQUIRE(viewHash);
    BOOST_CHECK_EQUAL(viewHash->hex(), committed.hash.hex());

    // 1. SYS_NUMBER_2_HASH[number] = blockHash (announced header opHeaderHash, commit hook key).
    auto number2Hash = bcos::task::syncWait(
        bcos::storage2::readOne(view, StateKey{bcos::ledger::SYS_NUMBER_2_HASH, blockNumberStr}));
    BOOST_REQUIRE_MESSAGE(number2Hash.has_value(), "SYS_NUMBER_2_HASH must be written");
    {
        auto const& stored = number2Hash->get();
        BOOST_REQUIRE_EQUAL(stored.size(), size_t(32));
        // Compare as hex: the entry stores raw bytes as char (signed on AppleClang), so a
        // byte-wise std::equal against h256's unsigned bytes fails for high bytes (>= 0x80).
        BOOST_CHECK_EQUAL(bcos::toHex(stored), expectedBlockHash.hex());
    }

    // 2. SYS_HASH_2_NUMBER[blockHash] = number.
    auto hash2Number = bcos::task::syncWait(
        bcos::storage2::readOne(view, StateKey{bcos::ledger::SYS_HASH_2_NUMBER,
                                          bcos::concepts::bytebuffer::toView(expectedBlockHash)}));
    BOOST_REQUIRE_MESSAGE(hash2Number.has_value(), "SYS_HASH_2_NUMBER must be written");
    BOOST_CHECK_EQUAL(std::string(hash2Number->get()), blockNumberStr);

    // 3. SYS_NUMBER_2_BLOCK_HEADER[number] = tars header (non-empty).
    auto headerEntry = bcos::task::syncWait(bcos::storage2::readOne(
        view, StateKey{bcos::ledger::SYS_NUMBER_2_BLOCK_HEADER, blockNumberStr}));
    BOOST_REQUIRE_MESSAGE(headerEntry.has_value(), "SYS_NUMBER_2_BLOCK_HEADER must be written");
    BOOST_CHECK(!headerEntry->get().empty());

    // 4. SYS_CURRENT_STATE[SYS_KEY_CURRENT_NUMBER] = number (head advanced).
    auto currentState = bcos::task::syncWait(bcos::storage2::readOne(
        view, StateKey{bcos::ledger::SYS_CURRENT_STATE, bcos::ledger::SYS_KEY_CURRENT_NUMBER}));
    BOOST_REQUIRE_MESSAGE(currentState.has_value(), "SYS_CURRENT_STATE head must advance");
    BOOST_CHECK_EQUAL(std::string(currentState->get()), blockNumberStr);

    // 5. SYS_NUMBER_2_TXS[number] = tx metadata (SEV-10's 7th table).
    auto number2Txs = bcos::task::syncWait(
        bcos::storage2::readOne(view, StateKey{bcos::ledger::SYS_NUMBER_2_TXS, blockNumberStr}));
    BOOST_REQUIRE_MESSAGE(number2Txs.has_value(), "SYS_NUMBER_2_TXS (SEV-10) must be written");
    BOOST_CHECK(!number2Txs->get().empty());

    // 6/7. SYS_HASH_2_RECEIPT + SYS_HASH_2_TX per tx.
    for (auto const& env : rawTxBytes)
    {
        const auto txHash = hashImpl.hash(env);
        auto receiptEntry = bcos::task::syncWait(
            bcos::storage2::readOne(view, StateKey{bcos::ledger::SYS_HASH_2_RECEIPT,
                                              bcos::concepts::bytebuffer::toView(txHash)}));
        BOOST_REQUIRE_MESSAGE(
            receiptEntry.has_value(), "SYS_HASH_2_RECEIPT must be written for tx " << txHash.hex());
        auto txEntry = bcos::task::syncWait(bcos::storage2::readOne(view,
            StateKey{bcos::ledger::SYS_HASH_2_TX, bcos::concepts::bytebuffer::toView(txHash)}));
        BOOST_REQUIRE_MESSAGE(
            txEntry.has_value(), "SYS_HASH_2_TX must be written for tx " << txHash.hex());
    }

    // OP never writes SYS_BLOCK_NUMBER_2_NONCES (prewriteBlockToBuffer writeNonces=false) -
    // regression guard against the commit hook unexpectedly writing the nonce table.
    auto noncesEntry = bcos::task::syncWait(bcos::storage2::readOne(
        view, StateKey{bcos::ledger::SYS_BLOCK_NUMBER_2_NONCES, blockNumberStr}));
    BOOST_CHECK_MESSAGE(!noncesEntry.has_value(),
        "SYS_BLOCK_NUMBER_2_NONCES must NOT be written for OP commits (writeNonces=false)");
}

// ── RPC-face case migration (verbatim from the deleted OpBlockSchedulerTest; driven object
// changed to OpScheduler — call/getCode/status/reset inherited) ──

/// Skeleton defaults to no-op status/reset (same semantics as OpBlockScheduler).
BOOST_AUTO_TEST_CASE(StatusAndResetNoOp)
{
    Fixture f;
    f.scheduler->status([&](bcos::Error::Ptr err, bcos::protocol::Session::ConstPtr) {
        BOOST_REQUIRE(err == nullptr);
    });
    f.scheduler->reset([&](bcos::Error::Ptr err) { BOOST_REQUIRE(err == nullptr); });
}

/// Unfinalized-window state machine on the scheduler (replaces the one-slot PendingSlot
/// machine): same-height siblings coexist, a block's parent is resolved by hash, admit is
/// idempotent, reset drops staged blocks only, and finalizeUpTo merges one chain and prunes
/// the other.
BOOST_AUTO_TEST_CASE(WindowStateMachine)
{
    Fixture f;
    auto depEnv = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    auto dep2a = depositEnvWithSource(
        0xaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa_bytes32);
    auto depProbe = depositEnvWithSource(
        0xbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb_bytes32);
    auto dep2b = depositEnvWithSource(
        0xcccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc_bytes32);
    auto dep3 = depositEnvWithSource(
        0xdddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd_bytes32);

    // Scenario-B genesis: block 1's incremental MPT build starts from the genesis root.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    // Block 1: executed, admitted, finalized (driveOpBlock) — the backend tip.
    driveOpBlock(f, makeHeader(), {depEnv, eipEnvBytes});
    BOOST_REQUIRE_EQUAL(f.scheduler->finalizedNumber(), 1);
    auto const h1 = f.announcedHashAt.at(1);
    BOOST_CHECK_EQUAL(f.scheduler->finalizedHash().hex(), h1.hex());

    // A different block at the FINALIZED height: the finalized chain never rewinds.
    auto siblingTip = invokeExecute(
        f, assembleBlock(f, makeHeaderAt(1, bcos::u256(1'000'000'000)), {depEnv}), /*verify=*/true);
    BOOST_REQUIRE(siblingTip.err != nullptr);
    BOOST_CHECK_EQUAL(
        siblingTip.err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidBlockNumber);
    BOOST_CHECK_MESSAGE(
        siblingTip.err->errorMessage().find("finalized chain does not rewind") != std::string::npos,
        "finalized-height sibling must fail closed, got: " << siblingTip.err->errorMessage());

    // Block 2a: executed (staged) then admitted.
    auto header2a = makeHeaderAt(2, bcos::u256(2'000'000'000));
    auto block2a = executeOpBlock(f, header2a, {dep2a}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(block2a.err == nullptr,
        "execute block 2a: " << (block2a.err ? block2a.err->errorMessage() : ""));
    BOOST_REQUIRE(block2a.header != nullptr);
    auto const h2a = f.announcedHashAt.at(2);
    BOOST_CHECK(!f.scheduler->unfinalizedBlock(h2a).has_value());  // staged, not admitted
    commitOpBlock(f, block2a.header);
    BOOST_REQUIRE(f.scheduler->unfinalizedBlock(h2a).has_value());
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 1U);

    // A known hash still has to be at the immediately preceding height.
    for (auto const& [height, hash] : {std::pair{1, h1}, std::pair{2, h2a}})
    {
        auto gappedHeader = makeHeaderAt(height + 2, bcos::u256(4'000'000'000));
        gappedHeader->setParentInfo(
            bcos::protocol::ParentInfo{.blockNumber = height, .blockHash = hash});
        auto gapped = invokeExecute(f, assembleBlock(f, gappedHeader, {depEnv}), /*verify=*/true);
        BOOST_REQUIRE(gapped.err);
        BOOST_CHECK_EQUAL(
            gapped.err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidBlockNumber);
    }
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 1U);

    // (a) A block whose parent hash resolves nowhere: refused by hash, not by a height
    // watermark.
    auto orphanHeader = makeHeaderAt(3, bcos::u256(3'000'000'000));
    orphanHeader->setParentInfo(bcos::protocol::ParentInfo{
        .blockNumber = 2, .blockHash = bcos::h256(std::string(64, '9'))});
    auto orphan = invokeExecute(f, assembleBlock(f, orphanHeader, {depEnv}), /*verify=*/true);
    BOOST_REQUIRE(orphan.err != nullptr);
    BOOST_CHECK_EQUAL(
        orphan.err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidBlockNumber);
    BOOST_CHECK_MESSAGE(
        orphan.err->errorMessage().find("neither in the unfinalized window") != std::string::npos,
        "unknown parent must be named, got: " << orphan.err->errorMessage());

    // A verify=false probe at the occupied height runs on its own view and disturbs nothing.
    auto probe =
        executeOpBlock(f, makeHeaderAt(2, bcos::u256(2'000'000'000)), {depProbe}, /*verify=*/false);
    BOOST_REQUIRE_MESSAGE(
        probe.err == nullptr, "probe execute: " << (probe.err ? probe.err->errorMessage() : ""));
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 1U);
    BOOST_REQUIRE(f.scheduler->unfinalizedBlock(h2a).has_value());

    // (b) Block 2b, a same-height sibling of 2a: coexists in the window.
    int txNotify = 0;
    f.scheduler->setTransactionNotifier(
        [&](bcos::protocol::BlockNumber, bcos::protocol::TransactionSubmitResultsPtr,
            std::function<void(bcos::Error::Ptr)> cb) {
            ++txNotify;
            cb(nullptr);
        });
    auto header2b = makeHeaderAt(2, bcos::u256(2'000'000'000));
    auto block2b = executeOpBlock(f, header2b, {dep2b}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(block2b.err == nullptr,
        "execute block 2b: " << (block2b.err ? block2b.err->errorMessage() : ""));
    auto const h2b = f.announcedHashAt.at(2);
    BOOST_REQUIRE_NE(h2a.hex(), h2b.hex());
    commitOpBlock(f, block2b.header);
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 2U);
    BOOST_CHECK(f.scheduler->unfinalizedBlock(h2a).has_value());
    BOOST_CHECK(f.scheduler->unfinalizedBlock(h2b).has_value());
    BOOST_CHECK_EQUAL(txNotify, 0);  // admit does not advance the ledger: no notification

    // Admitting an already-admitted block again is idempotent (honest retry).
    commitOpBlock(f, block2a.header);
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 2U);

    // Block 3 on top of 2b (linkParent picks the LAST block driven at height 2 = 2b).
    auto header3 = makeHeaderAt(3, bcos::u256(3'000'000'000));
    auto block3 = executeOpBlock(f, header3, {dep3}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(block3.err == nullptr,
        "execute block 3: " << (block3.err ? block3.err->errorMessage() : ""));
    auto const h3 = f.announcedHashAt.at(3);
    BOOST_CHECK_EQUAL(header3->parentInfo().blockHash.hex(), h2b.hex());
    // (c) reset drops the STAGED block 3 but keeps the window.
    f.scheduler->reset([&](bcos::Error::Ptr err) { BOOST_REQUIRE(err == nullptr); });
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 2U);
    bcos::Error::Ptr droppedErr;
    f.scheduler->commitBlock(block3.header,
        [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { droppedErr = e; });
    BOOST_REQUIRE(droppedErr != nullptr);
    BOOST_CHECK(boost::get_error_info<bcos::engine::OpPendingDropped>(*droppedErr) != nullptr);
    // Re-executing it is a cache miss (dropped), then it stages and admits again.
    block3 = executeOpBlock(f, header3, {dep3}, /*verify=*/true);
    BOOST_REQUIRE(block3.err == nullptr);
    commitOpBlock(f, block3.header);
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 3U);
    // The chain view of block 3 sees 2b's rows at height 2 and never 2a's.
    {
        auto view = bcos::task::syncWait(f.scheduler->viewAt(h3));
        BOOST_REQUIRE(view.has_value());
        auto hashAt2 =
            bcos::task::syncWait(bcos::ledger::getBlockHash(*view, 2, bcos::ledger::fromStorage));
        BOOST_REQUIRE(hashAt2.has_value());
        BOOST_CHECK_EQUAL(hashAt2->hex(), h2b.hex());
        BOOST_CHECK_EQUAL(bcos::task::syncWait(bcos::ledger::getCurrentBlockNumber(
                              *view, bcos::ledger::fromStorage)),
            3);
    }
    BOOST_CHECK_EQUAL(
        bcos::task::syncWait(f.scheduler->hashAtHeightOnChain(h3, 2)).value_or(bcos::h256{}).hex(),
        h2b.hex());
    BOOST_CHECK_EQUAL(
        bcos::task::syncWait(f.scheduler->hashAtHeightOnChain(h3, 1)).value_or(bcos::h256{}).hex(),
        h1.hex());

    // finalizeUpTo(2b): 2b merges, 2a is pruned, 3 stays (it descends from 2b).
    auto const tx2a = f.hashImpl->hash(dep2a);
    auto const tx2b = f.hashImpl->hash(dep2b);
    bcos::Error::Ptr finErr;
    f.scheduler->finalizeUpTo(h2b, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_REQUIRE_MESSAGE(
        finErr == nullptr, "finalizeUpTo: " << (finErr ? finErr->errorMessage() : ""));
    BOOST_CHECK_EQUAL(txNotify, 1);
    BOOST_CHECK_EQUAL(f.scheduler->finalizedNumber(), 2);
    BOOST_CHECK_EQUAL(f.scheduler->finalizedHash().hex(), h2b.hex());
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 1U);
    BOOST_CHECK(!f.scheduler->unfinalizedBlock(h2a).has_value());
    BOOST_CHECK(!f.scheduler->unfinalizedBlock(h2b).has_value());
    BOOST_CHECK(f.scheduler->unfinalizedBlock(h3).has_value());
    {
        auto view = f.multiLayerStorage.forkCommitted();
        auto hashAt2 =
            bcos::task::syncWait(bcos::ledger::getBlockHash(view, 2, bcos::ledger::fromStorage));
        BOOST_REQUIRE(hashAt2.has_value());
        BOOST_CHECK_EQUAL(hashAt2->hex(), h2b.hex());
        auto rowA = bcos::task::syncWait(bcos::storage2::readOne(
            view, StateKey{bcos::ledger::SYS_HASH_2_TX, bcos::concepts::bytebuffer::toView(tx2a)}));
        auto rowB = bcos::task::syncWait(bcos::storage2::readOne(
            view, StateKey{bcos::ledger::SYS_HASH_2_TX, bcos::concepts::bytebuffer::toView(tx2b)}));
        BOOST_CHECK(!rowA.has_value());  // the pruned sibling's tx never reached the backend
        BOOST_CHECK(rowB.has_value());
    }
    // Finalizing the finalized tip again is a no-op; an unknown target is an error.
    finErr = nullptr;
    f.scheduler->finalizeUpTo(h2b, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_CHECK(finErr == nullptr);
    f.scheduler->finalizeUpTo(h2a, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_REQUIRE(finErr != nullptr);
    BOOST_CHECK_EQUAL(
        finErr->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidBlockNumber);
    // 2a's parent (block 1) is now below the tip: re-executing it is refused as a rewind.
    auto stale = invokeExecute(f, assembleBlock(f, header2a, {dep2a}), /*verify=*/true);
    BOOST_REQUIRE(stale.err != nullptr);
    BOOST_CHECK_EQUAL(
        stale.err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidBlockNumber);
}

BOOST_AUTO_TEST_CASE(WindowCapacityReplacesAbandonedStagesAndPrunesTheirChildren)
{
    Fixture f({}, /*unfinalizedWindow=*/1);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto const deposit = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    driveOpBlock(f, makeHeader(), {deposit});

    auto stage = [&](evmc::bytes32 source, bcos::protocol::BlockNumber number) {
        auto out = executeOpBlock(f, makeHeaderAt(number, bcos::u256(2'000'000'000)),
            {depositEnvWithSource(source)}, /*verify=*/true);
        BOOST_REQUIRE_MESSAGE(out.err == nullptr, (out.err ? out.err->errorMessage() : ""));
        BOOST_REQUIRE(out.header);
        return std::pair{f.announcedHashAt.at(number), std::move(out.header)};
    };
    auto checkStageDropped = [&](bcos::protocol::BlockHeader::Ptr const& header) {
        bcos::Error::Ptr error;
        f.scheduler->commitBlock(
            header, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { error = e; });
        BOOST_REQUIRE(error);
        BOOST_CHECK(boost::get_error_info<bcos::engine::OpPendingDropped>(*error) != nullptr);
    };

    auto a = stage(0xaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa_bytes32, 2);
    auto b = stage(0xbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb_bytes32, 2);
    auto c = stage(0xcccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc_bytes32, 2);
    if (b.first < a.first)
    {
        std::swap(a, b);
    }
    checkStageDropped(a.second);
    commitOpBlock(f, b.second);
    commitOpBlock(f, c.second);
    BOOST_REQUIRE_EQUAL(f.scheduler->windowSize(), 2U);
    f.scheduler->setCanonicalHeadProvider([head = c.first] { return std::optional(head); });

    f.announcedHashAt[2] = b.first;
    auto child =
        stage(0xdddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd_bytes32, 3);
    auto d = stage(0xeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee_bytes32, 2);
    commitOpBlock(f, d.second);
    BOOST_CHECK(!f.scheduler->unfinalizedBlock(b.first).has_value());
    BOOST_CHECK(f.scheduler->unfinalizedBlock(c.first).has_value());
    BOOST_CHECK(f.scheduler->unfinalizedBlock(d.first).has_value());
    checkStageDropped(child.second);

    // Capture the replacement when the first sampled head fell out of the window.
    int samples = 0;
    f.scheduler->setCanonicalHeadProvider(
        [&] { return std::optional(samples++ == 0 ? b.first : c.first); });
    auto snapshot = bcos::task::syncWait(f.scheduler->headView());
    auto const hash =
        bcos::task::syncWait(bcos::ledger::getBlockHash(snapshot, 2, bcos::ledger::fromStorage));
    BOOST_REQUIRE(hash);
    BOOST_CHECK_EQUAL(hash->hex(), c.first.hex());
}

/// Multi-block finalizeUpTo prunes non-descendant siblings immediately as each block lands on
/// disk (never leaving a sibling stacked over a finalized competitor on a mid-chain error) and
/// invokes block-number notifiers after releasing m_commitMutex.
BOOST_AUTO_TEST_CASE(FinalizeMultiBlockPrunesPerBlockAndNotifiesUnlocked)
{
    using FaultyScheduler = bcos::executor_v1::opstack::OpScheduler<FaultyMergeMLS>;

    struct TempDirectory
    {
        boost::filesystem::path path = boost::filesystem::temp_directory_path() /
                                       boost::filesystem::unique_path("op-finalize-%%%%-%%%%");
        ~TempDirectory()
        {
            boost::system::error_code error;
            boost::filesystem::remove_all(path, error);
        }
    } directory;
    RocksCheckpoint checkpointBackend(directory.path.string());
    LruCache cache{1};
    FaultyMergeMLS multiLayerStorage{checkpointBackend, cache};
    auto receiptFactory = makeReceiptFactory();
    auto hashImpl = makeCryptoSuite()->hashImpl();
    auto blockFactory = makeBlockFactory();
    auto legacyStorage =
        std::make_shared<bcos::storage::LegacyStorageWrapper<RocksMLS::OpenedStorage>>(
            multiLayerStorage.latestBackend());
    auto ledger = std::make_shared<bcos::ledger::Ledger>(blockFactory, legacyStorage, 1000);
    auto ioServicePool = std::make_shared<bcos::IOServicePool>(1);
    bcos::ledger::OpForkSchedule forkSchedule{};
    FaultyScheduler scheduler(receiptFactory, hashImpl, kChainId, forkSchedule, blockFactory,
        multiLayerStorage, ledger, ioServicePool);

    seedSysTables(multiLayerStorage);
    seedCallGenesis(multiLayerStorage, makeCallGenesisHeader(bcos::ledger::mpt::emptyRootHash()));
    multiLayerStorage.mergeCalls = 0;

    auto runBlock = [&](bcos::protocol::BlockHeader::Ptr header,
                        std::vector<bcos::bytes> const& envelopes,
                        bcos::crypto::HashType const& parentHash) {
        header->setParentInfo(bcos::protocol::ParentInfo{
            .blockNumber = header->number() - 1, .blockHash = parentHash});
        auto makeBlock = [&](bcos::protocol::BlockHeader::Ptr h) {
            auto blk = blockFactory->createBlock();
            blk->setBlockHeader(std::move(h));
            for (auto const& env : envelopes)
            {
                auto tx = buildFiscoTx(env, hashImpl);
                BOOST_REQUIRE(tx != nullptr);
                blk->appendTransaction(std::move(tx));
            }
            return blk;
        };
        bcos::protocol::BlockHeader::Ptr probed;
        scheduler.executeBlock(makeBlock(header), /*verify=*/false,
            [&](bcos::Error::Ptr err, bcos::protocol::BlockHeader::Ptr out, bool) {
                BOOST_REQUIRE_MESSAGE(err == nullptr, (err ? err->errorMessage() : std::string{}));
                probed = std::move(out);
            });
        auto const announcedHash = bcos::protocol::canonicalBlockHash(*probed);
        bcos::protocol::BlockHeader::Ptr verified;
        scheduler.executeBlock(makeBlock(probed), /*verify=*/true,
            [&](bcos::Error::Ptr err, bcos::protocol::BlockHeader::Ptr out, bool) {
                BOOST_REQUIRE_MESSAGE(err == nullptr, (err ? err->errorMessage() : std::string{}));
                verified = std::move(out);
            });
        scheduler.commitBlock(verified, [&](bcos::Error::Ptr err, bcos::ledger::LedgerConfig::Ptr) {
            BOOST_REQUIRE_MESSAGE(err == nullptr, (err ? err->errorMessage() : std::string{}));
        });
        return std::pair{announcedHash, verified};
    };

    auto dep1 = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto dep2a = depositEnvWithSource(
        0xaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa_bytes32);
    auto dep2b = depositEnvWithSource(
        0xcccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc_bytes32);
    auto dep3b = depositEnvWithSource(
        0xdddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddd_bytes32);

    auto [h1, hdr1] =
        runBlock(makeHeaderAt(1, bcos::u256(1'000'000'000)), {dep1}, bcos::crypto::HashType{});
    bcos::Error::Ptr finErr;
    scheduler.finalizeUpTo(h1, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_REQUIRE(finErr == nullptr);
    BOOST_REQUIRE_EQUAL(multiLayerStorage.mergeCalls, 1);

    auto [h2a, hdr2a] = runBlock(makeHeaderAt(2, bcos::u256(2'000'000'000)), {dep2a}, h1);
    auto [h2b, hdr2b] = runBlock(makeHeaderAt(2, bcos::u256(2'000'000'000)), {dep2b}, h1);
    auto [h3b, hdr3b] = runBlock(makeHeaderAt(3, bcos::u256(3'000'000'000)), {dep3b}, h2b);
    BOOST_REQUIRE_EQUAL(scheduler.windowSize(), 3U);

    auto const winnerTx = hashImpl->hash(dep2b);
    StateKey const winnerReceipt{
        bcos::ledger::SYS_HASH_2_RECEIPT, bcos::concepts::bytebuffer::toView(winnerTx)};
    auto hasWinnerReceipt = [&](auto& view) {
        return bcos::task::syncWait(bcos::storage2::readOne(view, winnerReceipt)).has_value();
    };
    auto heldSibling = bcos::task::syncWait(scheduler.viewAt(h2a));
    BOOST_REQUIRE(heldSibling);
    BOOST_CHECK(!hasWinnerReceipt(*heldSibling));
    bool checkedBeforePublication = false;
    multiLayerStorage.onAfterMerge = [&](int call) {
        if (call == 2)
        {
            // Both backends have B2b, but the scheduler still advertises B1 and B2a.
            checkedBeforePublication = true;
            BOOST_CHECK(hasWinnerReceipt(multiLayerStorage.latestBackend()));
            BOOST_CHECK(hasWinnerReceipt(cache));
            BOOST_CHECK_EQUAL(scheduler.finalizedNumber(), 1);
            auto freshSibling = bcos::task::syncWait(scheduler.viewAt(h2a));
            BOOST_REQUIRE(freshSibling);
            BOOST_CHECK(!hasWinnerReceipt(*freshSibling));
            BOOST_CHECK(!hasWinnerReceipt(*heldSibling));
        }
    };

    // During multi-block finalizeUpTo(h3b): merge #2 commits B2b, merge #3 fails on B3b.
    // Right before merge #3 starts, sibling B2a must ALREADY be pruned so no reader can stack
    // B2a atop finalized B2b.
    bool checkedMidLoop = false;
    bool siblingPresentMidLoop = true;
    bool siblingViewPresentMidLoop = true;
    multiLayerStorage.failOnMergeCall = 3;
    multiLayerStorage.onBeforeMerge = [&](int call) {
        if (call == 3)
        {
            checkedMidLoop = true;
            siblingPresentMidLoop = scheduler.unfinalizedBlock(h2a).has_value();
            siblingViewPresentMidLoop = bcos::task::syncWait(scheduler.viewAt(h2a)).has_value();
        }
    };

    std::vector<bcos::protocol::BlockNumber> notified;
    bool commitLockHeldInNotifier = false;
    bool notifierProbeSawPendingDropped = false;
    scheduler.setBlockNumberNotifier([&](bcos::protocol::BlockNumber n) {
        notified.push_back(n);
        // Probing commitBlock inside the notifier must see OpPendingDropped (lock free),
        // never "Another block is committing!" (m_commitMutex still held).
        bcos::Error::Ptr probeErr;
        scheduler.commitBlock(hdr2a,
            [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { probeErr = std::move(e); });
        if (probeErr &&
            probeErr->errorMessage().find("Another block is committing") != std::string::npos)
        {
            commitLockHeldInNotifier = true;
        }
        if (probeErr && boost::get_error_info<bcos::engine::OpPendingDropped>(*probeErr) != nullptr)
        {
            notifierProbeSawPendingDropped = true;
        }
    });

    scheduler.finalizeUpTo(h3b, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_REQUIRE(finErr != nullptr);
    BOOST_CHECK_EQUAL(finErr->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
    BOOST_CHECK(checkedBeforePublication);
    BOOST_CHECK(checkedMidLoop);
    BOOST_CHECK(!siblingPresentMidLoop);
    BOOST_CHECK(!siblingViewPresentMidLoop);
    BOOST_CHECK(!commitLockHeldInNotifier);
    BOOST_CHECK(notifierProbeSawPendingDropped);
    BOOST_REQUIRE_EQUAL(notified.size(), 1U);
    BOOST_CHECK_EQUAL(notified.front(), 2);
    // Post-failure state is consistent: B2b finalized, B2a gone, B3b resumable.
    BOOST_CHECK_EQUAL(scheduler.finalizedNumber(), 2);
    BOOST_CHECK_EQUAL(scheduler.finalizedHash().hex(), h2b.hex());
    BOOST_CHECK(!scheduler.unfinalizedBlock(h2a).has_value());
    BOOST_CHECK(scheduler.unfinalizedBlock(h3b).has_value());
    BOOST_CHECK_EQUAL(scheduler.windowSize(), 1U);
    auto published = bcos::task::syncWait(scheduler.viewAt(h2b));
    BOOST_REQUIRE(published);
    BOOST_CHECK(hasWinnerReceipt(*published));
    BOOST_CHECK(!hasWinnerReceipt(*heldSibling));

    // Retry succeeds cleanly once storage recovers.
    multiLayerStorage.failOnMergeCall = 0;
    multiLayerStorage.onBeforeMerge = nullptr;
    multiLayerStorage.onAfterMerge = nullptr;
    finErr = nullptr;
    scheduler.finalizeUpTo(h3b, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_REQUIRE(finErr == nullptr);
    BOOST_CHECK_EQUAL(scheduler.finalizedNumber(), 3);
    BOOST_CHECK_EQUAL(scheduler.finalizedHash().hex(), h3b.hex());
    BOOST_CHECK_EQUAL(scheduler.windowSize(), 0U);
    std::vector<bcos::protocol::BlockNumber> const expectedAfterRetry{2, 3};
    BOOST_CHECK_EQUAL_COLLECTIONS(
        notified.begin(), notified.end(), expectedAfterRetry.begin(), expectedAfterRetry.end());

    // First-block failure (0 blocks merged) must emit no notification, and a multi-block prefix
    // merged before a later failure must notify every merged block in ascending order.
    auto dep4 = depositEnvWithSource(
        0x4444444444444444444444444444444444444444444444444444444444444444_bytes32);
    auto dep5 = depositEnvWithSource(
        0x5555555555555555555555555555555555555555555555555555555555555555_bytes32);
    auto dep6 = depositEnvWithSource(
        0x6666666666666666666666666666666666666666666666666666666666666666_bytes32);
    auto [h4, hdr4] = runBlock(makeHeaderAt(4, bcos::u256(4'000'000'000)), {dep4}, h3b);
    auto [h5, hdr5] = runBlock(makeHeaderAt(5, bcos::u256(5'000'000'000)), {dep5}, h4);
    auto [h6, hdr6] = runBlock(makeHeaderAt(6, bcos::u256(6'000'000'000)), {dep6}, h5);

    multiLayerStorage.failOnMergeCall = multiLayerStorage.mergeCalls + 1;
    finErr = nullptr;
    scheduler.finalizeUpTo(h6, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_REQUIRE(finErr != nullptr);
    BOOST_CHECK_EQUAL(finErr->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
    BOOST_CHECK_EQUAL_COLLECTIONS(
        notified.begin(), notified.end(), expectedAfterRetry.begin(), expectedAfterRetry.end());

    // Merge B4 and B5, fail on B6: both 4 and 5 must be notified in ascending order.
    multiLayerStorage.failOnMergeCall = multiLayerStorage.mergeCalls + 3;
    finErr = nullptr;
    scheduler.finalizeUpTo(h6, [&](bcos::Error::Ptr e) { finErr = std::move(e); });
    BOOST_REQUIRE(finErr != nullptr);
    BOOST_CHECK_EQUAL(finErr->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
    std::vector<bcos::protocol::BlockNumber> const expectedAfterPrefix{2, 3, 4, 5};
    BOOST_CHECK_EQUAL_COLLECTIONS(
        notified.begin(), notified.end(), expectedAfterPrefix.begin(), expectedAfterPrefix.end());
}
/// execute-only construction (null ledger) must not deref; commit returns InvalidStatus.
BOOST_AUTO_TEST_CASE(CommitWithoutLedgerReturnsInvalidStatus)
{
    Fixture f;
    auto execOnly = std::make_shared<bcos::executor_v1::opstack::OpScheduler<MLS>>(f.receiptFactory,
        f.hashImpl, kChainId, f.forkSchedule, f.blockFactory, f.multiLayerStorage, nullptr,
        f.ioServicePool);
    auto saved = f.scheduler;
    f.scheduler = execOnly;

    // Scenario-B genesis: block 1's incremental MPT build starts from the genesis root.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto depEnv = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto executed = executeOpBlock(f, makeHeader(), {depEnv}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(executed.err == nullptr,
        "execute-only executeBlock: " << (executed.err ? executed.err->errorMessage() : ""));
    BOOST_REQUIRE(executed.header != nullptr);

    bcos::Error::Ptr commitErr;
    bool called = false;
    execOnly->commitBlock(
        executed.header, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) {
            called = true;
            commitErr = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE(commitErr != nullptr);
    BOOST_CHECK_EQUAL(commitErr->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidStatus);
    BOOST_CHECK_MESSAGE(
        commitErr->errorMessage().find("execute-only construction") != std::string::npos,
        "null-ledger commit must name execute-only construction, got: "
            << commitErr->errorMessage());
    f.scheduler = std::move(saved);
}

/// Unknown address → empty code, no error (getCode only reads features, never calls
/// getLedgerConfig; the OP header's empty dataHash doesn't touch BlockHeader::hash()).
BOOST_AUTO_TEST_CASE(GetCodeEmpty)
{
    Fixture f;
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader());
    bool called = false;
    f.scheduler->getCode(
        "0x0000000000000000000000000000000000000001", [&](bcos::Error::Ptr err, bcos::bytes code) {
            called = true;
            BOOST_REQUIRE(err == nullptr);
            BOOST_REQUIRE(code.empty());
        });
    BOOST_REQUIRE(called);
}

/// getCode on a Binary-layout node: the lane's account table physically lives at
/// "/s/<20 raw bytes>" (ethLaneAccountTableName re-encodes the logical "/apps/<40hex>"), and
/// getCode must resolve the code from it. The contract is seeded with EVMAccount's Binary
/// naming, i.e. exactly the rows the bridge's write-back produces on a binary node.
BOOST_AUTO_TEST_CASE(GetCodeBinaryMode)
{
    const bcos::test::ScopedNodeAddressTableMode guard(
        bcos::ledger::account::AddressTableMode::Binary);
    Fixture f;
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader());

    const bcos::Address contract{"0x30000000000000000000000000000000000000aa"};
    const bcos::bytes code{0x60, 0x2a, 0x60, 0x00, 0x52, 0x60, 0x20, 0x60, 0x00, 0xf3};
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::ledger::account::EVMAccount account(
            view, contract, bcos::ledger::account::AddressTableMode::Binary);
        bcos::task::syncWait(account.create());
        bcos::task::syncWait(account.setCode(code, {}, f.hashImpl->hash(code)));
        bcos::task::syncWait(account.setNonce("0"));
        bcos::task::syncWait(account.setBalance(bcos::u256(0)));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }

    bool called = false;
    f.scheduler->getCode(
        "0x30000000000000000000000000000000000000aa", [&](bcos::Error::Ptr err, bcos::bytes got) {
            called = true;
            BOOST_REQUIRE(err == nullptr);
            BOOST_CHECK(got == code);
        });
    BOOST_REQUIRE(called);
}

/// Invalid call (maxFeePerGas=1 < baseFee(1e9)) → JSON-RPC Error, never a status-0 receipt.
/// call() classifies the validation fault (OpConsensusError → OpConsensusRejected) and returns
/// rpcSafeReason ("consensus rejection"); the evmone detail is only in the node log.
BOOST_AUTO_TEST_CASE(CallInvalidReturnsError)
{
    Fixture f;
    // call() at the latest height is served through the committed MPT, so genesis must carry
    // the scenario-B trie root (and persisted nodes) before the call reaches tx validation.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto tx = buildWeb3Tx(/*maxFeePerGas=*/1, /*maxPriorityFeePerGas=*/0,
        bcos::Address("0x811a752c8cd697e3cb27279c330ed1ada745a8d7"), kCallSender,
        /*withEnvelope=*/false);
    bool called = false;
    f.scheduler->call(
        std::move(tx), [&](bcos::Error::Ptr err, bcos::protocol::TransactionReceipt::Ptr) {
            called = true;
            BOOST_REQUIRE(err != nullptr);  // Error (JSON-RPC), never a status-0 receipt
            // maxFeePerGas=1 below the block base fee → FEE_CAP_LESS_THAN_BLOCKS. The
            // OpConsensusError is classified by the call path's exception ladder: the
            // catch(...) arm now classifies like the catch(std::exception) arm already did.
            BOOST_CHECK_EQUAL(
                err->errorCode(), (int)bcos::scheduler::SchedulerError::OpConsensusRejected);
            const auto msg = err->errorMessage();
            BOOST_CHECK_MESSAGE(msg.find("consensus rejection") != std::string::npos,
                "invalid call must not return a status-0 receipt, got: " << msg);
        });
    BOOST_REQUIRE(called);
}

// eth_call over the block gas pool is a consensus rejection, not OpBlockGasPoolFull.
BOOST_AUTO_TEST_CASE(CallGasAboveBlockPoolClassifiesAsConsensusRejected)
{
    Fixture f;
    // Same scenario-B genesis as CallInvalidReturnsError: the latest call resolves through the
    // committed MPT before the gas-pool validation fault can surface.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto tx = buildWeb3Tx(/*maxFeePerGas=*/2'000'000'000, /*maxPriorityFeePerGas=*/0);
    auto* fakeTx = dynamic_cast<FakeCallTx*>(tx.get());
    BOOST_REQUIRE(fakeTx != nullptr);
    fakeTx->m_gasLimit = 30'000'001;  // above the call context's 30M block gas pool
    bool called = false;
    f.scheduler->call(
        std::move(tx), [&](bcos::Error::Ptr err, bcos::protocol::TransactionReceipt::Ptr) {
            called = true;
            BOOST_REQUIRE(err != nullptr);
            BOOST_CHECK_EQUAL(
                err->errorCode(), (int)bcos::scheduler::SchedulerError::OpConsensusRejected);
            const auto msg = err->errorMessage();
            BOOST_CHECK_MESSAGE(msg.find("consensus rejection") != std::string::npos,
                "over-gas call must classify as a consensus rejection, got: " << msg);
            BOOST_CHECK_MESSAGE(
                boost::get_error_info<bcos::engine::OpRejectIsCapacity>(*err) == nullptr,
                "eth_call must not tag OpRejectIsCapacity / capacity");
        });
    BOOST_REQUIRE(called);
}

/// executeBlock: a normal tx that does not fit the remaining pool is a capacity fault
/// (OpRejectIsCapacity + no-evict), not the eth_call classification above.
/// executeBlock must resolve the fork from the timestamp of THE BLOCK IT IS EXECUTING, not
/// from a chain-wide constant. The observable is the P256VERIFY precompile at 0x100: Jovian
/// prices it at 3450 (an OP override carried since Fjord), Karst drops the override so EIP-7951's
/// 6900 applies (pinned by OpKarstTest::P256VerifyCosts6900UnderKarstAnd3450UnderJovian). One
/// deposit calling 0x100, one schedule, two blocks straddling karst_time — the executed header's
/// gasUsed differs by exactly 3450.
///
/// makeHeader()'s timestamp is 0x3f2 * 1000 ms, i.e. second 0x3f2, so a karst_time OF 0x3f2 puts
/// that block at the activation second (op-node's `ts >= karst_time`) while 0x3f2 + 1 leaves it
/// one second short. Nothing else about the two runs differs.
BOOST_AUTO_TEST_CASE(ExecuteBlockSelectsForkFromTheBlockTimestamp)
{
    constexpr uint64_t kHeaderSecond = 0x3f2;
    constexpr auto kP256Verify = 0x0000000000000000000000000000000000000100_address;

    // Both arms are Jovian-or-later, so the block keeps ONE shape: a Jovian-sized L1-attributes
    // deposit first (has_da_footprint carries from Jovian into Karst unchanged), then the probe.
    auto l1AttributesEnv = [] {
        opeth::DepositTx dep;
        dep.sourceHash = evmc::bytes32{};
        dep.from = opeth::OP_DEPOSITOR;
        dep.to = opeth::OP_L1_BLOCK;
        dep.mint = std::nullopt;
        dep.value = bcos::u256{0};
        dep.gasLimit = 1'000'000;
        dep.isSystemTx = false;
        dep.data = bcos::bytes(opeth::OP_ETH_JOVIAN_L1_ATTRIBUTES_LEN, 0);
        std::copy(opeth::OP_ETH_JOVIAN_L1_ATTRIBUTES_SELECTOR.begin(),
            opeth::OP_ETH_JOVIAN_L1_ATTRIBUTES_SELECTOR.end(), dep.data.begin());
        return opeth::encodeOpEthDepositEnvelope(dep);
    }();

    auto gasUsedWithKarstAt = [&](uint64_t karstTime) {
        Fixture f(bcos::ledger::OpForkSchedule{.m_jovianTime = 0, .m_karstTime = karstTime});
        // Scenario-B genesis: block 1's incremental MPT build starts from the genesis root.
        auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
        seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
        auto dep = makeDeposit();
        dep.to = kP256Verify;  // empty input: the precompile succeeds and only the price moves
        auto const depEnv = opeth::encodeOpEthDepositEnvelope(dep);
        auto out = invokeExecute(
            f, assembleBlock(f, makeHeader(), {l1AttributesEnv, depEnv}), /*verify=*/false);
        BOOST_REQUIRE_MESSAGE(
            out.err == nullptr, "fork-selection probe block must execute cleanly, got: "
                                    << (out.err ? out.err->errorMessage() : std::string{}));
        BOOST_REQUIRE(out.header != nullptr);
        return out.header->gasUsed();
    };

    auto const jovianGasUsed = gasUsedWithKarstAt(kHeaderSecond + 1);  // one second short
    auto const karstGasUsed = gasUsedWithKarstAt(kHeaderSecond);       // exactly at activation
    BOOST_CHECK_EQUAL(karstGasUsed - jovianGasUsed, 6900U - 3450U);
}

BOOST_AUTO_TEST_CASE(ExecuteBlockGasPoolFullTagsCapacity)
{
    Fixture f;
    auto dep = makeDeposit();
    dep.gasLimit = 25'000;
    auto const depEnv = opeth::encodeOpEthDepositEnvelope(dep);
    auto const eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes const eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());

    auto header = makeHeader();
    // 30k admits the 25k deposit; leftover after deposit used-gas is < eip1559's 21k.
    header->setGasLimit(bcos::u256(30'000));

    auto out = invokeExecute(f, assembleBlock(f, header, {depEnv, eipEnvBytes}), /*verify=*/false);
    BOOST_REQUIRE(out.err != nullptr);
    BOOST_CHECK_EQUAL(
        out.err->errorCode(), (int)bcos::scheduler::SchedulerError::OpConsensusRejected);
    BOOST_CHECK_MESSAGE(out.err->errorMessage().find("block gas pool full") != std::string::npos ||
                            out.err->errorMessage().find("gas limit reached") != std::string::npos,
        "block-path pool full must name the capacity fault, got: " << out.err->errorMessage());
    auto const* capacity = boost::get_error_info<bcos::engine::OpRejectIsCapacity>(*out.err);
    BOOST_REQUIRE_MESSAGE(capacity != nullptr && *capacity,
        "executeBlock pool-full must tag OpRejectIsCapacity=true (no-evict)");
    BOOST_CHECK(boost::get_error_info<bcos::engine::OpCulpritTxHash>(*out.err) != nullptr);
    BOOST_CHECK(!bcos::engine::validateErrorCodeFromError(*out.err).has_value());
    BOOST_CHECK(out.header == nullptr);
}

/// Deposit gas_limit above the remaining block pool is a capacity fault via the typed
/// OpDepositGasLimitReached exception (not a message-text match in rethrowExecError).
BOOST_AUTO_TEST_CASE(ExecuteBlockDepositOverBudgetTagsCapacity)
{
    Fixture f;
    auto dep = makeDeposit();
    dep.gasLimit = 50'000;
    auto const depEnv = opeth::encodeOpEthDepositEnvelope(dep);

    auto header = makeHeader();
    header->setGasLimit(bcos::u256(30'000));

    auto out = invokeExecute(f, assembleBlock(f, header, {depEnv}), /*verify=*/false);
    BOOST_REQUIRE(out.err != nullptr);
    BOOST_CHECK_EQUAL(
        out.err->errorCode(), (int)bcos::scheduler::SchedulerError::OpConsensusRejected);
    BOOST_CHECK_MESSAGE(
        out.err->errorMessage().find("block gas limit reached") != std::string::npos,
        "deposit over budget must name ErrGasLimitReached, got: " << out.err->errorMessage());
    auto const* capacity = boost::get_error_info<bcos::engine::OpRejectIsCapacity>(*out.err);
    BOOST_REQUIRE_MESSAGE(capacity != nullptr && *capacity,
        "deposit over-budget must tag OpRejectIsCapacity=true (no-evict)");
    BOOST_CHECK(out.header == nullptr);
}

/// Scheduler-level call-chain (OpScheduler::call → coCallLatest → buildOpBlockInfo) baseFee
/// injection cross-check: maxPriorityFeePerGas=0 (EIP-1559, BCOS2Evmone access_list override not
/// triggered) → effectiveGasPrice == base_fee + min(0, maxFee-base_fee) == base_fee exactly.
/// Pre-fix buildOpBlockInfo injected base_fee=0 → egp "0x0"; post-fix the header baseFee(1e9)
/// shines through — proving buildOpBlockInfo's baseFee fix takes effect on the scheduler-level
/// call chain.
BOOST_AUTO_TEST_CASE(CallHappyPathInjectsRealBaseFee)
{
    std::size_t headReads = 0;
    Fixture f;
    // The funded sender must be INSIDE the genesis trie: call() at the latest height is served
    // through the committed MPT, never the flat plane.
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto tx = buildWeb3Tx(
        /*maxFeePerGas=*/bcos::u256(30'000'000'000ULL), /*maxPriorityFeePerGas=*/0);

    f.scheduler->setCanonicalHeadProvider([&]() -> std::optional<bcos::h256> {
        ++headReads;
        return std::nullopt;
    });
    bcos::protocol::TransactionReceipt::Ptr got;
    bcos::Error::Ptr err;
    f.scheduler->call(
        std::move(tx), [&](bcos::Error::Ptr e, bcos::protocol::TransactionReceipt::Ptr r) {
            err = std::move(e);
            got = std::move(r);
        });
    BOOST_REQUIRE_MESSAGE(
        err == nullptr, "eth_call must succeed, got error: " << (err ? err->errorMessage() : ""));
    BOOST_REQUIRE(got != nullptr);
    BOOST_CHECK_EQUAL(headReads, 1U);
    // effectiveGasPrice is a hex string ("0x...", TransactionReceipt.h:75). Parse to u256 and
    // assert
    // == header baseFee(1e9) — exact (EIP-1559 + maxPriority=0 → effectiveGasPrice == baseFee).
    const auto egp = bcos::u256(std::string(got->effectiveGasPrice()));
    const auto baseFee = bcos::u256(1'000'000'000);
    BOOST_CHECK_MESSAGE(
        egp == baseFee, "effectiveGasPrice " << egp << " must equal header baseFee " << baseFee);
}

/// eth_call fake-balance injection (OpEthExecutor's call=true arm): an UNFUNDED sender (no
/// genesis account, zero balance) must still pass validation — the simulated sender reports
/// uint256::max() so the value transfer below validates and executes. A successful value-5
/// transfer from a sender that holds nothing IS the assertion: without the fabricated balance
/// the call dies at INSUFFICIENT_FUNDS. The second identical call pins the write discard: had
/// finish() persisted the nonce bump, the replayed nonce "0x0" would fail validation.
BOOST_AUTO_TEST_CASE(CallUnfundedSenderSucceedsViaFakeBalance)
{
    Fixture f;
    // No fundCallAccount for kCallSender — the sender exists nowhere in the genesis trie.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto makeCall = [] {
        auto tx = buildWeb3Tx(
            /*maxFeePerGas=*/bcos::u256(30'000'000'000ULL), /*maxPriorityFeePerGas=*/0);
        dynamic_cast<FakeCallTx&>(*tx).m_value = bcos::u256(5);  // needs funds to validate
        return tx;
    };
    for (int attempt = 0; attempt < 2; ++attempt)
    {
        bcos::protocol::TransactionReceipt::Ptr got;
        bcos::Error::Ptr err;
        f.scheduler->call(
            makeCall(), [&](bcos::Error::Ptr e, bcos::protocol::TransactionReceipt::Ptr r) {
                err = std::move(e);
                got = std::move(r);
            });
        BOOST_REQUIRE_MESSAGE(err == nullptr,
            "eth_call from an unfunded sender must succeed via the fake balance, attempt "
                << attempt << " got: " << (err ? err->errorMessage() : ""));
        BOOST_REQUIRE(got != nullptr);
        BOOST_CHECK_EQUAL(got->status(), 0);  // FISCO receipt status: 0 = success
    }
}

/// eth_call maxGasPriceFloor (OpEthExecutor's call=true arm): a pricing-less call (no gasPrice,
/// no maxFeePerGas) gets its fee cap floored to the block base fee, so validation neither
/// rejects (FEE_CAP_LESS_THAN_BLOCKS on an unfloored 0) nor overprices — effectiveGasPrice is
/// exactly baseFee. CallInvalidReturnsError pins the other arm (an explicit cap below baseFee
/// still rejects).
BOOST_AUTO_TEST_CASE(CallWithoutPricingIsFlooredToBaseFee)
{
    Fixture f;
    // Unfunded sender is fine here too — the fake-balance arm above is on the same path.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto tx = std::make_shared<FakeCallTx>();
    // Neither gasPrice nor maxFeePerGas/maxPriorityFeePerGas set — the pricing-less shape.
    tx->m_to = "0x811a752c8cd697e3cb27279c330ed1ada745a8d7";
    tx->forceSender(kCallSender.asBytes());
    tx->m_extraBytes = {0x02};  // sizing-envelope stub, as buildWeb3Tx

    bcos::protocol::TransactionReceipt::Ptr got;
    bcos::Error::Ptr err;
    f.scheduler->call(
        std::move(tx), [&](bcos::Error::Ptr e, bcos::protocol::TransactionReceipt::Ptr r) {
            err = std::move(e);
            got = std::move(r);
        });
    BOOST_REQUIRE_MESSAGE(
        err == nullptr, "pricing-less eth_call must be floored to baseFee, not rejected, got: "
                            << (err ? err->errorMessage() : ""));
    BOOST_REQUIRE(got != nullptr);
    BOOST_CHECK_EQUAL(got->status(), 0);
    const auto egp = bcos::u256(std::string(got->effectiveGasPrice()));
    BOOST_CHECK_MESSAGE(egp == bcos::u256(1'000'000'000),
        "floored pricing-less call must price at exactly baseFee, got " << egp);
}

/// execute hook throws OpConsensusError (the 0x03 envelope is deterministically thrown by the
/// type-byte classification) → skeleton classify → Error code == OpConsensusRejected.
BOOST_AUTO_TEST_CASE(ConsensusRejectionClassifiedAsOpConsensusRejected)
{
    Fixture f;

    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(makeHeader());
    auto badTx = buildUnsupportedTypeTx();
    BOOST_REQUIRE(badTx != nullptr);
    block->appendTransaction(badTx);

    bcos::Error::Ptr err;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->executeBlock(
        block, /*verify=*/true, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            err = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE(err != nullptr);
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpConsensusRejected);
    BOOST_CHECK_MESSAGE(err->errorMessage().find("0x03") != std::string::npos,
        "0x03 rejection must name the type byte, got: " << err->errorMessage());
    BOOST_CHECK(executedHeader == nullptr);
}

/// Three-way classification direct call: OpConsensusError→OpConsensusRejected /
/// OpStorageError→OpStorageFault / other→Unknown.
BOOST_AUTO_TEST_CASE(ClassifyExceptionMapping)
{
    Fixture f;

    auto consensus = f.scheduler->classifyException(
        std::make_exception_ptr(bcos::evm::OpConsensusError{"block-level consensus"}));
    BOOST_CHECK_EQUAL(consensus, bcos::scheduler::SchedulerError::OpConsensusRejected);

    auto storage = f.scheduler->classifyException(
        std::make_exception_ptr(bcos::evm::engine::OpStorageError{"ledger bridge poison"}));
    BOOST_CHECK_EQUAL(storage, bcos::scheduler::SchedulerError::OpStorageFault);

    // mpt read-path faults (escaped the executor's storage-error poison ladder) are storage faults
    // too: a missing referenced node / an undecodable persisted node both mean the trie rows under
    // the pinned root are unreadable, never a generic UnknownError.
    auto missingNode = f.scheduler->classifyException(
        std::make_exception_ptr(bcos::ledger::mpt::MPTInvariantViolation{}));
    BOOST_CHECK_EQUAL(missingNode, bcos::scheduler::SchedulerError::OpStorageFault);

    auto corruptNode = f.scheduler->classifyException(
        std::make_exception_ptr(bcos::ledger::mpt::MPTDecodeError{}));
    BOOST_CHECK_EQUAL(corruptNode, bcos::scheduler::SchedulerError::OpStorageFault);

    auto unknown = f.scheduler->classifyException(
        std::make_exception_ptr(std::runtime_error{"generic ethereum-mode fault"}));
    BOOST_CHECK_EQUAL(unknown, bcos::scheduler::SchedulerError::UnknownError);
}

BOOST_AUTO_TEST_CASE(ValidateErrorCodeRoundTripsOnError)
{
    std::error_code const code{7, std::generic_category()};
    bcos::Error error;
    BOOST_CHECK(!bcos::engine::validateErrorCodeFromError(error).has_value());
    error << bcos::engine::OpValidateErrorCode{code};
    auto const got = bcos::engine::validateErrorCodeFromError(error);
    BOOST_REQUIRE(got.has_value());
    BOOST_CHECK_EQUAL(got->value(), 7);
    BOOST_CHECK(*got == code);
}

/// A storage-read fault during block execution rejects the whole block as OpStorageFault: the
/// per-tx storage guards share the block error slot, so a corrupt row read while the
/// block runs poisons the shared sink and execute()'s catch ladder rethrows OpStorageError —
/// classified OpStorageFault, never a consensus INVALID or an UnknownError. (Pre-①a this case
/// corrupted an UNTOUCHED account and relied on the finalize bridge's full-scan visitAccounts;
/// the incremental MPT path no longer scans untouched rows, so the corrupt row now sits on the
/// transfer sender's BALANCE — read by opValidate's funds check.)
BOOST_AUTO_TEST_CASE(StorageReadFaultRejectsBlockAsStorageFault)
{
    Fixture f;
    // Corrupt the sender's BALANCE row: fetchAccount's intx::from_string throws on the 4-byte
    // "abcd" value → poison → get_account returns nullopt → opValidate fails as
    // insufficient-funds-style OpConsensusError → the catch ladder's slot check rethrows
    // OpStorageError (same ladder SenderAccountFaultRejectsAsStorageFaultNotConsensus exercises
    // through the NONCE row).
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::storage::Entry e;
        e.set(std::string("abcd"));
        bcos::task::syncWait(bcos::storage2::writeOne(view,
            StateKey{bcos::ledger::account::ethLaneAccountTableName(kSender),
                std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE)},
            std::move(e)));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }

    // The minimal OP block from CommitPersistsSevenLedgerTables: L1 attributes deposit + one
    // eip1559 transfer (buildFiscoTx forceSenders kSender for non-deposit envelopes, so the
    // corrupt BALANCE row is read at the transfer's validation).
    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());

    auto header = makeHeader();
    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(header);
    auto depFiscoTx = buildFiscoTx(depEnv, f.hashImpl);
    auto eipFiscoTx = buildFiscoTx(eipEnvBytes, f.hashImpl);
    BOOST_REQUIRE(depFiscoTx != nullptr);
    BOOST_REQUIRE(eipFiscoTx != nullptr);
    block->appendTransaction(depFiscoTx);
    block->appendTransaction(eipFiscoTx);

    bcos::Error::Ptr err;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->executeBlock(
        block, /*verify=*/true, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            err = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE(err != nullptr);
    // Corrupt row → fetchAccount invalid-digit → poisoned shared sink → OpStorageError,
    // classified OpStorageFault (not a consensus INVALID, not an UnknownError).
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
    BOOST_CHECK(executedHeader == nullptr);
    // The message names the poison cause (diagnostic_information preserves what()).
    BOOST_CHECK(err->errorMessage().find("poisoned") != std::string::npos);
}

// a storage fault under the TX SENDER surfaces at the VALIDATION stage (m_prepare's
// opValidate reads the sender account; the storage guard swallows the fault into the shared slot
// and returns a default, so validation fails as an insufficient-funds-style OpConsensusError). The
// execute() catch ladder must reclassify that as OpStorageError — the same treatment coCallOnView
// already gives every exception type on the eth_call path — not report the announced payload
// INVALID on a local disk fault.
BOOST_AUTO_TEST_CASE(SenderAccountFaultRejectsAsStorageFaultNotConsensus)
{
    Fixture f;
    // Corrupt the sender's NONCE row: fetchAccount's intx::from_string throws on the 4-byte
    // "abcd" value → poison → get_account returns nullopt → validation fails as "insufficient
    // funds" (OpConsensusError). Before the fix, execute()'s catch(OpConsensusError) rethrew
    // without consulting the slot, so the EL would classify the fault as a consensus rejection.
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::storage::Entry e;
        e.set(std::string("abcd"));
        bcos::task::syncWait(bcos::storage2::writeOne(view,
            StateKey{bcos::ledger::account::ethLaneAccountTableName(kSender),
                std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::NONCE)},
            std::move(e)));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }

    // Minimal OP block: L1 attributes deposit + one eip1559 transfer whose sender is kSender
    // (buildFiscoTx forceSenders kSender for non-deposit envelopes).
    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());

    auto header = makeHeader();
    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(header);
    auto depFiscoTx = buildFiscoTx(depEnv, f.hashImpl);
    auto eipFiscoTx = buildFiscoTx(eipEnvBytes, f.hashImpl);
    BOOST_REQUIRE(depFiscoTx != nullptr);
    BOOST_REQUIRE(eipFiscoTx != nullptr);
    block->appendTransaction(depFiscoTx);
    block->appendTransaction(eipFiscoTx);

    bcos::Error::Ptr err;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->executeBlock(
        block, /*verify=*/true, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            err = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE(err != nullptr);
    // Validation-stage poison → OpStorageError, classified OpStorageFault — never a consensus
    // INVALID for a local disk fault.
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
    BOOST_CHECK(executedHeader == nullptr);
    BOOST_CHECK(err->errorMessage().find("poisoned") != std::string::npos);
}

// ── Historical eth_call (③ MVP + ①b trie-node persistence) ──────────────────────────

/// N > latest → InvalidBlockNumber with the BaselineScheduler message shape, never a
/// latest-state answer dressed up as a historical one.
BOOST_AUTO_TEST_CASE(CallAtBlockBeyondLatestIsInvalidBlockNumber)
{
    Fixture f;
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader());

    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), 5);
    BOOST_REQUIRE(err != nullptr);
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidBlockNumber);
    BOOST_CHECK(err->errorMessage().find("does not exist") != std::string::npos);
    BOOST_CHECK(receipt == nullptr);
}

/// N < 0 → the same InvalidBlockNumber refusal as beyond-latest (the boundary check is
/// `blockNumber < 0 || blockNumber > latestNumber`), never a storage read on a negative height
/// (BaselineScheduler shares this hole; OP closes it explicitly).
BOOST_AUTO_TEST_CASE(CallAtBlockNegativeNumberIsInvalidBlockNumber)
{
    Fixture f;
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader());

    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), -1);
    BOOST_REQUIRE(err != nullptr);
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidBlockNumber);
    BOOST_CHECK(err->errorMessage().find("does not exist") != std::string::npos);
    BOOST_CHECK(receipt == nullptr);
}

/// N == latest → the same committed-MPT path call() uses: identical observable behaviour to
/// call() (effectiveGasPrice == header baseFee, the CallHappyPathInjectsRealBaseFee assertion).
BOOST_AUTO_TEST_CASE(CallAtBlockLatestEqualsLatestCall)
{
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), 0);
    BOOST_REQUIRE_MESSAGE(err == nullptr,
        "callAtBlock at latest must succeed, got: " << (err ? err->errorMessage() : ""));
    BOOST_REQUIRE(receipt != nullptr);
    const auto egp = bcos::u256(std::string(receipt->effectiveGasPrice()));
    BOOST_CHECK_MESSAGE(egp == bcos::u256(1'000'000'000),
        "effectiveGasPrice " << egp << " must equal the latest header baseFee");
}

/// The OP lane (executor_version >= OPSTACK_EXECUTOR_VERSION, scenario B by construction) keeps
/// account fields in the committed MPT, but an unfinalized block may already have advanced the
/// nonce in its window layer. getPendingStorageAt feeds EthEndpoint::call's tx nonce, so the
/// unfinalized row must win over the committed trie value — otherwise a caller whose tx is
/// already in a block gets NONCE_TOO_LOW. The pending plane is the CANONICAL HEAD's chain (D1
/// §10.2, setCanonicalHeadProvider): a staged or admitted block that the Engine tracker has not
/// made head is not visible, exactly like op-geth's pending state at the last forkchoice head.
BOOST_AUTO_TEST_CASE(PendingStorageAtReadsTheCanonicalHeadChain)
{
    Fixture f;
    // Committed state: kSender's trie-backed nonce is 0 (seedSender), and the genesis header
    // carries the root so the historical arm can resolve it.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto const pendingNonce = [&] {
        auto entry = bcos::task::syncWait(f.scheduler->getPendingStorageAt(
            kSender.hex(), bcos::ledger::ACCOUNT_TABLE_FIELDS::NONCE, /*number=*/0));
        BOOST_REQUIRE(entry.has_value());
        return std::string(entry->get());
    };
    BOOST_CHECK_EQUAL(pendingNonce(), "0");

    // Staged (executed verify=true, neither admitted nor finalized): the corpus eip1559
    // transfer from kSender advanced its nonce to 1 inside the block's own layer.
    auto depEnv = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    auto staged = executeOpBlock(f, makeHeader(), {depEnv, eipEnvBytes}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(
        staged.err == nullptr, "stage block 1: " << (staged.err ? staged.err->errorMessage() : ""));
    auto const stagedHash = bcos::protocol::canonicalBlockHash(*staged.header);

    // No head provider / no head yet: the finalized plane.
    BOOST_CHECK_EQUAL(pendingNonce(), "0");
    std::optional<bcos::h256> head;
    f.scheduler->setCanonicalHeadProvider([&head] { return head; });
    BOOST_CHECK_EQUAL(pendingNonce(), "0");

    // Admitted but not the head (between newPayload VALID and its forkchoiceUpdated): still
    // the finalized plane.
    commitOpBlock(f, staged.header);
    BOOST_CHECK_EQUAL(pendingNonce(), "0");
    // Still nothing on disk.
    {
        auto committed = f.multiLayerStorage.forkCommitted();
        bcos::ledger::account::EVMAccount account(
            committed, kSender, bcos::ledger::account::AddressTableMode::Hex);
        auto nonce = bcos::task::syncWait(account.nonce());
        BOOST_REQUIRE(nonce.has_value());
        BOOST_CHECK_EQUAL(*nonce, "0");
    }
    // FCU(head = the admitted block): its window layer is the pending plane.
    head = stagedHash;
    BOOST_CHECK_EQUAL(pendingNonce(), "1");
    // A head this scheduler does not know (SYNCING territory) reads the finalized plane.
    head = bcos::h256(std::string(64, 'f'));
    BOOST_CHECK_EQUAL(pendingNonce(), "0");
}

/// OP balances live in flat /apps/ rows. getPendingStorageAt reads the selected head's
/// balance from the unfinalized window or the finalized balance when no head is selected.
BOOST_AUTO_TEST_CASE(PendingStorageAtServesTheOpLaneBalanceFromTheFlatPlane)
{
    Fixture f;
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto committed = bcos::task::syncWait(f.scheduler->getPendingStorageAt(
        kSender.hex(), bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE, /*number=*/0));
    BOOST_REQUIRE_MESSAGE(committed.has_value(), "the committed balance row must be visible");
    BOOST_CHECK_EQUAL(std::string(committed->get()), (bcos::u256(1) << 200).str({}, {}));

    // Stage the corpus eip1559 transfer from kSender (it pays value + gas), admit it, make it
    // the canonical head, and read the balance back.
    auto depEnv = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    auto staged = executeOpBlock(f, makeHeader(), {depEnv, eipEnvBytes}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(
        staged.err == nullptr, "stage block 1: " << (staged.err ? staged.err->errorMessage() : ""));
    commitOpBlock(f, staged.header);
    // The pending plane is the canonical head's chain (setCanonicalHeadProvider).
    auto const headHash = bcos::protocol::canonicalBlockHash(*staged.header);
    f.scheduler->setCanonicalHeadProvider([headHash] { return std::optional(headHash); });

    auto pending = bcos::task::syncWait(f.scheduler->getPendingStorageAt(
        kSender.hex(), bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE, /*number=*/0));
    BOOST_REQUIRE_MESSAGE(pending.has_value(), "the pending balance row must be visible");
    BOOST_CHECK_NE(std::string(pending->get()), std::string(committed->get()));
    // ...and it is exactly the executed block's row, read through that block's chain view.
    auto chain = bcos::task::syncWait(f.scheduler->viewAt(f.announcedHashAt.at(1)));
    BOOST_REQUIRE(chain.has_value());
    bcos::ledger::account::EVMAccount executed(
        *chain, kSender, bcos::ledger::account::AddressTableMode::Hex);
    BOOST_CHECK_EQUAL(
        std::string(pending->get()), bcos::task::syncWait(executed.balance()).str({}, {}));
}

namespace
{
using L1BlockSlots = std::map<uint8_t, evmc_bytes32>;

evmc_bytes32 slotWord(uint64_t v)
{
    evmc_bytes32 w{};
    for (int i = 0; i < 8; ++i)
    {
        w.bytes[31 - i] = static_cast<uint8_t>(v >> (8 * i));
    }
    return w;
}

/// Ecotone-shaped L1Block attributes: l1BaseFee (slot 1), scalars 2 / 3 packed in slot 3, blob
/// base fee 1e7 (slot 7), operator fee constant 5 (slot 8) -- the operator term the fixture's
/// Isthmus baseline adds at the gas limit.
L1BlockSlots ecotoneSlots(uint64_t l1BaseFee)
{
    evmc_bytes32 scalars{};
    scalars.bytes[19] = 2;
    scalars.bytes[23] = 3;
    return {{1, slotWord(l1BaseFee)}, {3, scalars}, {7, slotWord(10'000'000)}, {8, slotWord(5)}};
}

/// Writes @p slots through the lane's table name (as the attributes deposit does), rebuilds the
/// full MPT over the committed flat state and persists its nodes, and commits a header at
/// @p number carrying that root.
bcos::protocol::BlockHeader::Ptr commitL1BlockSlotsAsHead(
    Fixture& f, bcos::protocol::BlockNumber number, L1BlockSlots const& slots)
{
    bcos::Address l1Block;
    std::memcpy(l1Block.data(), opeth::OP_L1_BLOCK.bytes, sizeof(opeth::OP_L1_BLOCK.bytes));
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::ledger::account::EVMAccount account(view, bcos::ledger::account::FromTableName{},
            bcos::ledger::account::ethLaneAccountTableName(l1Block));
        if (!bcos::task::syncWait(account.exists()))
        {
            // The predeploy is a contract; an EIP-161-empty account (no nonce, balance or
            // code) would be dropped from the trie together with its storage.
            bcos::task::syncWait(account.create());
            bcos::task::syncWait(account.setNonce("1"));
            bcos::task::syncWait(account.setBalance(bcos::u256(0)));
        }
        for (auto const& [slot, word] : slots)
        {
            evmc_bytes32 key{};
            key.bytes[31] = slot;
            bcos::task::syncWait(account.setStorage(key, word));
        }
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }
    auto header = makeCallGenesisHeader(computeAndPersistGenesisTrie(f.multiLayerStorage));
    header->setNumber(number);
    header->setTimestamp((1000 + number) * 1000);  // whole seconds in ms, fork at ~1000 s
    seedCallGenesis(f.multiLayerStorage, header);

    return header;
}

/// opTotalRollupCost over @p slots directly -- what the callable must answer, computed without
/// the storage path under test.
bcos::u512 expectedRollupCost(L1BlockSlots const& slots, evmc::bytes_view envelope,
    uint64_t gasLimit, bcos::ledger::OpForkSchedule const& schedule)
{
    auto at = [&](uint8_t s) {
        auto it = slots.find(s);
        return it == slots.end() ? evmc_bytes32{} : it->second;
    };
    auto const fee = opeth::unpackOpFeeParams(at(1), at(3), at(5), at(6), at(7), at(8));
    return opeth::intxToBcosU512(
        opeth::opTotalRollupCost(fee, envelope, gasLimit, opeth::opForkSpecAt(schedule, 1000)));
}

/// Construct the root-pinned view the OP admission provider gives the calculator.
bcos::u512 priceAtHeader(Fixture& fixture, opeth::OpAdmissionRollupCost& rollupCost,
    bcos::protocol::BlockHeader const& header, bcos::bytesConstRef envelope, uint64_t gasLimit)
{
    auto view = fixture.multiLayerStorage.forkCommitted();
    using HistoricalBackend = bcos::scheduler_v1::HistoricalStateBackend<decltype(view)>;
    HistoricalBackend backend(
        view, header.stateRoot(), bcos::ledger::account::nodeAddressTableMode(), true);
    bcos::storage2::View<MLS::MutableStorage, void, HistoricalBackend> rootedView(
        std::addressof(backend));
    auto const hash = bcos::protocol::canonicalBlockHash(header);
    auto const spec =
        opeth::opForkSpecAt(fixture.forkSchedule, opeth::opForkTimestampSec(header.timestamp()));
    return bcos::task::syncWait(rollupCost.price(rootedView, hash, spec, envelope, gasLimit));
}
}  // namespace

/// The OP calculator caches by hash. Two heads at one height price against their own L1Block
/// slots, including a cold read of the old root after the live backend has advanced.
BOOST_AUTO_TEST_CASE(AdmissionRollupCostReadsTheSlotsOfTheHeadItIsKeyedBy)
{
    Fixture f;
    auto const envelopeBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes const envelope(envelopeBytes.begin(), envelopeBytes.end());
    evmc::bytes_view const envelopeView{envelopeBytes.data(), envelopeBytes.size()};
    constexpr uint64_t gasLimit = 100000;

    auto const slots1 = ecotoneSlots(1'000'000'000);
    auto const head1 = commitL1BlockSlotsAsHead(f, 1, slots1);
    auto const expected1 = expectedRollupCost(slots1, envelopeView, gasLimit, f.forkSchedule);
    BOOST_REQUIRE(expected1 > 0);

    opeth::OpAdmissionRollupCost rollupCost;
    BOOST_CHECK_EQUAL(
        priceAtHeader(f, rollupCost, *head1, bcos::ref(envelope), gasLimit), expected1);

    // Replace the live view's slots with those of another block at the same height.
    auto const slots2 = ecotoneSlots(2'000'000'000);
    auto const head2 = commitL1BlockSlotsAsHead(f, 1, slots2);
    auto const expected2 = expectedRollupCost(slots2, envelopeView, gasLimit, f.forkSchedule);
    BOOST_REQUIRE(expected2 != expected1);

    // Both a cached query and a cold read still see the old head's L1Block slots.
    opeth::OpAdmissionRollupCost cold;
    BOOST_CHECK_EQUAL(
        priceAtHeader(f, rollupCost, *head1, bcos::ref(envelope), gasLimit), expected1);
    BOOST_CHECK_EQUAL(priceAtHeader(f, cold, *head1, bcos::ref(envelope), gasLimit), expected1);

    for (auto* calculator : {&rollupCost, &cold})
    {
        BOOST_CHECK_EQUAL(
            priceAtHeader(f, *calculator, *head2, bcos::ref(envelope), gasLimit), expected2);
        BOOST_CHECK_EQUAL(
            priceAtHeader(f, *calculator, *head1, bcos::ref(envelope), gasLimit), expected1);
    }
}

/// The callable answers the true 512-bit total. Slots that push the L1 fee past 2^256 saturate
/// it to 2^256-1 (opL1DataCost's rule, shared with execution), and the operator fee then carries
/// the sum past 2^256 -- which is what execution's additionalMaxCost compares against; a callable
/// saturating the SUM to 2^256-1 would admit a sender holding exactly that.
BOOST_AUTO_TEST_CASE(AdmissionRollupCostCarriesTheTotalPast2To256)
{
    Fixture f;
    auto const envelopeBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes const envelope(envelopeBytes.begin(), envelopeBytes.end());
    constexpr uint64_t gasLimit = 100000;

    evmc_bytes32 maxWord{};
    std::fill(std::begin(maxWord.bytes), std::end(maxWord.bytes), 0xff);
    evmc_bytes32 scalars{};  // base_fee_scalar and blob_base_fee_scalar both 2^32-1
    std::fill(scalars.bytes + 16, scalars.bytes + 24, 0xff);
    L1BlockSlots const slots{{1, maxWord}, {3, scalars}, {7, slotWord(1)}, {8, slotWord(5)}};
    auto const head = commitL1BlockSlotsAsHead(f, 1, slots);

    opeth::OpAdmissionRollupCost rollupCost;
    auto const priced = priceAtHeader(f, rollupCost, *head, bcos::ref(envelope), gasLimit);
    // L1 fee saturated to 2^256-1, operator fee = gasLimit * 0 / 1e6 + 5.
    BOOST_CHECK_EQUAL(priced, (bcos::u512{1} << 256) + 4);
    BOOST_CHECK(priced > bcos::u512{std::numeric_limits<bcos::u256>::max()});
}

/// Binary-layout variant of the pending-plane test above: the unfinalized nonce row lives at
/// "/s/<20 raw bytes>", and the pending arm's lane-rule naming (legacyAppsAccountTableName
/// re-encoded to the node layout) must find it.
BOOST_AUTO_TEST_CASE(PendingStorageAtBinaryModeReadsThePendingLayer)
{
    const bcos::test::ScopedNodeAddressTableMode guard(
        bcos::ledger::account::AddressTableMode::Binary);
    Fixture f;
    // The fixture seeds kSender under the Hex naming; this node is binary, so seed it again
    // under the binary naming the executor reads (existence + funds for the eip1559 sender).
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::ledger::account::EVMAccount account(
            view, kSender, bcos::ledger::account::AddressTableMode::Binary);
        bcos::task::syncWait(account.create());
        bcos::task::syncWait(account.setCode({}, {}, f.hashImpl->emptyHash()));
        bcos::task::syncWait(account.setNonce("0"));
        bcos::task::syncWait(account.setBalance(bcos::u256(1) << 200));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto depEnv = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    auto staged = executeOpBlock(f, makeHeader(), {depEnv, eipEnvBytes}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(
        staged.err == nullptr, "stage block 1: " << (staged.err ? staged.err->errorMessage() : ""));
    commitOpBlock(f, staged.header);
    auto const headHash = bcos::protocol::canonicalBlockHash(*staged.header);
    f.scheduler->setCanonicalHeadProvider([headHash] { return std::optional(headHash); });

    auto entry = bcos::task::syncWait(f.scheduler->getPendingStorageAt(
        kSender.hex(), bcos::ledger::ACCOUNT_TABLE_FIELDS::NONCE, /*number=*/0));
    BOOST_REQUIRE_MESSAGE(entry.has_value(), "the pending nonce row must be visible");
    BOOST_CHECK_EQUAL(std::string(entry->get()), "1");
}

/// No feature flag gates the historical path anymore: the OP lane builds the complete MPT from
/// genesis by construction (executor_version >= OPSTACK_EXECUTOR_VERSION is genesis-fixed), so a
/// historical call at block 0 is served through the persisted genesis trie with no feature rows
/// seeded at all.
BOOST_AUTO_TEST_CASE(CallAtBlockServesHistoricalCallWithoutFeatureFlags)
{
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    // Commit block 1 so block 0 is a historical (non-latest) height. No feature rows seeded.
    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    driveOpBlock(f, makeHeader(), {depEnv, eipEnvBytes});

    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), 0);
    BOOST_REQUIRE_MESSAGE(err == nullptr,
        "the OP lane's historical call must be served without any feature flag, got: "
            << (err ? err->errorMessage() : ""));
    BOOST_REQUIRE(receipt != nullptr);
    BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
}

/// feature_raw_address is deprecated: the account-table encoding is a node-local layout
/// (nodeAddressTableMode), so the flag drives nothing and setting it (governance or
/// config.genesis) is accepted with a warning. The OP lane is mode-aware
/// (account::ethLaneAccountTableName), so an inert raw_address row in the committed state
/// must not disturb block production on either encoding.
BOOST_AUTO_TEST_CASE(ExecuteBlockUnmovedByDeprecatedRawAddressFlag)
{
    Fixture f;
    // Scenario-B genesis (the OP lane's normal state): a persisted genesis trie so block 1 can
    // do its incremental MPT build.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::ledger::Features features;
        features.set(bcos::ledger::Features::Flag::feature_raw_address);
        bcos::task::syncWait(bcos::ledger::writeToStorage(features, view, 1));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }

    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto out = executeOpBlock(f, makeHeader(), {depEnv}, /*verify=*/true);
    BOOST_CHECK(out.err == nullptr);
    BOOST_CHECK(out.header != nullptr);
}

/// Control: the same block without the deprecated flag row executes fine as well. The OP lane
/// is scenario B by construction, so this control seeds the same genesis trie as its sibling.
BOOST_AUTO_TEST_CASE(ExecuteBlockAcceptedWithoutRawAddress)
{
    Fixture f;
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto out = executeOpBlock(f, makeHeader(), {depEnv}, /*verify=*/true);
    BOOST_CHECK(out.err == nullptr);
    BOOST_CHECK(out.header != nullptr);
}

/// The empty-root gate: a historical header with stateRoot == 0 (never recorded) must refuse
/// loudly with InvalidStatus — not walk an "empty" trie and answer as if every account were
/// absent. The OP lane reaches this gate with no feature rows at all; the committed head is
/// seeded directly (header rows only) so block 0 is a historical height — executing a real
/// block 1 over a rootless genesis would itself fail the incremental MPT build.
BOOST_AUTO_TEST_CASE(CallAtBlockEmptyStateRootIsInvalidStatus)
{
    Fixture f;
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader());  // zero stateRoot
    seedCallGenesis(f.multiLayerStorage, makeHeaderAt(1, bcos::u256(1'000'000'000)));  // head=1

    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), 0);
    BOOST_REQUIRE(err != nullptr);
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidStatus);
    BOOST_CHECK(err->errorMessage().find("no MPT state root") != std::string::npos);
    BOOST_CHECK(receipt == nullptr);
}

/// The M5 node-existence gate: a NON-zero historical root whose "/mpt/" rows were never
/// persisted (a chain that committed blocks before trie-node persistence) must refuse loudly
/// with InvalidStatus — never walk into a missing-node trie read. Root-node existence is the
/// O(1) probe; inner-node faults mid-execution are caught by the poison checks (coCallAtBlock
/// throws OpStorageError → OpStorageFault). The headers are seeded directly: executing real
/// blocks would persist the very nodes this test withholds.
BOOST_AUTO_TEST_CASE(CallAtBlockMissingTrieNodesIsInvalidStatus)
{
    Fixture f;
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader());

    // Block 1 carries a NON-zero root with zero "/mpt/" rows persisted — the shape of a chain
    // that ran before trie-node persistence; block 2 makes block 1 a historical height.
    auto block1Header = makeHeaderAt(1, bcos::u256(1'000'000'000));
    block1Header->setStateRoot(
        bcos::h256{"0x1111111111111111111111111111111111111111111111111111111111111111"});
    seedCallGenesis(f.multiLayerStorage, block1Header);
    seedCallGenesis(f.multiLayerStorage, makeHeaderAt(2, bcos::u256(2'000'000'000)));

    // Block 1: historical (latest=2), root non-zero — M5 must fire.
    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), 1);
    BOOST_REQUIRE(err != nullptr);
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::InvalidStatus);
    BOOST_CHECK(err->errorMessage().find("no persisted MPT nodes") != std::string::npos);
    BOOST_CHECK(receipt == nullptr);
}

/// The poison tripwire behind M5: root row persisted (M5 passes) but INNER nodes missing —
/// the first trie walk past the root throws inside the executor's storage read path, the catch
/// ladder swallows it into poison, and coCallAtBlock's poison checks must turn that into a loud
/// OpStorageFault, never a status-ok receipt built on zero-value reads. Two genesis accounts
/// guarantee the root is a branch/extension whose children are exactly the missing rows.
BOOST_AUTO_TEST_CASE(CallAtBlockInnerNodeMissingIsStorageFault)
{
    const bcos::Address kContract{"0x3000000000000000000000000000000000000000"};
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    seedContractWithSlot(f.multiLayerStorage, kContract,
        bcos::h256{"0x00000000000000000000000000000000000000000000000000000000000000a1"},
        f.hashImpl);

    // Persist ONLY the root node row of the genesis trie.
    bcos::h256 genesisRoot;
    {
        auto delta = buildGenesisTrieDelta(f.multiLayerStorage);
        genesisRoot = delta.stateRoot;
        auto const it = delta.newNodes.find(genesisRoot);
        BOOST_REQUIRE(it != delta.newNodes.end());
        std::vector<std::pair<bcos::h256, bcos::bytes>> rootOnly{{it->first, it->second}};
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::scheduler_v1::ViewNodeStorage<ViewType> nodeStorage(view);
        bcos::task::syncWait(bcos::ledger::mpt::flushTrieNodes(nodeStorage, rootOnly));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    // Advance the committed head to block 1 (header row seeded directly) so genesis is a
    // historical height — executing a real block 1 would need the inner trie nodes this test
    // deliberately withholds.
    seedCallGenesis(f.multiLayerStorage, makeHeaderAt(1, bcos::u256(1'000'000'000)));

    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), 0);
    BOOST_REQUIRE_MESSAGE(err != nullptr,
        "inner-node-missing historical call must fail loudly, not answer from zero values");
    BOOST_TEST_CONTEXT("err message: " << err->errorMessage())
    {
        BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
        // the RPC-bound message is generic ("storage fault"); the full diagnostic
        // (which node is missing) goes to the node log, not the RPC response.
        BOOST_CHECK(err->errorMessage().find("storage fault") != std::string::npos);
    }
    BOOST_CHECK(receipt == nullptr);
}

/// The EXECUTION-stage tripwire behind M5 (complement of InnerNodeMissing, which faults at the
/// fee-param stage): persist the genesis trie MINUS the contract's storage sub-trie root row.
/// The account-trie walk (fee params, sender) stays intact, so the fee-stage poison check
/// passes; the getter's first SLOAD walks into the withheld storage root, the executor's
/// storage-error guard poisons the shared error slot, and coCallOnView's sharedError check
/// turns it into OpStorageFault — never a receipt built on a swallowed zero slot.
BOOST_AUTO_TEST_CASE(CallAtBlockExecutionStageNodeMissingIsStorageFault)
{
    const bcos::Address kContract{"0x3000000000000000000000000000000000000000"};
    const bcos::h256 kV1{"0x00000000000000000000000000000000000000000000000000000000000000a1"};
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    seedContractWithSlot(f.multiLayerStorage, kContract, kV1, f.hashImpl);

    bcos::h256 genesisRoot;
    {
        auto delta = buildGenesisTrieDelta(f.multiLayerStorage);
        genesisRoot = delta.stateRoot;
        // Independently rebuild the contract's single-slot storage trie to name the row to
        // withhold (the account leaf embeds this hash as its storageRoot).
        std::map<evmc::bytes32, evmc::bytes32> contractStorage;
        evmc::bytes32 slotValue{};
        std::memcpy(slotValue.bytes, kV1.data(), sizeof(slotValue.bytes));
        contractStorage.emplace(evmc::bytes32{}, slotValue);
        auto const withheld = collectAccountStorageTrie(contractStorage).root;
        BOOST_REQUIRE_EQUAL(delta.newNodes.erase(withheld), 1);
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::scheduler_v1::ViewNodeStorage<ViewType> nodeStorage(view);
        bcos::task::syncWait(bcos::ledger::mpt::flushTrieNodes(nodeStorage, delta.newNodes));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    // Advance the committed head to block 1 (header row seeded directly) so genesis is a
    // historical height — executing a real block 1 would need the withheld storage sub-trie.
    seedCallGenesis(f.multiLayerStorage, makeHeaderAt(1, bcos::u256(1'000'000'000)));

    auto [err, receipt] =
        callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 0);
    BOOST_REQUIRE_MESSAGE(err != nullptr,
        "execution-stage node-missing historical call must fail loudly, not answer slot 0");
    BOOST_TEST_CONTEXT("err message: " << err->errorMessage())
    {
        BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
        // generic RPC-bound message; the missing-node detail is in the node log.
        BOOST_CHECK(err->errorMessage().find("storage fault") != std::string::npos);
    }
    BOOST_CHECK(receipt == nullptr);
}

/// A CORRUPT (undecodable) persisted root node: M5's existence probe passes (the row is there),
/// but the first trie decode throws MPTDecodeError — classified OpStorageFault either via the
/// storage poison ladder (fee-param stage) or classifyException's mpt tier
/// (ClassifyExceptionMapping), never a zero-state answer.
BOOST_AUTO_TEST_CASE(CallAtBlockCorruptTrieNodeIsStorageFault)
{
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    // Overwrite the root node row with bytes that are not a valid MPT node RLP (0xde claims a
    // 30-byte (0x1e) list payload that is not there).
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::storage::Entry e;
        e.set(bcos::bytes{0xde, 0xad, 0xbe, 0xef});
        bcos::task::syncWait(bcos::storage2::writeOne(
            view, bcos::storage2::mptNodeStateKey(genesisRoot), std::move(e)));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    // Advance the committed head to block 1 (header row seeded directly) so genesis is a
    // historical height.
    seedCallGenesis(f.multiLayerStorage, makeHeaderAt(1, bcos::u256(1'000'000'000)));

    auto [err, receipt] = callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0)), 0);
    BOOST_REQUIRE_MESSAGE(err != nullptr,
        "corrupt-root historical call must fail loudly, not decode garbage as an empty trie");
    BOOST_TEST_CONTEXT("err message: " << err->errorMessage())
    {
        BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
        BOOST_CHECK(err->errorMessage().find("storage fault") != std::string::npos);
    }
    BOOST_CHECK(receipt == nullptr);
}

/// The latest-path poison tripwire (coCallLatest shares coCallOnView with the historical
/// path): the latest call is served through the committed MPT, so a CORRUPT (undecodable)
/// persisted root node poisons the executor's storage guard at the first trie walk,
/// the sharedError check throws, and call()'s catch returns OpStorageFault ("storage fault")
/// instead of a status-ok receipt on zero values.
BOOST_AUTO_TEST_CASE(CallLatestStorageReadFaultFailsLoudly)
{
    const bcos::Address kContract{"0x3000000000000000000000000000000000000000"};
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    seedContractWithSlot(f.multiLayerStorage, kContract,
        bcos::h256{"0x00000000000000000000000000000000000000000000000000000000000000a1"},
        f.hashImpl);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    // Overwrite the root node row with bytes that are not a valid MPT node RLP (same corruption
    // shape as CallAtBlockCorruptTrieNodeIsStorageFault): the row EXISTS, so the M5 existence
    // probe passes and the decode fault surfaces on the first trie walk.
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::storage::Entry e;
        e.set(bcos::bytes{0xde, 0xad, 0xbe, 0xef});
        bcos::task::syncWait(bcos::storage2::writeOne(
            view, bcos::storage2::mptNodeStateKey(genesisRoot), std::move(e)));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    bcos::Error::Ptr err;
    bcos::protocol::TransactionReceipt::Ptr receipt;
    bool called = false;
    f.scheduler->call(buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract),
        [&](bcos::Error::Ptr e, bcos::protocol::TransactionReceipt::Ptr r) {
            called = true;
            err = std::move(e);
            receipt = std::move(r);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(
        err != nullptr, "latest call on a corrupt slot must fail loudly, not return slot 0 = 0");
    BOOST_TEST_CONTEXT("err message: " << err->errorMessage())
    {
        // call() no longer has a dedicated OpStorageError clause — the fault
        // classifies as OpStorageFault ("storage fault") exactly like callAtBlock, so latest
        // and historical calls report the same node-local fault identically.
        BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
        BOOST_CHECK(err->errorMessage().find("storage fault") != std::string::npos);
    }
    BOOST_CHECK(receipt == nullptr);
}

/// The end-to-end ③+①a case: genesis + three blocks committed through the real OpScheduler
/// (①a incremental buildAndCollect computes each block's stateRoot from its delta and flushes
/// the new trie nodes), then historical calls at each height against a contract whose slot 0
/// changes in block 2 (a setter deposit):
/// - the contract's getter (SLOAD slot 0 → RETURN) answers V1 at blocks 0/1 and V2 at
/// blocks 2/3 — the receipt output IS the stored value at the pinned root, so a wrong
/// (latest-state) read flips the bytes, not just a status code;
/// - each height's call answers with ITS header's fee context (egp == baseFee@N);
/// - block 0 (genesis) is queryable through its persisted genesis trie.
/// (A balance-based discriminator is impossible here: the call path runs opValidate with
/// skipBalanceCheck=true, so an absent-at-N account does not fail validation.)
BOOST_AUTO_TEST_CASE(CallAtBlockServesEachHeightWithOpSemantics)
{
    const bcos::Address kContract{"0x3000000000000000000000000000000000000000"};
    const bcos::h256 kV1{"0x00000000000000000000000000000000000000000000000000000000000000a1"};
    const bcos::h256 kV2{"0x00000000000000000000000000000000000000000000000000000000000000b2"};
    auto outputIs = [](bcos::protocol::TransactionReceipt::Ptr const& receipt,
                        bcos::h256 const& expected) {
        auto const out = receipt->output();
        bcos::bytes const outBytes(out.begin(), out.end());
        bcos::bytes const expectedBytes(expected.data(), expected.data() + bcos::h256::SIZE);
        return outBytes == expectedBytes;
    };

    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    seedContractWithSlot(f.multiLayerStorage, kContract, kV1, f.hashImpl);

    // Scenario-B genesis: persist the genesis trie nodes and stamp the root on the header
    // (production: Ledger::buildGenesisBlock's Ethereum-lane (executor_version >= 2) import).
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    // Block 1 (baseFee 1e9): deposit + eip1559 transfer. Block 2 (baseFee 2e9) carries a
    // SETTER deposit flipping slot 0 to V2 inside the block delta (①a forbids out-of-band
    // writes), block 3 (baseFee 3e9) makes block 2 a HISTORICAL height.
    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    bcos::bytes setterEnv = makeSetterDepositEnvelope(kContract, kV2);
    driveOpBlock(f, makeHeaderAt(1, bcos::u256(1'000'000'000)), {depEnv, eipEnvBytes});
    driveOpBlock(f, makeHeaderAt(2, bcos::u256(2'000'000'000)), {depEnv, setterEnv});
    driveOpBlock(f, makeHeaderAt(3, bcos::u256(3'000'000'000)), {depEnv});

    // Block 0 (genesis): the contract is in the genesis trie with slot=V1. Note blocks 0 and 1
    // expose the SAME observables here (V1, baseFee 1e9) — block 0's discriminating power comes
    // from err==nullptr while being a NON-latest height served through the genesis trie, not
    // from a distinct value.
    {
        auto [err, receipt] =
            callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 0);
        BOOST_REQUIRE_MESSAGE(
            err == nullptr, "genesis historical call failed: " << (err ? err->errorMessage() : ""));
        BOOST_REQUIRE(receipt != nullptr);
        BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
        BOOST_CHECK_MESSAGE(outputIs(receipt, kV1), "genesis call must read slot=V1");
        const auto egp = bcos::u256(std::string(receipt->effectiveGasPrice()));
        BOOST_CHECK_MESSAGE(egp == bcos::u256(1'000'000'000),
            "genesis call must see the genesis header baseFee, got " << egp);
    }

    // Block 1: still V1 (the setter deposit rides block 2, not block 1).
    {
        auto [err, receipt] =
            callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 1);
        BOOST_REQUIRE_MESSAGE(
            err == nullptr, "block-1 historical call failed: " << (err ? err->errorMessage() : ""));
        BOOST_REQUIRE(receipt != nullptr);
        BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
        BOOST_CHECK_MESSAGE(outputIs(receipt, kV1),
            "block-1 call must read slot=V1 (the setter deposit lands in block 2)");
        const auto egp = bcos::u256(std::string(receipt->effectiveGasPrice()));
        BOOST_CHECK_MESSAGE(egp == bcos::u256(1'000'000'000),
            "block-1 call must see block 1's baseFee, got " << egp);
    }

    // Block 2: V2 through the block-2 MPT (block 3 is the latest, so this is a genuinely
    // historical height — the read resolved along block 2's persisted trie nodes).
    {
        auto [err, receipt] =
            callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 2);
        BOOST_REQUIRE_MESSAGE(
            err == nullptr, "block-2 historical call failed: " << (err ? err->errorMessage() : ""));
        BOOST_REQUIRE(receipt != nullptr);
        BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
        BOOST_CHECK_MESSAGE(outputIs(receipt, kV2), "block-2 call must read slot=V2");
        const auto egp = bcos::u256(std::string(receipt->effectiveGasPrice()));
        BOOST_CHECK_MESSAGE(egp == bcos::u256(2'000'000'000),
            "block-2 call must see block 2's baseFee, got " << egp);
    }

    // Block 3 IS the latest: the same committed-MPT path serves V2 from block 3's trie, with
    // block 3's own baseFee (3e9) as the fee context.
    {
        auto [err, receipt] =
            callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 3);
        BOOST_REQUIRE_MESSAGE(
            err == nullptr, "block-3 (latest) call failed: " << (err ? err->errorMessage() : ""));
        BOOST_REQUIRE(receipt != nullptr);
        BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
        BOOST_CHECK_MESSAGE(outputIs(receipt, kV2), "latest call must read slot=V2");
        const auto egp = bcos::u256(std::string(receipt->effectiveGasPrice()));
        BOOST_CHECK_MESSAGE(egp == bcos::u256(3'000'000'000),
            "latest call must see block 3's baseFee, got " << egp);
    }
}

// ── ①a incremental MPT cross-check ───────────────────────────────────────────────────

/// The ⑤ loud-halt half of the ①a contract (BaselineScheduler.h:505-519 shape): a chain that
/// committed blocks BEFORE trie-node persistence existed has a non-zero parent root with zero
/// "/mpt/" rows — buildAndCollect must throw, wrapped as OpStorageError naming the cause ("no
/// persisted trie nodes"), classified OpStorageFault. Rebuilding over an empty trie instead
/// would fork the stateRoot away from the announced header; halting is the intended behaviour.
BOOST_AUTO_TEST_CASE(ExecuteFailsLoudlyWhenParentTrieNodesMissing)
{
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);

    // The pre-persistence shape, seeded directly (executing block 1 through the scheduler would
    // persist its trie nodes — the OP lane builds the complete MPT from genesis): block 1 is
    // the committed tip with a NON-zero state root and zero "/mpt/" rows.
    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto block1Header = makeHeaderAt(1, bcos::u256(1'000'000'000));
    block1Header->setStateRoot(
        bcos::h256{"0x1111111111111111111111111111111111111111111111111111111111111111"});
    seedCallGenesis(f.multiLayerStorage, block1Header);

    // Block 2 via a custom driver (driveOpBlock REQUIREs success): the probe still succeeds
    // (incrementalRoot=false → finalize's full rebuild over the probe view, no parent-trie
    // reads), but the canonical executeBlock must die at
    // ⑤ — buildAndCollect finds no persisted nodes under block 1's root.
    auto header = makeHeaderAt(2, bcos::u256(2'000'000'000));
    auto view = f.multiLayerStorage.finalizedView();
    view.newMutable();
    auto const result = runExecutionProbe(f, view, *header, {depEnv}, /*incrementalRoot=*/false);
    BOOST_REQUIRE_EQUAL(result.receipts.size(), 1);
    fillAnnouncedHeader(header, result);
    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(header);
    auto fiscoTx = buildFiscoTx(depEnv, f.hashImpl);
    BOOST_REQUIRE(fiscoTx != nullptr);
    block->appendTransaction(fiscoTx);

    bcos::Error::Ptr err;
    bool called = false;
    f.scheduler->executeBlock(
        block, /*verify=*/true, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr, bool) {
            called = true;
            err = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(err != nullptr,
        "a missing parent trie must halt the next block loudly, not rebuild over an "
        "empty trie");
    BOOST_TEST_CONTEXT("err message: " << err->errorMessage())
    {
        BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::OpStorageFault);
        BOOST_CHECK(err->errorMessage().find("no persisted trie nodes") != std::string::npos);
    }
}

/// The OP seal path applies the shared receipt-field policy: finalizeOpBlockResult calls
/// protocol::normalizeReceipts before sealOpBlock, so an OP receipt carries a real
/// transactionIndex and logIndex (the cumulative log count), matching the engine/PBFT paths.
/// Pins the kyonRay round-3 F1 gap — the OP path previously set neither logIndex nor a shared
/// bloom policy, and eth_getLogs reported logIndex 0x0 for every OP log.
BOOST_AUTO_TEST_CASE(finalizeOpBlockResultNormalizesReceiptIndices)
{
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader());

    // Contract whose single LOG1 emits one log each call:
    //   PUSH1 0 (memStart) PUSH1 0 (memSize) PUSH1 0 (topic) LOG1 STOP
    const bcos::Address kLogContract{"0x3000000000000000000000000000000000000001"};
    {
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::ledger::account::EVMAccount account(
            view, kLogContract, bcos::ledger::account::AddressTableMode::Hex);
        bcos::task::syncWait(account.create());
        bcos::bytes const code{0x60, 0x00, 0x60, 0x00, 0x60, 0x00, 0xa1, 0x00};
        bcos::task::syncWait(account.setCode(code, {}, f.hashImpl->hash(code)));
        bcos::task::syncWait(account.setNonce("0"));
        bcos::task::syncWait(account.setBalance(bcos::u256(0)));
        bcos::test::finalizeTreeLayer(f.multiLayerStorage, view);
    }

    auto makeLogDeposit = [&](evmc::bytes32 source) {
        auto dep = makeDeposit();
        dep.sourceHash = source;
        evmc::address to{};
        std::memcpy(to.bytes, kLogContract.data(), sizeof(to.bytes));
        dep.to = to;
        dep.data = {};
        return opeth::encodeOpEthDepositEnvelope(dep);
    };
    auto const l1 =
        opeth::encodeOpEthDepositEnvelope(makeDeposit());  // L1 attributes, emits no log
    auto const log1 =
        makeLogDeposit(0xa1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1a1_bytes32);
    auto const log2 =
        makeLogDeposit(0xb2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2b2_bytes32);

    auto header = makeHeaderAt(1, bcos::u256(1'000'000'000));
    auto view = f.multiLayerStorage.finalizedView();
    view.newMutable();
    // Receipts-only case: the genesis header above carries the zero root and no trie nodes —
    // the incremental parent-root build would not resolve, and the root value is unused here.
    auto const result =
        runExecutionProbe(f, view, *header, {l1, log1, log2}, /*incrementalRoot=*/false);

    BOOST_REQUIRE_EQUAL(result.receipts.size(), 3);
    BOOST_REQUIRE_EQUAL(result.receipts[1]->logEntries().size(), 1);
    BOOST_REQUIRE_EQUAL(result.receipts[2]->logEntries().size(), 1);
    // L1 attributes emits no log; each log-contract deposit emits one.
    BOOST_CHECK_EQUAL(result.receipts[0]->logIndex(), 0);
    BOOST_CHECK_EQUAL(result.receipts[1]->logIndex(), 0);
    BOOST_CHECK_EQUAL(result.receipts[2]->logIndex(), 1);
    BOOST_CHECK_EQUAL(result.receipts[0]->transactionIndex(), 0);
    BOOST_CHECK_EQUAL(result.receipts[1]->transactionIndex(), 1);
    BOOST_CHECK_EQUAL(result.receipts[2]->transactionIndex(), 2);
    // normalizeReceipts recomputes every bloom from logEntries: 256 bytes, non-empty for a log.
    BOOST_CHECK_EQUAL(result.receipts[2]->logsBloom().size(), 256);
}

/// The ①a gate (design §7): on a chain where EVERY state change flows through a committed
/// block, the incremental build (MPTBuilder::buildAndCollect over the block's delta layer,
/// parent root = previous header's stateRoot) must reproduce the full rebuild's root
/// byte-for-byte — otherwise switching OpScheduler to the incremental root would break the
/// verify-time six-field comparison against op-geth. Two independent checks per block:
/// the in-execute full-rebuild cross-check (setCrossCheckIncrementalRoot — the true
/// whole-state rebuild: a scratch-copy of every visible flat row, rebuilt from the
/// empty root) and a second manual
/// buildAndCollect over the probe view compared against the probe's own incremental root
/// (runExecutionProbe). This exercises the riskiest OP write shapes against the scanner's
/// classification rules:
/// - block 1: plain deposit + eip1559 transfer (balance/nonce updates);
/// - block 2: a deposit with mint>0 (mint write shape) and a CREATE deposit (to=nullopt —
/// the new account's s_code_binary row is the content-addressed bypass the scanner must
/// classify, not choke on);
/// - block 3: a setter deposit writing ZERO over the genesis-seeded slot 0 — the
/// slot-tombstone (delete) shape, where incremental/full divergence would hide.
/// Any UnknownAccountRowField / UnexpectedBCOSFieldInL2 surfaces here as a thrown exception.
/// Note the chain deliberately avoids out-of-band flat writes (no overwriteSlot): the
/// incremental contract requires the block delta to be the ONLY change since the parent.
BOOST_AUTO_TEST_CASE(IncrementalMPTRootMatchesFullRebuild)
{
    Fixture f;
    // drive execute()'s ①a path with the full-rebuild cross-check ENABLED (the
    // scheduler-side branch in OpScheduler.h — scratch-copy full rebuild from the
    // empty root, divergence throw). Default off means nothing else exercises it;
    // the blocks below then assert both that the branch runs and that the
    // incremental root matches.
    f.scheduler->setCrossCheckIncrementalRoot(true);
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    const bcos::Address kContract{"0x3000000000000000000000000000000000000000"};
    seedContractWithSlot(f.multiLayerStorage, kContract,
        bcos::h256{"0x00000000000000000000000000000000000000000000000000000000000000a1"},
        f.hashImpl);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());

    // mint>0 deposit: exercises the mint-balance write shape.
    auto mintDep = makeDeposit();
    mintDep.sourceHash = 0x1111111111111111111111111111111111111111111111111111111111111111_bytes32;
    mintDep.mint = bcos::u256{0xdeaf};
    bcos::bytes mintEnv = opeth::encodeOpEthDepositEnvelope(mintDep);

    // CREATE deposit (to=nullopt): writes a new account + its s_code_binary row.
    // initcode: CODECOPY 1 byte from offset 12, RETURN it — runtime is the single byte 0x2a.
    auto createDep = makeDeposit();
    createDep.sourceHash =
        0x2222222222222222222222222222222222222222222222222222222222222222_bytes32;
    createDep.to = std::nullopt;
    auto const initcode = evmc::from_hex("0x6001600c60003960016000f32a").value();
    createDep.data = bcos::bytes(initcode.begin(), initcode.end());
    bcos::bytes createEnv = opeth::encodeOpEthDepositEnvelope(createDep);

    // Tombstone deposit: SSTORE 0 over the genesis-seeded slot 0 (0xa1) — the delete shape.
    bcos::bytes tombstoneEnv = makeSetterDepositEnvelope(kContract, bcos::h256{});

    bcos::h256 parentRoot = genesisRoot;
    const std::vector<std::pair<bcos::protocol::BlockNumber, std::vector<bcos::bytes>>> blocks{
        {1, {depEnv, eipEnvBytes}},
        {2, {mintEnv, createEnv}},
        {3, {tombstoneEnv}},
    };
    for (auto const& [number, rawTxBytes] : blocks)
    {
        auto header = makeHeaderAt(number, bcos::u256(number) * 1'000'000'000);

        // Probe view: top mutable layer == exactly this block's delta, reads resolve to the
        // committed parent — the two buildAndCollect preconditions (MPTBuilder.h:380-395).
        // Discarded after the check; the chain itself advances through driveOpBlock below.
        auto view = f.multiLayerStorage.finalizedView();
        view.newMutable();
        auto const result = runExecutionProbe(f, view, *header, rawTxBytes);
        auto const probeRoot = result.stateRoot;
        BOOST_REQUIRE(probeRoot != bcos::h256{});
        // Positive anchor: every probe tx must be a SUCCESS — the root comparison
        // below is only meaningful on a healthy block; a silently-reverted probe tx would still
        // produce a matching root and mask a real divergence. (FISCO receipt status: 0 =
        // success.)
        BOOST_REQUIRE_EQUAL(result.receipts.size(), rawTxBytes.size());
        for (auto const& r : result.receipts)
            BOOST_REQUIRE_MESSAGE(
                r->status() == 0, "block " << number << " probe tx reverted (status " << r->status()
                                           << ") — the root comparison would be vacuous");

        bcos::ledger::mpt::MPTDeltaLayer delta;
        try
        {
            bcos::scheduler_v1::ViewNodeStorage<ViewType> nodeStorage(view);
            delta = bcos::task::syncWait(
                bcos::ledger::mpt::buildAndCollect(nodeStorage, parentRoot, view,
                    /*l2Mode=*/true, bcos::ledger::account::AddressTableMode::Hex));
        }
        catch (std::exception const& e)
        {
            BOOST_FAIL("buildAndCollect threw at block " << number << ": " << e.what());
        }
        // REQUIRE (not CHECK): on a mismatch the chain state is unrecoverable for the
        // remaining blocks — driveOpBlock would only add a second, redundant six-field
        // failure on top of this one.
        BOOST_REQUIRE_MESSAGE(delta.stateRoot == probeRoot,
            "block " << number << ": incremental root " << delta.stateRoot.hex()
                     << " != probe (full-rebuild) root " << probeRoot.hex());
        BOOST_CHECK_MESSAGE(!delta.newNodes.empty(),
            "block " << number << " touched accounts but produced no new trie nodes");

        // execute()'s ①a path commits the incremental root as the header's stateRoot, and
        // the six-field verify holds it equal to the probe's root — so the next block's
        // parent root is the value both builds just agreed on.
        parentRoot = probeRoot;
        driveOpBlock(f, header, rawTxBytes);
    }

    // Tombstone read-back: a historical call at block 3 (the tombstone block)
    // must answer ZERO for slot 0 through the block-3 MPT — the delete shape must have removed
    // the slot from the trie, not just from the flat state. Block 4 makes block 3 a historical
    // (non-latest) height so the read resolves along block 3's persisted nodes.
    driveOpBlock(f, makeHeaderAt(4, bcos::u256(4'000'000'000)), {depEnv});
    {
        auto [err, receipt] =
            callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 3);
        BOOST_REQUIRE_MESSAGE(
            err == nullptr, "block-3 historical call failed: " << (err ? err->errorMessage() : ""));
        BOOST_REQUIRE(receipt != nullptr);
        BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
        auto const out = receipt->output();
        bcos::bytes const outBytes(out.begin(), out.end());
        bcos::h256 const zeroH256{};
        bcos::bytes const zeroBytes(zeroH256.data(), zeroH256.data() + bcos::h256::SIZE);
        BOOST_CHECK_MESSAGE(outBytes == zeroBytes,
            "block-3 call must read the tombstoned slot as zero (trie-level delete shape)");
    }

    // Block-2 control: the block-3 zero above could equally be produced by a
    // wrong latest-state pass-through (the latest state has slot 0 deleted too). A block-2
    // call must still answer the pre-tombstone value — only the pinned block-2 trie has it.
    const bcos::h256 kPreTombstone{
        "0x00000000000000000000000000000000000000000000000000000000000000a1"};
    {
        auto [err, receipt] =
            callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 2);
        BOOST_REQUIRE_MESSAGE(
            err == nullptr, "block-2 historical call failed: " << (err ? err->errorMessage() : ""));
        BOOST_REQUIRE(receipt != nullptr);
        BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
        auto const out = receipt->output();
        bcos::bytes const outBytes(out.begin(), out.end());
        bcos::bytes const v1Bytes(kPreTombstone.data(), kPreTombstone.data() + bcos::h256::SIZE);
        BOOST_CHECK_MESSAGE(outBytes == v1Bytes,
            "block-2 call must read slot 0 as the pre-tombstone value (pinned historical trie, "
            "not a latest-state pass-through)");
    }
}

namespace
{
/// Deterministic corruption marker de.ad.00...00.<tag>: pins "this value differs" without
/// hand-counted hex literals, and names uniquely so rejections can assert the exact field.
bcos::h256 commitmentCorruption(unsigned char tag)
{
    bcos::h256 out{};
    out.data()[0] = 0xde;
    out.data()[1] = 0xad;
    out.data()[bcos::h256::SIZE - 1] = tag;
    return out;
}
}  // namespace

/// N2 regression: with verify=true, tampering exactly ONE back-filled commitment field on the
/// announced header must be rejected with OpConsensusRejected, naming that field
/// ("commitment mismatch on field <name>"). Exercises six discriminating rejections: five names
/// from mismatchedFieldOf's ordered chain (withdrawalsRoot is tampered in VALUE — presence stays
/// equal — so it hits the comparison arm after the dedicated presence gate passes) plus
/// blobGasUsed: the Isthmus seal carries the spec-fixed 0 from Ecotone on, so a non-zero
/// announcement mismatches the comparison (the finishExecute "must announce blobGasUsed=0" guard
/// remains as the fail-closed arm for a pre-Ecotone announcement, which the seal never engages).
BOOST_AUTO_TEST_CASE(VerifyRejectsMismatchedAnnouncedCommitments)
{
    using Mutator = void (*)(bcostars::protocol::BlockHeaderImpl&);
    struct Case
    {
        const char* fieldName;
        Mutator mutate;
        // Message fragment each rejection must contain; defaults would all be the commitment
        // prefix, but the blobGasUsed guard throws before any comparison happens.
        std::string expectedFragment;
    };
    Fixture f;
    // execute() builds the incremental MPT from the parent (genesis) root even when the
    // announcement is later rejected, so seed the scenario-B genesis before any block runs.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto commitmentMsg = [](const char* fieldName) {
        return std::string{"commitment mismatch on field "} + fieldName;
    };
    const std::vector<Case> cases{
        {"stateRoot",
            [](bcostars::protocol::BlockHeaderImpl& h) {
                h.setStateRoot(commitmentCorruption(0xa1));
            },
            {}},
        {"transactionsRoot",
            [](bcostars::protocol::BlockHeaderImpl& h) {
                h.setTxsRoot(commitmentCorruption(0xa2));
            },
            {}},
        {"receiptsRoot",
            [](bcostars::protocol::BlockHeaderImpl& h) {
                h.setReceiptsRoot(commitmentCorruption(0xa3));
            },
            {}},
        {"gasUsed", [](bcostars::protocol::BlockHeaderImpl& h) { h.setGasUsed(h.gasUsed() + 1); },
            {}},
        {"withdrawalsRoot",
            [](bcostars::protocol::BlockHeaderImpl& h) {
                h.setWithdrawalsRoot(commitmentCorruption(0xa4));
            },
            {}},
        {"blobGasUsed",
            [](bcostars::protocol::BlockHeaderImpl& h) { h.setBlobGasUsed(bcos::u256{7}); }, {}},
    };

    std::vector<bcos::bytes> const rawTxBytes{opeth::encodeOpEthDepositEnvelope(makeDeposit())};
    for (auto const& [fieldName, mutate, expectedFragment] : cases)
    {
        // Every execute below fails by construction, so nothing ever pushes a view or commits:
        // the committed parent state stays stable across iterations and the probe stays valid.
        auto announced = makeHeader();
        auto view = f.multiLayerStorage.forkCommitted();
        view.newMutable();
        auto const result = runExecutionProbe(f, view, *announced, rawTxBytes);
        BOOST_REQUIRE_EQUAL(result.receipts.size(), rawTxBytes.size());
        fillAnnouncedHeader(announced, result);  // true commitments back-filled...
        mutate(*announced);                      // ...then exactly one field corrupted

        auto cb = invokeExecute(f, assembleBlock(f, announced, rawTxBytes), /*verify=*/true);
        BOOST_CHECK_MESSAGE(
            cb.err != nullptr, fieldName << ": mismatched announcement must be rejected");
        if (cb.err == nullptr)
            continue;
        BOOST_CHECK_EQUAL(
            cb.err->errorCode(), (int)bcos::scheduler::SchedulerError::OpConsensusRejected);
        BOOST_CHECK_MESSAGE(cb.err->errorMessage().find(expectedFragment.empty() ?
                                                            commitmentMsg(fieldName) :
                                                            expectedFragment) != std::string::npos,
            fieldName << ": rejection must name the corrupt field, got: "
                      << cb.err->errorMessage());
    }
}

/// N1 regression: executedHeader must mirror the announced header's six Ethereum metadata
/// fields (coinbase/gasLimit/prevRandao/baseFee/excessBlobGas/parentBeaconBlockRoot).
/// populateBlockHeader copies only the 13 framework fields and the verify gate does not
/// compare these — without this pin, finishExecute silently returned factory defaults.
/// Optional presence is asserted too: a copied-absent value must stay absent, not zeroed.
BOOST_AUTO_TEST_CASE(ExecutedHeaderMirrorsAnnouncedEthMetadataFields)
{
    Fixture f;
    // Scenario-B genesis: block 1's incremental MPT build starts from the genesis root.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    std::vector<bcos::bytes> const rawTxBytes{opeth::encodeOpEthDepositEnvelope(makeDeposit())};

    auto announced = makeHeader();
    // De-default prevRandao/excessBlobGas so an unmirrored clone cannot pass by coinciding
    // with factory zero-values; the rest of makeHeader already carries distinctive payload.
    bcos::h256 wantPrevRandao{};
    std::memset(wantPrevRandao.data(), 0x10, bcos::h256::SIZE);
    bcos::u256 const wantExcessBlobGas{0x1234};
    announced->setPrevRandao(wantPrevRandao);
    announced->setExcessBlobGas(wantExcessBlobGas);

    auto cb = executeOpBlock(f, announced, rawTxBytes, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(cb.err == nullptr,
        "verify=true execute must succeed: " << (cb.err ? cb.err->errorMessage() : ""));
    BOOST_REQUIRE(cb.header != nullptr);

    const auto& executed = *cb.header;
    BOOST_CHECK_MESSAGE(
        executed.coinbase() == announced->coinbase(), "executed coinbase must mirror announced");
    BOOST_CHECK_MESSAGE(
        executed.gasLimit() == announced->gasLimit(), "executed gasLimit must mirror announced");
    BOOST_CHECK_MESSAGE(
        executed.prevRandao() == wantPrevRandao, "executed prevRandao must mirror announced");
    BOOST_REQUIRE_MESSAGE(executed.baseFee().has_value(), "baseFee presence must survive");
    BOOST_CHECK(*executed.baseFee() == *announced->baseFee());
    BOOST_REQUIRE_MESSAGE(
        executed.excessBlobGas().has_value(), "excessBlobGas presence must survive");
    BOOST_CHECK(*executed.excessBlobGas() == wantExcessBlobGas);
    BOOST_REQUIRE_MESSAGE(executed.parentBeaconBlockRoot().has_value(),
        "parentBeaconBlockRoot presence must survive");
    BOOST_CHECK(*executed.parentBeaconBlockRoot() == *announced->parentBeaconBlockRoot());
}

// adoptProbeAsPending: probe (verify=false) then adopt, no second execution.

namespace
{
/// Probe, adopt, and commit one block. Returns the executed header and the probe state root.
std::pair<bcos::protocol::BlockHeader::Ptr, bcos::h256> probeAdoptCommit(Fixture& f,
    std::shared_ptr<bcostars::protocol::BlockHeaderImpl> header,
    std::vector<bcos::bytes> const& rawTxBytes)
{
    linkParent(f, *header);
    auto view = probeViewFor(f, *header);
    auto const result = runExecutionProbe(f, view, *header, rawTxBytes);
    BOOST_REQUIRE_EQUAL(result.receipts.size(), rawTxBytes.size());
    fillAnnouncedHeader(header, result);
    rememberAnnounced(f, *header);
    auto block = assembleBlock(f, header, rawTxBytes);

    auto probeCb = invokeExecute(f, block, /*verify=*/false);
    BOOST_REQUIRE_MESSAGE(probeCb.err == nullptr,
        "probe executeBlock " << header->number()
                              << " failed: " << (probeCb.err ? probeCb.err->errorMessage() : ""));
    BOOST_REQUIRE(probeCb.header != nullptr);

    ExecuteCb adoptCb;
    bool called = false;
    f.scheduler->adoptProbeAsPending(
        block, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            adoptCb.err = std::move(e);
            adoptCb.header = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(adoptCb.err == nullptr,
        "adoptProbeAsPending " << header->number()
                               << " failed: " << (adoptCb.err ? adoptCb.err->errorMessage() : ""));
    BOOST_REQUIRE(adoptCb.header != nullptr);
    BOOST_REQUIRE_MESSAGE(adoptCb.header->stateRoot() == result.stateRoot,
        "adopted header stateRoot " << adoptCb.header->stateRoot().hex()
                                    << " must equal the probe's full-rebuild root "
                                    << result.stateRoot.hex());

    bcos::Error::Ptr commitErr;
    called = false;
    f.scheduler->commitBlock(
        adoptCb.header, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) {
            called = true;
            commitErr = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(commitErr == nullptr,
        "commitBlock " << header->number()
                       << " failed: " << (commitErr ? commitErr->errorMessage() : ""));
    // Admit keeps the block in the window; the cases below read the backend, so finalize.
    finalizeOpBlock(f, *header);
    return {std::move(adoptCb.header), result.stateRoot};
}

/// After adopt+commit, the block's root trie node must be in committed storage.
void requireCommittedRootNodeRow(Fixture& f, bcos::h256 const& stateRoot, int number)
{
    auto view = f.multiLayerStorage.finalizedView();
    auto nodeRow = bcos::task::syncWait(
        bcos::storage2::readOne(view, bcos::storage2::mptNodeStateKey(stateRoot)));
    BOOST_REQUIRE_MESSAGE(nodeRow.has_value(),
        "block " << number
                 << "'s adopted probe must persist trie nodes into committed storage "
                    "(root node row missing for stateRoot "
                 << stateRoot.hex() << " — persistTrieNodes was likely re-coupled to verify)");
}
}  // namespace

// Consecutive adopt+commit blocks keep trie nodes so a historical call at block 1 still works.
BOOST_AUTO_TEST_CASE(adoptPreservesTriePersistenceForNextBlock)
{
    const bcos::Address kContract{"0x3000000000000000000000000000000000000000"};
    const bcos::h256 kV1{"0x00000000000000000000000000000000000000000000000000000000000000a1"};
    const bcos::h256 kV2{"0x00000000000000000000000000000000000000000000000000000000000000b2"};

    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    seedContractWithSlot(f.multiLayerStorage, kContract, kV1, f.hashImpl);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    auto depEnv = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto eipEvmcBytes = evmc::from_hex(kEip1559EnvelopeHex).value();
    bcos::bytes eipEnvBytes(eipEvmcBytes.begin(), eipEvmcBytes.end());
    bcos::bytes setterEnv = makeSetterDepositEnvelope(kContract, kV2);

    // Block 1.
    auto [block1Header, block1Root] =
        probeAdoptCommit(f, makeHeaderAt(1, bcos::u256(1'000'000'000)), {depEnv, eipEnvBytes});
    BOOST_CHECK_EQUAL(block1Header->number(), 1);
    BOOST_CHECK_MESSAGE(block1Root != bcos::h256{}, "block 1 must have a non-zero state root");
    requireCommittedRootNodeRow(f, block1Root, 1);

    auto [block2Header, block2Root] =
        probeAdoptCommit(f, makeHeaderAt(2, bcos::u256(2'000'000'000)), {depEnv, setterEnv});
    BOOST_CHECK_EQUAL(block2Header->number(), 2);
    BOOST_CHECK_MESSAGE(block2Root != block1Root,
        "block 2 must advance the state root (the setter deposit changed slot 0)");
    requireCommittedRootNodeRow(f, block2Root, 2);

    auto [err, receipt] =
        callAt(f, buildWeb3Tx(bcos::u256(30'000'000'000ULL), bcos::u256(0), kContract), 1);
    BOOST_REQUIRE_MESSAGE(err == nullptr,
        "historical call at block 1 must be served through its persisted trie, got: "
            << (err ? err->errorMessage() : ""));
    BOOST_REQUIRE(receipt != nullptr);
    BOOST_CHECK_EQUAL(receipt->status(), 0);  // FISCO receipt status: 0 = success
    auto const out = receipt->output();
    bcos::bytes const outBytes(out.begin(), out.end());
    bcos::bytes const v1Bytes(kV1.data(), kV1.data() + bcos::h256::SIZE);
    BOOST_CHECK_MESSAGE(outBytes == v1Bytes, "block-1 call must read slot=V1");
}

BOOST_AUTO_TEST_CASE(adoptRejectsWithoutRetainedProbe)
{
    Fixture f;
    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(makeHeader());

    bcos::Error::Ptr err;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->adoptProbeAsPending(
        block, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            err = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(err != nullptr,
        "adopt without a retained probe must be refused, not fabricate a pending block");
    BOOST_TEST_CONTEXT("err message: " << err->errorMessage())
    {
        BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::UnknownError);
        BOOST_CHECK(err->errorMessage().find("adoptProbeAsPending: no retained probe") !=
                    std::string::npos);
    }
    BOOST_CHECK(executedHeader == nullptr);
}

BOOST_AUTO_TEST_CASE(verifyTrueClearsRetainedProbe)
{
    Fixture f;
    // Scenario-B genesis: block 1's incremental MPT build starts from the genesis root.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto depEnv = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    auto probe = executeOpBlock(f, makeHeader(), {depEnv}, /*verify=*/false);
    BOOST_REQUIRE_MESSAGE(
        probe.err == nullptr, "probe: " << (probe.err ? probe.err->errorMessage() : ""));
    auto verified = executeOpBlock(f, makeHeader(), {depEnv}, /*verify=*/true);
    BOOST_REQUIRE_MESSAGE(verified.err == nullptr,
        "verify=true: " << (verified.err ? verified.err->errorMessage() : ""));

    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(makeHeader());
    bcos::Error::Ptr err;
    bool called = false;
    f.scheduler->adoptProbeAsPending(
        block, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr, bool) {
            called = true;
            err = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE(err != nullptr);
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::UnknownError);
    BOOST_CHECK(
        err->errorMessage().find("adoptProbeAsPending: no retained probe") != std::string::npos);
}

BOOST_AUTO_TEST_CASE(adoptRejectsCommitmentMismatch)
{
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    std::vector<bcos::bytes> const rawTxBytes{opeth::encodeOpEthDepositEnvelope(makeDeposit())};

    auto header = makeHeaderAt(1, bcos::u256(1'000'000'000));
    {
        auto view = f.multiLayerStorage.forkCommitted();
        view.newMutable();
        auto const result = runExecutionProbe(f, view, *header, rawTxBytes);
        BOOST_REQUIRE_EQUAL(result.receipts.size(), rawTxBytes.size());
        fillAnnouncedHeader(header, result);
    }
    header->setStateRoot(commitmentCorruption(0xb7));

    auto block = assembleBlock(f, header, rawTxBytes);
    auto probeCb = invokeExecute(f, block, /*verify=*/false);
    BOOST_REQUIRE_MESSAGE(probeCb.err == nullptr,
        "probe executeBlock failed: " << (probeCb.err ? probeCb.err->errorMessage() : ""));

    bcos::Error::Ptr err;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->adoptProbeAsPending(
        block, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            err = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(
        err != nullptr, "adopt with a divergent announced commitment must be refused");
    BOOST_TEST_CONTEXT("err message: " << err->errorMessage())
    {
        BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::UnknownError);
        BOOST_CHECK(err->errorMessage().find(
                        "adoptProbeAsPending: commitment mismatch on field stateRoot") !=
                    std::string::npos);
    }
    BOOST_CHECK(executedHeader == nullptr);
}

BOOST_AUTO_TEST_CASE(adoptRejectsHashMismatchWhenCommitmentsMatch)
{
    Fixture f;
    fundCallAccount(f.multiLayerStorage, kCallSender, f.hashImpl, bcos::u256(1) << 200);
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));

    std::vector<bcos::bytes> const rawTxBytes{opeth::encodeOpEthDepositEnvelope(makeDeposit())};

    auto header = makeHeaderAt(1, bcos::u256(1'000'000'000));
    {
        auto view = f.multiLayerStorage.forkCommitted();
        view.newMutable();
        auto const result = runExecutionProbe(f, view, *header, rawTxBytes);
        BOOST_REQUIRE_EQUAL(result.receipts.size(), rawTxBytes.size());
        fillAnnouncedHeader(header, result);
    }

    auto probeBlock = assembleBlock(f, header, rawTxBytes);
    auto probeCb = invokeExecute(f, probeBlock, /*verify=*/false);
    BOOST_REQUIRE_MESSAGE(probeCb.err == nullptr,
        "probe executeBlock failed: " << (probeCb.err ? probeCb.err->errorMessage() : ""));

    // Timestamp is outside headerCommitments; changing it after the probe keeps
    // commitment equality and must still fail the hash-identity gate.
    header->setTimestamp(header->timestamp() + 1000);
    auto adoptBlock = assembleBlock(f, header, rawTxBytes);

    bcos::Error::Ptr err;
    bool called = false;
    f.scheduler->adoptProbeAsPending(
        adoptBlock, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr, bool) {
            called = true;
            err = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(err != nullptr, "adopt with a hash-only divergence must be refused");
    BOOST_CHECK_EQUAL(err->errorCode(), (int)bcos::scheduler::SchedulerError::UnknownError);
    BOOST_CHECK(
        err->errorMessage().find("executed header hash does not match") != std::string::npos);
}

/// Pins the OpScheduler half of the delegate-concurrency rationale (OpEngineService.h):
/// a commitBlock whose pending was dropped by a reset carries the
/// bcos::engine::OpPendingDropped tag ("Unexpected empty results!") — and reports
/// UnknownError, never OpConsensusRejected.
/// The tag is what the engine's re-execution fall-through keys on, because the code
/// cannot carry it: classifyException's catch-all returns UnknownError for every
/// unclassified commit fault, so a code test cannot separate a dropped pending from a
/// storage fault. mapDelegateError answers -32603 for this shape and consensus-INVALID
/// only for OpConsensusRejected, so a change here would silently flip a concurrent-reset
/// commit from "internal error, sequencer retries" into "consensus INVALID for a valid
/// payload" — or, losing the tag, into a hard error where a retry belongs.
BOOST_AUTO_TEST_CASE(CommitAfterResetReportsOpPendingDroppedNotUnknownError)
{
    Fixture f;
    // Scenario-B genesis: block 1's incremental MPT build starts from the genesis root.
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto depTx = makeDeposit();
    bcos::bytes depEnv = opeth::encodeOpEthDepositEnvelope(depTx);
    auto header = makeHeader();

    auto viewA = f.multiLayerStorage.finalizedView();
    viewA.newMutable();
    opeth::OpEthExecuteBlockResult resultA = runExecutionProbe(f, viewA, *header, {depEnv});
    BOOST_REQUIRE_EQUAL(resultA.receipts.size(), 1U);
    fillAnnouncedHeader(header, resultA);

    auto block = f.blockFactory->createBlock();
    block->setBlockHeader(header);
    auto depFiscoTx = buildFiscoTx(depEnv, f.hashImpl);
    BOOST_REQUIRE(depFiscoTx != nullptr);
    block->appendTransaction(depFiscoTx);

    bcos::Error::Ptr execErr;
    bcos::protocol::BlockHeader::Ptr executedHeader;
    bool called = false;
    f.scheduler->executeBlock(
        block, /*verify=*/true, [&](bcos::Error::Ptr e, bcos::protocol::BlockHeader::Ptr h, bool) {
            called = true;
            execErr = std::move(e);
            executedHeader = std::move(h);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE_MESSAGE(
        execErr == nullptr, "executeBlock failed: " << (execErr ? execErr->errorMessage() : ""));
    BOOST_REQUIRE(executedHeader != nullptr);

    // Drop the pending the way a concurrent reset would (reset takes all three mutexes and
    // discards any uncommitted pending block).
    f.scheduler->reset([](bcos::Error::Ptr) {});

    bcos::Error::Ptr commitErr;
    called = false;
    f.scheduler->commitBlock(
        executedHeader, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) {
            called = true;
            commitErr = std::move(e);
        });
    BOOST_REQUIRE(called);
    BOOST_REQUIRE(commitErr != nullptr);
    // The tag, not the code, is the discriminator the engine keys on.
    BOOST_CHECK(boost::get_error_info<bcos::engine::OpPendingDropped>(*commitErr) != nullptr);
    BOOST_CHECK_NE(commitErr->errorCode(),
        static_cast<int>(bcos::scheduler::SchedulerError::OpConsensusRejected));
    // The code stays in the catch-all bucket — that is exactly why the tag has to exist.
    BOOST_CHECK_EQUAL(
        commitErr->errorCode(), static_cast<int>(bcos::scheduler::SchedulerError::UnknownError));
    BOOST_CHECK(commitErr->errorMessage().find("Unexpected empty results") != std::string::npos);
}

// Regression tests for PR #5659 review fixes:
// - F4c: O(1) idempotent coAdmit via m_windowByExecutedHash + cleanup on finalize
// - F4d: multi-block finalizeUpTo fires blockNumberNotifier for each merged block in ascending
// order
// - F5: OpScheduler::stop() releases captured callback references
// - F6: m_staged is capped at 16 even under default unfinalizedWindow=1024, and coAdmit cleans
//   up m_staged on non-capacity errors
// - F8d: WindowBlockView::ledgerAt throws std::out_of_range when height > number
BOOST_AUTO_TEST_CASE(WindowHardeningStopStageCapBatchNotifyAndBounds)
{
    Fixture f;  // default unfinalizedWindow = 1024 (m_windowCapacity = 2048, m_stagedCapacity = 16)
    auto const genesisRoot = computeAndPersistGenesisTrie(f.multiLayerStorage);
    seedCallGenesis(f.multiLayerStorage, makeCallGenesisHeader(genesisRoot));
    auto const deposit = opeth::encodeOpEthDepositEnvelope(makeDeposit());
    driveOpBlock(f, makeHeader(), {deposit});

    // F6a: staging 17 distinct blocks at height 2 evicts the lowest-hash entry even though
    // m_windowCapacity is 2048.
    std::vector<std::pair<bcos::crypto::HashType, bcos::protocol::BlockHeader::Ptr>> staged;
    staged.reserve(17);
    for (uint8_t i = 1; i <= 17; ++i)
    {
        evmc::bytes32 src{};
        src.bytes[31] = i;
        auto out = executeOpBlock(
            f, makeHeaderAt(2, bcos::u256(2'000'000'000)), {depositEnvWithSource(src)}, true);
        BOOST_REQUIRE_MESSAGE(out.err == nullptr, (out.err ? out.err->errorMessage() : ""));
        staged.emplace_back(f.announcedHashAt.at(2), std::move(out.header));
    }
    auto minIt = std::min_element(staged.begin(), staged.end(),
        [](auto const& lhs, auto const& rhs) { return lhs.first < rhs.first; });
    {
        bcos::Error::Ptr err;
        f.scheduler->commitBlock(
            minIt->second, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { err = e; });
        BOOST_REQUIRE(err != nullptr);
        BOOST_CHECK(boost::get_error_info<bcos::engine::OpPendingDropped>(*err) != nullptr);
    }

    // Pick a surviving stage at height 2, admit it, verify idempotent resend (F4c) and ledgerAt
    // out_of_range guard (F8d).
    auto winner = (minIt == staged.begin()) ? staged[1] : staged[0];
    commitOpBlock(f, winner.second);
    {
        bcos::Error::Ptr dupErr;
        f.scheduler->commitBlock(winner.second,
            [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { dupErr = e; });
        BOOST_CHECK(dupErr == nullptr);
    }
    {
        auto wbv = bcos::task::syncWait(f.scheduler->windowBlockView(winner.first));
        BOOST_REQUIRE(wbv.has_value());
        BOOST_CHECK_THROW(wbv->ledgerAt(3), std::out_of_range);
    }

    // Admit blocks 3 and 4 on top of winner; pick a surviving side sibling at height 2 that is
    // distinct from both minIt (evicted) and winner (admitted).
    auto sideIt = std::find_if(staged.begin(), staged.end(), [&](auto const& entry) {
        return entry.first != minIt->first && entry.first != winner.first;
    });
    BOOST_REQUIRE(sideIt != staged.end());
    auto const side = *sideIt;
    f.announcedHashAt[2] = winner.first;
    auto b3 = executeOpBlock(f, makeHeaderAt(3, bcos::u256(2'000'000'000)), {deposit}, true);
    BOOST_REQUIRE(b3.err == nullptr);
    commitOpBlock(f, b3.header);
    auto b4 = executeOpBlock(f, makeHeaderAt(4, bcos::u256(2'000'000'000)), {deposit}, true);
    BOOST_REQUIRE(b4.err == nullptr);
    commitOpBlock(f, b4.header);
    auto const h4 = f.announcedHashAt.at(4);

    // F4d: multi-block finalizeUpTo fires blockNumberNotifier for every merged block in ascending
    // order (2, 3, 4) so per-block consumers (eth_subscribe("newHeads")) do not skip intermediate
    // finalized blocks, and drops orphan staged siblings at height 2.
    std::vector<bcos::protocol::BlockNumber> batchNotified;
    f.scheduler->setBlockNumberNotifier(
        [&](bcos::protocol::BlockNumber n) { batchNotified.push_back(n); });
    bcos::Error::Ptr finErr;
    f.scheduler->finalizeUpTo(h4, [&](bcos::Error::Ptr e) { finErr = e; });
    BOOST_REQUIRE(finErr == nullptr);
    std::vector<bcos::protocol::BlockNumber> const expectedNotified{2, 3, 4};
    BOOST_CHECK_EQUAL_COLLECTIONS(batchNotified.begin(), batchNotified.end(),
        expectedNotified.begin(), expectedNotified.end());
    // Idempotent finalizeUpTo on the finalized tip must emit no additional notification.
    finErr = nullptr;
    f.scheduler->finalizeUpTo(h4, [&](bcos::Error::Ptr e) { finErr = e; });
    BOOST_REQUIRE(finErr == nullptr);
    BOOST_CHECK_EQUAL_COLLECTIONS(batchNotified.begin(), batchNotified.end(),
        expectedNotified.begin(), expectedNotified.end());
    BOOST_CHECK_EQUAL(f.scheduler->windowSize(), 0U);
    // F4c: finalized block is no longer reported as already-in-window on stale commitBlock.
    {
        bcos::Error::Ptr staleErr;
        f.scheduler->commitBlock(winner.second,
            [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { staleErr = e; });
        BOOST_REQUIRE(staleErr != nullptr);
        BOOST_CHECK(boost::get_error_info<bcos::engine::OpPendingDropped>(*staleErr) != nullptr);
    }

    // Orphan stage at height 2 was dropped during finalization of height 4.
    {
        bcos::Error::Ptr sideErr;
        f.scheduler->commitBlock(
            side.second, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { sideErr = e; });
        BOOST_REQUIRE(sideErr != nullptr);
        BOOST_CHECK(boost::get_error_info<bcos::engine::OpPendingDropped>(*sideErr) != nullptr);
    }

    // F5: stop() releases strong references held by blockNumberNotifier, transactionNotifier,
    // and canonicalHeadProvider.
    auto bnOwner = std::make_shared<int>(1);
    auto tnOwner = std::make_shared<int>(2);
    auto hpOwner = std::make_shared<int>(3);
    std::weak_ptr<int> bnWeak = bnOwner;
    std::weak_ptr<int> tnWeak = tnOwner;
    std::weak_ptr<int> hpWeak = hpOwner;
    f.scheduler->setBlockNumberNotifier(
        [keep = std::move(bnOwner)](bcos::protocol::BlockNumber) { (void)keep; });
    f.scheduler->setTransactionNotifier(
        [keep = std::move(tnOwner)](bcos::protocol::BlockNumber,
            bcos::protocol::TransactionSubmitResultsPtr, std::function<void(bcos::Error::Ptr)> cb) {
            (void)keep;
            cb(nullptr);
        });
    f.scheduler->setCanonicalHeadProvider(
        [keep = std::move(hpOwner)]() -> std::optional<bcos::crypto::HashType> {
            (void)keep;
            return std::nullopt;
        });
    BOOST_REQUIRE(!bnWeak.expired());
    BOOST_REQUIRE(!tnWeak.expired());
    BOOST_REQUIRE(!hpWeak.expired());
    f.scheduler->stop();
    BOOST_CHECK(bnWeak.expired());
    BOOST_CHECK(tnWeak.expired());
    BOOST_CHECK(hpWeak.expired());

    // F6b negative control: when coAdmit fails with InvalidBlockNumber (parent no longer valid
    // after hydrateFinalized advances tip), m_staged must drop the stale entry so a retry reports
    // OpPendingDropped rather than repeating InvalidBlockNumber.
    {
        Fixture fStale;
        auto const staleGenesisRoot = computeAndPersistGenesisTrie(fStale.multiLayerStorage);
        // Seed only block 0's header (not SYS_KEY_CURRENT_NUMBER) so executeOpBlock can read its
        // parent header while m_finalizedNumber stays -1 until commitBlock hydrates it.
        {
            auto view = fStale.multiLayerStorage.finalizedView();
            view.newMutable();
            bcos::bytes encoded;
            makeCallGenesisHeader(staleGenesisRoot)->encode(encoded);
            bcos::task::syncWait(bcos::storage2::writeOne(view,
                StateKey{bcos::ledger::SYS_NUMBER_2_BLOCK_HEADER, "0"},
                bcos::storage::Entry{std::move(encoded)}));
            bcos::test::finalizeTreeLayer(fStale.multiLayerStorage, view);
        }
        auto b1 = executeOpBlock(fStale, makeHeader(), {deposit}, true);
        BOOST_REQUIRE(b1.err == nullptr);
        // Advance persisted tip to 1 before commitBlock hydrates m_finalizedNumber (still -1).
        auto view = fStale.multiLayerStorage.finalizedView();
        view.newMutable();
        bcos::storage::Entry tipEntry;
        tipEntry.set(std::string("1"));
        bcos::task::syncWait(bcos::storage2::writeOne(view,
            StateKey{
                bcos::ledger::SYS_CURRENT_STATE, std::string(bcos::ledger::SYS_KEY_CURRENT_NUMBER)},
            std::move(tipEntry)));
        bcos::task::syncWait(fStale.multiLayerStorage.mergeFinalized(*view.m_mutableStorage));

        bcos::Error::Ptr firstErr;
        fStale.scheduler->commitBlock(
            b1.header, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { firstErr = e; });
        BOOST_REQUIRE(firstErr != nullptr);
        BOOST_CHECK_EQUAL(
            firstErr->errorCode(), bcos::scheduler::SchedulerError::InvalidBlockNumber);

        bcos::Error::Ptr secondErr;
        fStale.scheduler->commitBlock(
            b1.header, [&](bcos::Error::Ptr e, bcos::ledger::LedgerConfig::Ptr) { secondErr = e; });
        BOOST_REQUIRE(secondErr != nullptr);
        BOOST_CHECK(boost::get_error_info<bcos::engine::OpPendingDropped>(*secondErr) != nullptr);
    }
}

BOOST_AUTO_TEST_SUITE_END()
