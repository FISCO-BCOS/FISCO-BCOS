/**
 *  Copyright (C) 2025 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */

#include "bcos-mempool/MemPoolImpl.h"
#include "bcos-tars-protocol/protocol/TransactionImpl.h"
#include <bcos-codec/rlp/RLPEncode.h>
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-crypto/kzg/Kzg4844.h>
#include <bcos-framework/ledger/EVMAccount.h>
#include <bcos-framework/mempool/MemPool.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-task/Wait.h>
#include <bcos-utilities/Common.h>
#include <boost/test/unit_test.hpp>
#include <future>
#include <iterator>
#include <thread>
#include <unordered_map>

using namespace bcos;
using namespace bcos::txpool;
using namespace bcos::protocol;
using namespace bcos::crypto;
using namespace bcos::executor_v1;

namespace bcos::test
{
// The same in-memory state shape MemPoolImplTest uses; duplicated here so this file is
// self-contained (seal needs to read account nonces).
struct FeeMarketStateStorage
{
    using Value = storage::Entry;
    std::unordered_map<std::string, std::unordered_map<std::string, Value>> data;
    task::Task<std::optional<Value>> readOne(StateKeyView key)
    {
        auto [table, field] = key.get();
        if (auto tIt = data.find(std::string(table)); tIt != data.end())
        {
            if (auto fIt = tIt->second.find(std::string(field)); fIt != tIt->second.end())
            {
                co_return std::make_optional(fIt->second);
            }
        }
        co_return std::nullopt;
    }

    task::Task<std::optional<Value>> readOne(StateKey key)
    {
        co_return co_await readOne(StateKeyView{key});
    }

    template <class Keys>
    task::Task<std::vector<std::optional<Value>>> readSome(Keys keys)
    {
        std::vector<std::optional<Value>> results;
        for (auto&& key : keys)
        {
            results.emplace_back(co_await readOne(StateKeyView{key}));
        }
        co_return results;
    }

    task::Task<void> writeOne(StateKey key, Value value)
    {
        StateKeyView view{key};
        auto [table, field] = view.get();
        data[std::string(table)][std::string(field)] = std::move(value);
        co_return;
    }

    task::Task<void> writeOne(StateKeyView key, Value value)
    {
        auto [table, field] = key.get();
        data[std::string(table)][std::string(field)] = std::move(value);
        co_return;
    }

    template <class KVs>
    task::Task<void> writeSome(KVs keyValues)
    {
        for (auto&& kv : keyValues)
        {
            StateKey key{std::get<0>(kv)};
            auto& value = std::get<1>(kv);
            StateKeyView view{key};
            auto [table, field] = view.get();
            data[std::string(table)][std::string(field)] = value;
        }
        co_return;
    }

    task::Task<bool> existsOne(StateKeyView key)
    {
        auto value = co_await readOne(key);
        co_return value.has_value();
    }

    task::Task<bool> existsOne(StateKey key) { co_return co_await existsOne(StateKeyView{key}); }
};

class FeeMarketTransactionImpl : public bcostars::protocol::TransactionImpl
{
public:
    void markClean() { setTainted(false); }
};

static bytes rawBytes(std::string_view s)
{
    return {reinterpret_cast<const byte*>(s.data()),
        reinterpret_cast<const byte*>(s.data()) + s.size()};
}

static std::string toHexU256(u256 value)
{
    return value == 0 ? std::string{"0x0"} : std::string{"0x"} + value.str(0, std::ios_base::hex);
}

/// A transaction carrying EIP-1559 fee fields. Deliberately NOT a Web3-typed transaction:
/// the fee-market ordering reads the fee fields off the tars data, and a Web3 type would
/// force calculateHash() through reassembleWeb3RawTransaction (needs a full envelope).
/// seal() budgets by gas: every fee-market test transaction declares a plain-transfer gas
/// limit so a budget of N * kFeeTxGas admits exactly N of them.
constexpr int64_t kFeeTxGas = 21000;

static protocol::Transaction::Ptr makeFeeTx(
    std::string_view senderBytes, int64_t nonce, u256 tipCap, u256 feeCap)
{
    auto tx = std::make_shared<FeeMarketTransactionImpl>();
    tx->mutableInner().data.to.assign(senderBytes.begin(), senderBytes.end());
    tx->mutableInner().data.gasLimit = kFeeTxGas;
    tx->mutableInner().data.maxPriorityFeePerGas = toHexU256(tipCap);
    tx->mutableInner().data.maxFeePerGas = toHexU256(feeCap);
    // The tars data hash does not cover the fee strings, so two same-(sender, nonce) txs
    // with different fees would hash identically and trip the hash dedup instead of the
    // (sender, nonce) replacement path under test. Feed the fees into the input bytes.
    auto const tip = toHexU256(tipCap);
    auto const cap = toHexU256(feeCap);
    tx->mutableInner().data.input.assign(tip.begin(), tip.end());
    tx->mutableInner().data.input.insert(
        tx->mutableInner().data.input.end(), cap.begin(), cap.end());
    tx->setNonce(std::to_string(nonce));
    tx->forceSender(rawBytes(senderBytes));
    Keccak256 hasher;
    tx->calculateHash(hasher);
    tx->markClean();
    return tx;
}

/// The EIP-4844 signing preimage 0x03 || rlp([chainId, nonce, tip, feeCap, gas, to, value,
/// data, accessList, maxFeePerBlobGas, blobVersionedHashes]) — a well-formed envelope so
/// calculateHash()'s reassemble (decode + splice + keccak, no ecrecover) accepts it.
static bcos::bytes makeBlobSigningPayload(std::size_t blobCount, uint64_t tipCap = 0,
    uint64_t feeCap = 1000000000, uint64_t blobFeeCap = 1000000000, uint64_t nonce = 0)
{
    bcos::bytes body;
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(1));  // chainId
    bcos::codec::rlp::encode(body, nonce);
    bcos::codec::rlp::encode(body, tipCap);
    bcos::codec::rlp::encode(body, feeCap);
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(100000));  // gasLimit
    bcos::codec::rlp::encode(body, bcos::Address("1111111111111111111111111111111111111111"));
    bcos::codec::rlp::encode(body, static_cast<uint64_t>(0));  // value
    bcos::codec::rlp::encode(body, bcos::bytes{});             // data
    body.push_back(bcos::codec::rlp::LIST_HEAD_BASE);          // empty accessList
    bcos::codec::rlp::encode(body, blobFeeCap);
    bcos::bytes hashesBody;
    for (std::size_t i = 0; i < blobCount; ++i)
    {
        bcos::bytes hash(32, static_cast<bcos::byte>(0x30 + i));
        bcos::codec::rlp::encode(hashesBody, hash);
    }
    bcos::codec::rlp::encodeHeader(
        body, bcos::codec::rlp::Header{.isList = true, .payloadLength = hashesBody.size()});
    body.insert(body.end(), hashesBody.begin(), hashesBody.end());
    bcos::bytes payload;
    payload.push_back(0x03);
    bcos::codec::rlp::encodeHeader(
        payload, bcos::codec::rlp::Header{.isList = true, .payloadLength = body.size()});
    payload.insert(payload.end(), body.begin(), body.end());
    return payload;
}

/// A type-3 (blob) Web3 transaction with @p blobCount versioned hashes.
static protocol::Transaction::Ptr makeBlobTx(std::string_view senderBytes, int64_t nonce,
    std::size_t blobCount, uint64_t tipCap = 0, uint64_t feeCap = 1000000000,
    uint64_t blobFeeCap = 1000000000)
{
    auto tx = std::make_shared<FeeMarketTransactionImpl>();
    tx->mutableInner().type = static_cast<int>(bcos::protocol::TransactionType::Web3Transaction);
    tx->mutableInner().data.to.assign(senderBytes.begin(), senderBytes.end());
    tx->mutableInner().data.maxPriorityFeePerGas = toHexU256(u256(tipCap));
    tx->mutableInner().data.maxFeePerGas = toHexU256(u256(feeCap));
    tx->mutableInner().data.maxFeePerBlobGas = toHexU256(u256(blobFeeCap));
    auto const payload = makeBlobSigningPayload(blobCount, tipCap, feeCap, blobFeeCap, nonce);
    tx->mutableInner().extraTransactionBytes.assign(payload.begin(), payload.end());
    // A 65-byte r||s||yParity signature; validity is irrelevant here (no ecrecover on this
    // path), but reassembleWeb3RawTransaction requires the wire length.
    bcos::bytes signature(65, 0);
    signature[31] = 0x12;
    signature[63] = 0x34;
    signature[64] = 0x01;
    tx->mutableInner().signature.assign(signature.begin(), signature.end());
    for (std::size_t i = 0; i < blobCount; ++i)
    {
        tx->mutableInner().data.blobVersionedHashes.emplace_back(32, static_cast<char>(0x30 + i));
    }
    tx->setNonce(std::to_string(nonce));
    tx->forceSender(rawBytes(senderBytes));
    Keccak256 hasher;
    tx->calculateHash(hasher);
    tx->markClean();
    return tx;
}

BOOST_AUTO_TEST_SUITE(MemPoolFeeMarketTest)

BOOST_AUTO_TEST_CASE(fisco_default_config_unchanged)
{
    MemPoolImpl pool;
    BOOST_CHECK(pool.config().chainKind == ChainKind::Fisco);
    BOOST_CHECK(!hasFeeMarket(pool.config().chainKind));
    BOOST_CHECK(!admitsBlobs(pool.config().chainKind));
    BOOST_CHECK_EQUAL(pool.config().capacity, 0);
    BOOST_CHECK_EQUAL(pool.config().txLifetimeMs, 0);
}

BOOST_AUTO_TEST_CASE(l1_admits_blob_transaction)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("aaaaaaaaaaaaaaaaaaaa", 20);
    auto tx = makeBlobTx(sender, 0, 2);

    BOOST_CHECK(pool.tryAdd(tx) == TransactionStatus::None);
    auto fetched = pool.get(std::vector{tx->hash()});
    BOOST_REQUIRE(fetched.front());
    BOOST_CHECK_EQUAL(fetched.front()->blobVersionedHashes().size(), 2);
}

BOOST_AUTO_TEST_CASE(l1_rejects_blob_without_versioned_hashes)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("bbbbbbbbbbbbbbbbbbbb", 20);
    auto tx = makeBlobTx(sender, 0, 0);

    BOOST_CHECK(pool.tryAdd(tx) == TransactionStatus::Malformed);
}

BOOST_AUTO_TEST_CASE(l1_rejects_blob_over_max_blobs_per_transaction)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .maxBlobsPerTransaction = 2}};
    std::string sender("cccccccccccccccccccc", 20);
    BOOST_CHECK(pool.tryAdd(makeBlobTx(sender, 0, 3)) == TransactionStatus::Malformed);
    BOOST_CHECK(pool.tryAdd(makeBlobTx(sender, 0, 2)) == TransactionStatus::None);
}

// EL mode wires a head-timestamp provider: the per-transaction blob limit is the EIP-7840
// schedule evaluated at the chain head's timestamp, re-read on every admission — a fork
// that activates while the process runs takes effect without a restart, and a chain still
// syncing behind wall-clock time is gated by the fork its head is actually on.
BOOST_AUTO_TEST_CASE(blob_limit_resolves_from_head_timestamp_dynamically)
{
    uint64_t headSeconds = 500;  // pre-Cancun
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1,
        .headTimestampSeconds = [&headSeconds] { return headSeconds; },
        .blobForks = protocol::BlobForkTimes{
            .cancunTime = 1000, .pragueTime = 2000, .bpo1Time = 3000, .bpo2Time = 4000}}};
    std::string sender("dddddddddddddddddddd", 20);

    // Pre-Cancun the schedule is the zero entry: maxBlobs 0, no blob transaction admitted.
    BOOST_CHECK_EQUAL(pool.maxBlobsPerTransaction(), 0);
    BOOST_CHECK(pool.tryAdd(makeBlobTx(sender, 0, 1)) == TransactionStatus::Malformed);

    // Cancun (max 6): seven blobs refused, six admitted.
    headSeconds = 1500;
    BOOST_CHECK_EQUAL(pool.maxBlobsPerTransaction(), 6);
    BOOST_CHECK(pool.tryAdd(makeBlobTx(sender, 0, 7)) == TransactionStatus::Malformed);
    BOOST_CHECK(pool.tryAdd(makeBlobTx(sender, 0, 6)) == TransactionStatus::None);

    // The head crossing the Prague boundary raises the limit to 9 mid-process: the same
    // seven-blob shape that was malformed under Cancun now goes in.
    headSeconds = 2500;
    BOOST_CHECK_EQUAL(pool.maxBlobsPerTransaction(), 9);
    BOOST_CHECK(pool.tryAdd(makeBlobTx(sender, 1, 7)) == TransactionStatus::None);

    // BPO2 (max 21), same mechanism.
    headSeconds = 4500;
    BOOST_CHECK_EQUAL(pool.maxBlobsPerTransaction(), 21);
}

BOOST_AUTO_TEST_CASE(seal_orders_by_effective_tip_across_senders)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string senderA("AAAAAAAAAAAAAAAAAAAA", 20);
    std::string senderB("BBBBBBBBBBBBBBBBBBBB", 20);
    u256 const baseFee = 50;
    // A0: effective tip min(10, 100-50) = 10. B0: min(5, 1000-50) = 5. B1's raw tip is
    // the highest of all, but it sits behind B0 in B's gapless prefix, so the order must
    // be A0, B0, B1 — the fee market picks between sender heads, never inside a sender.
    pool.add(std::vector{makeFeeTx(senderB, 1, 100, 1000), makeFeeTx(senderA, 0, 10, 100),
        makeFeeTx(senderB, 0, 5, 1000)});

    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kFeeTxGas, state, std::back_inserter(out), baseFee);

    BOOST_REQUIRE_EQUAL(out.size(), 3);
    BOOST_CHECK_EQUAL(std::string(out[0]->sender()), senderA);
    BOOST_CHECK_EQUAL(std::string(out[0]->nonce()), "0");
    BOOST_CHECK_EQUAL(std::string(out[1]->sender()), senderB);
    BOOST_CHECK_EQUAL(std::string(out[1]->nonce()), "0");
    BOOST_CHECK_EQUAL(std::string(out[2]->sender()), senderB);
    BOOST_CHECK_EQUAL(std::string(out[2]->nonce()), "1");
}

BOOST_AUTO_TEST_CASE(seal_fee_cap_below_base_fee_stops_the_sender_and_stays_pooled)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string senderA("DDDDDDDDDDDDDDDDDDDD", 20);
    std::string senderC("EEEEEEEEEEEEEEEEEEEE", 20);
    u256 const baseFee = 50;
    // A0 pays; A1's cap (40) is below the base fee and cuts A's walk there; C0's cap equals
    // the base fee exactly: includable with tip 0 (geth's filter is a strict <).
    auto const a1 = makeFeeTx(senderA, 1, 10, 40);
    pool.add(std::vector{makeFeeTx(senderA, 0, 10, 100), a1, makeFeeTx(senderC, 0, 5, 50)});

    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kFeeTxGas, state, std::back_inserter(out), baseFee);

    BOOST_REQUIRE_EQUAL(out.size(), 2);
    BOOST_CHECK_EQUAL(std::string(out[0]->sender()), senderA);
    BOOST_CHECK_EQUAL(std::string(out[0]->nonce()), "0");
    BOOST_CHECK_EQUAL(std::string(out[1]->sender()), senderC);
    // Not dropped: a later block with a lower base fee can still take it.
    BOOST_CHECK(pool.get(std::vector{a1->hash()})[0]);
}

BOOST_AUTO_TEST_CASE(seal_nonce_gap_stops_sender_regardless_of_tip)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string senderA("FFFFFFFFFFFFFFFFFFFF", 20);
    std::string senderB("GGGGGGGGGGGGGGGGGGGG", 20);
    u256 const baseFee = 1;
    // A has a nonce gap at 0: its (huge-tip) nonce-1 transaction is not executable, so B0
    // is the only sealable transaction.
    pool.add(std::vector{makeFeeTx(senderA, 1, 1000, 1000), makeFeeTx(senderB, 0, 1, 10)});

    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kFeeTxGas, state, std::back_inserter(out), baseFee);

    BOOST_REQUIRE_EQUAL(out.size(), 1);
    BOOST_CHECK_EQUAL(std::string(out[0]->sender()), senderB);
}

BOOST_AUTO_TEST_CASE(seal_respects_account_nonce_from_state)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("HHHHHHHHHHHHHHHHHHHH", 20);
    pool.add(std::vector{makeFeeTx(sender, 0, 100, 100), makeFeeTx(sender, 1, 10, 100)});

    FeeMarketStateStorage state{};
    evmc_address addr{};
    std::copy_n(sender.begin(), sizeof(addr.bytes), addr.bytes);
    ledger::account::EVMAccount account(state, addr, ledger::account::nodeAddressTableMode());
    task::syncWait(account.setNonce("1"));

    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kFeeTxGas, state, std::back_inserter(out), u256(1));

    BOOST_REQUIRE_EQUAL(out.size(), 1);
    BOOST_CHECK_EQUAL(std::string(out[0]->nonce()), "1");
}

BOOST_AUTO_TEST_CASE(l1_replacement_requires_ten_percent_bump)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("IIIIIIIIIIIIIIIIIIII", 20);
    auto stored = makeFeeTx(sender, 0, 100, 200);
    pool.add(std::vector{stored});

    // Tip bumped by only 9%: the stored transaction keeps the slot.
    auto weakBump = makeFeeTx(sender, 0, 109, 220);
    pool.add(std::vector{weakBump});
    auto fetched = pool.get(std::vector{stored->hash(), weakBump->hash()});
    BOOST_CHECK(fetched[0]);
    BOOST_CHECK(!fetched[1]);

    // Exactly +10% on both caps: replaces.
    auto fullBump = makeFeeTx(sender, 0, 110, 220);
    pool.add(std::vector{fullBump});
    fetched = pool.get(std::vector{stored->hash(), fullBump->hash()});
    BOOST_CHECK(!fetched[0]);
    BOOST_CHECK(fetched[1]);
}

BOOST_AUTO_TEST_CASE(l1_replacement_checks_both_caps)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("JJJJJJJJJJJJJJJJJJJJ", 20);
    auto stored = makeFeeTx(sender, 0, 100, 200);
    pool.add(std::vector{stored});

    // Tip bumped, fee cap not: still underpriced.
    auto capNotBumped = makeFeeTx(sender, 0, 150, 200);
    pool.add(std::vector{capNotBumped});
    auto fetched = pool.get(std::vector{stored->hash(), capNotBumped->hash()});
    BOOST_CHECK(fetched[0]);
    BOOST_CHECK(!fetched[1]);
}

BOOST_AUTO_TEST_CASE(blob_replacement_requires_execution_and_blob_fee_bumps)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("IIIIIIIIIIIIIIIIIIII", 20);
    auto stored = makeBlobTx(sender, 0, 1, 100, 200, 100);
    BOOST_REQUIRE(pool.tryAdd(stored) == TransactionStatus::None);

    auto weakBlobBump = makeBlobTx(sender, 0, 1, 110, 220, 109);
    BOOST_CHECK(pool.tryAdd(weakBlobBump) == TransactionStatus::ReplacementUnderpriced);
    auto fullBump = makeBlobTx(sender, 0, 1, 110, 220, 110);
    BOOST_CHECK(pool.tryAdd(fullBump) == TransactionStatus::None);
    auto fetched = pool.get(std::vector{stored->hash(), weakBlobBump->hash(), fullBump->hash()});
    BOOST_CHECK(!fetched[0]);
    BOOST_CHECK(!fetched[1]);
    BOOST_CHECK(fetched[2]);
}

BOOST_AUTO_TEST_CASE(blob_and_plain_transactions_cannot_replace_each_other)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("JJJJJJJJJJJJJJJJJJJJ", 20);
    auto blob = makeBlobTx(sender, 0, 1, 100, 200, 100);
    BOOST_REQUIRE(pool.tryAdd(blob) == TransactionStatus::None);
    auto plain = makeFeeTx(sender, 0, 110, 220);
    BOOST_CHECK(pool.tryAdd(plain) == TransactionStatus::ReplacementUnderpriced);
    BOOST_CHECK(pool.get(std::vector{blob->hash()}).front());
}

BOOST_AUTO_TEST_CASE(zero_cap_blob_uses_blob_shape_not_optional_presence)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("KKKKKKKKKKKKKKKKKKKK", 20);
    auto zeroBlob = makeBlobTx(sender, 0, 1, 100, 200, 0);
    std::static_pointer_cast<FeeMarketTransactionImpl>(zeroBlob)
        ->mutableInner()
        .data.maxFeePerBlobGas.clear();
    BOOST_REQUIRE(pool.tryAdd(zeroBlob) == TransactionStatus::None);

    auto plain = makeFeeTx(sender, 0, 110, 220);
    BOOST_CHECK(pool.tryAdd(plain) == TransactionStatus::ReplacementUnderpriced);
    BOOST_CHECK(pool.get(std::vector{zeroBlob->hash()})[0]);

    auto bumpedZeroBlob = makeBlobTx(sender, 0, 1, 110, 220, 0);
    std::static_pointer_cast<FeeMarketTransactionImpl>(bumpedZeroBlob)
        ->mutableInner()
        .data.maxFeePerBlobGas.clear();
    BOOST_CHECK(pool.tryAdd(bumpedZeroBlob) == TransactionStatus::None);
    BOOST_CHECK(!pool.get(std::vector{zeroBlob->hash()})[0]);
    BOOST_CHECK(pool.get(std::vector{bumpedZeroBlob->hash()})[0]);
}

BOOST_AUTO_TEST_CASE(positive_cap_blob_cannot_be_replaced_by_zero_cap_blob)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("LLLLLLLLLLLLLLLLLLLL", 20);
    auto stored = makeBlobTx(sender, 0, 1, 100, 200, 100);
    BOOST_REQUIRE(pool.tryAdd(stored) == TransactionStatus::None);
    auto zeroBump = makeBlobTx(sender, 0, 1, 110, 220, 0);
    std::static_pointer_cast<FeeMarketTransactionImpl>(zeroBump)
        ->mutableInner()
        .data.maxFeePerBlobGas.clear();
    BOOST_CHECK(pool.tryAdd(zeroBump) == TransactionStatus::ReplacementUnderpriced);
    BOOST_CHECK(pool.get(std::vector{stored->hash()})[0]);
}

BOOST_AUTO_TEST_CASE(replacement_publishes_a_pending_admission)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    auto const cursor = pool.pendingAdmissionCursor();
    std::string sender("KKKKKKKKKKKKKKKKKKKK", 20);
    BOOST_REQUIRE(pool.tryAdd(makeFeeTx(sender, 0, 100, 200)) == TransactionStatus::None);
    auto replacement = makeFeeTx(sender, 0, 110, 220);
    BOOST_REQUIRE(pool.tryAdd(replacement) == TransactionStatus::None);
    auto const admissions = pool.pendingAdmissions(cursor);
    BOOST_REQUIRE(admissions.has_value());
    BOOST_REQUIRE_EQUAL(admissions->size(), 2U);
    BOOST_CHECK(admissions->back() == replacement->hash());
}

BOOST_AUTO_TEST_CASE(fisco_add_replacement_still_unconditional)
{
    MemPoolImpl pool;  // Fisco default: no fee market, add() replaces unconditionally
    std::string sender("KKKKKKKKKKKKKKKKKKKK", 20);
    auto stored = makeFeeTx(sender, 0, 100, 200);
    pool.add(std::vector{stored});
    auto cheaper = makeFeeTx(sender, 0, 1, 1);
    pool.add(std::vector{cheaper});

    auto fetched = pool.get(std::vector{stored->hash(), cheaper->hash()});
    BOOST_CHECK(!fetched[0]);
    BOOST_CHECK(fetched[1]);
}

BOOST_AUTO_TEST_CASE(fisco_tryadd_refuses_taken_nonce)
{
    MemPoolImpl pool;  // Fisco default: no fee market, first come first served
    std::string sender("LLLLLLLLLLLLLLLLLLLL", 20);
    auto stored = makeFeeTx(sender, 0, 100, 200);
    BOOST_CHECK(pool.tryAdd(stored) == TransactionStatus::None);
    auto richer = makeFeeTx(sender, 0, 1000, 2000);
    BOOST_CHECK(pool.tryAdd(richer) == TransactionStatus::NonceCheckFail);
    auto fetched = pool.get(std::vector{stored->hash(), richer->hash()});
    BOOST_CHECK(fetched[0]);
    BOOST_CHECK(!fetched[1]);
}

/// Replace-by-fee through tryAdd(), the entry eth_sendRawTransaction and gossip admit
/// through: both fee-market kinds price the taken slot, Op exactly like L1.
static void checkTryAddReplacesByFee(ChainKind kind)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = kind}};
    std::string sender("MMMMMMMMMMMMMMMMMMMM", 20);
    auto stored = makeFeeTx(sender, 0, 100, 200);
    BOOST_CHECK(pool.tryAdd(stored) == TransactionStatus::None);

    // Tip bumped by only 9%: underpriced, the stored transaction keeps the slot.
    auto weakBump = makeFeeTx(sender, 0, 109, 220);
    BOOST_CHECK(pool.tryAdd(weakBump) == TransactionStatus::ReplacementUnderpriced);
    auto fetched = pool.get(std::vector{stored->hash(), weakBump->hash()});
    BOOST_CHECK(fetched[0]);
    BOOST_CHECK(!fetched[1]);

    // Exactly +10% on both caps: the replacement is admitted and the stored one is gone.
    auto fullBump = makeFeeTx(sender, 0, 110, 220);
    BOOST_CHECK(pool.tryAdd(fullBump) == TransactionStatus::None);
    fetched = pool.get(std::vector{stored->hash(), fullBump->hash()});
    BOOST_CHECK(!fetched[0]);
    BOOST_CHECK(fetched[1]);
}

BOOST_AUTO_TEST_CASE(l1_tryadd_replaces_by_fee)
{
    checkTryAddReplacesByFee(ChainKind::L1);
}

BOOST_AUTO_TEST_CASE(op_tryadd_replaces_by_fee)
{
    checkTryAddReplacesByFee(ChainKind::Op);
}

BOOST_AUTO_TEST_CASE(op_add_replacement_requires_the_bump_too)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::Op}};
    std::string sender("NNNNNNNNNNNNNNNNNNNN", 20);
    auto stored = makeFeeTx(sender, 0, 100, 200);
    pool.add(std::vector{stored});
    auto cheaper = makeFeeTx(sender, 0, 1, 1);
    pool.add(std::vector{cheaper});
    auto fetched = pool.get(std::vector{stored->hash(), cheaper->hash()});
    BOOST_CHECK(fetched[0]);
    BOOST_CHECK(!fetched[1]);
}

BOOST_AUTO_TEST_CASE(op_refuses_blob_transactions)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::Op}};
    std::string sender("OOOOOOOOOOOOOOOOOOOO", 20);
    BOOST_CHECK_THROW(pool.tryAdd(makeBlobTx(sender, 0, 1)), InvalidBlobTransaction);
}

BOOST_AUTO_TEST_CASE(op_seal_orders_by_effective_tip)
{
    // The OP lane calls the base-fee overload (OpEngineService::updateForkchoice): three
    // senders with distinct tips come out highest tip first, whatever order they arrived.
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::Op}};
    std::string senderA("PPPPPPPPPPPPPPPPPPPP", 20);
    std::string senderB("QQQQQQQQQQQQQQQQQQQQ", 20);
    std::string senderC("RRRRRRRRRRRRRRRRRRRR", 20);
    u256 const baseFee = 50;
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderA, 0, 5, 1000)) == TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderB, 0, 20, 1000)) == TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderC, 0, 10, 1000)) == TransactionStatus::None);

    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kFeeTxGas, state, std::back_inserter(out), baseFee);

    BOOST_REQUIRE_EQUAL(out.size(), 3);
    BOOST_CHECK_EQUAL(std::string(out[0]->sender()), senderB);
    BOOST_CHECK_EQUAL(std::string(out[1]->sender()), senderC);
    BOOST_CHECK_EQUAL(std::string(out[2]->sender()), senderA);
}

BOOST_AUTO_TEST_CASE(replacement_moves_to_the_back_of_the_expiry_sequence)
{
    // A re-bid slot must not shield older transactions from lifetime eviction: the
    // sequenced index is walked as a prefix of import times, so a replacement has to land
    // at its back instead of keeping the replaced transaction's early slot.
    int64_t now = static_cast<int64_t>(utcTime());
    MemPoolImpl pool{MemPoolConfig{
        .chainKind = ChainKind::L1, .txLifetimeMs = 60 * 1000, .clock = [&now] { return now; }}};
    std::string senderA("SSSSSSSSSSSSSSSSSSSS", 20);
    std::string senderB("TTTTTTTTTTTTTTTTTTTT", 20);
    auto a0 = makeFeeTx(senderA, 0, 100, 200);
    auto b0 = makeFeeTx(senderB, 0, 100, 200);
    BOOST_CHECK(pool.tryAdd(a0) == TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(b0) == TransactionStatus::None);
    now += 9 * 60 * 1000;
    auto a0Bumped = makeFeeTx(senderA, 0, 110, 220);
    BOOST_CHECK(pool.tryAdd(a0Bumped) == TransactionStatus::None);
    now += 60 * 1000;

    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kFeeTxGas, state, std::back_inserter(out), u256(1));

    BOOST_REQUIRE_EQUAL(out.size(), 1);
    BOOST_CHECK_EQUAL(out[0]->hash(), a0Bumped->hash());
    BOOST_CHECK(!pool.get(std::vector{b0->hash()})[0]);
}

BOOST_AUTO_TEST_CASE(capacity_evicts_cheapest_transaction)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .capacity = 2}};
    std::string senderA("LLLLLLLLLLLLLLLLLLLL", 20);
    std::string senderB("MMMMMMMMMMMMMMMMMMMM", 20);
    std::string senderC("NNNNNNNNNNNNNNNNNNNN", 20);
    auto cheap = makeFeeTx(senderA, 0, 1, 100);
    auto mid = makeFeeTx(senderB, 0, 2, 100);
    auto dear = makeFeeTx(senderC, 0, 3, 100);
    pool.add(std::vector{cheap, mid, dear});

    auto fetched = pool.get(std::vector{cheap->hash(), mid->hash(), dear->hash()});
    BOOST_CHECK(!fetched[0]);  // the cheapest is evicted when the pool overflows
    BOOST_CHECK(fetched[1]);
    BOOST_CHECK(fetched[2]);
}

BOOST_AUTO_TEST_CASE(capacity_evicts_the_cheapest_accounts_nonce_suffix)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .capacity = 3}};
    std::string senderA("AAAAAAAAAAAAAAAAAAAA", 20);
    std::string senderB("BBBBBBBBBBBBBBBBBBBB", 20);
    std::string senderC("CCCCCCCCCCCCCCCCCCCC", 20);
    auto a0 = makeFeeTx(senderA, 0, 1, 100);
    auto a1 = makeFeeTx(senderA, 1, 100, 100);
    BOOST_REQUIRE(pool.tryAdd(a0) == TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(a1) == TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(makeFeeTx(senderB, 0, 2, 100)) == TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(makeFeeTx(senderB, 1, 3, 100)) == TransactionStatus::None);
    BOOST_CHECK(pool.get(std::vector{a0->hash()})[0]);
    BOOST_CHECK(!pool.get(std::vector{a1->hash()})[0]);

    auto c0 = makeFeeTx(senderC, 0, 4, 100);
    BOOST_REQUIRE(pool.tryAdd(c0) == TransactionStatus::None);
    BOOST_CHECK(!pool.get(std::vector{a0->hash()})[0]);
    BOOST_CHECK(pool.get(std::vector{c0->hash()})[0]);
    BOOST_CHECK_EQUAL(pool.size(), 3U);
}

BOOST_AUTO_TEST_CASE(transaction_byte_budget_is_enforced_and_accounted)
{
    auto const first = makeFeeTx("DDDDDDDDDDDDDDDDDDDD", 0, 1, 100);
    auto const second = makeFeeTx("EEEEEEEEEEEEEEEEEEEE", 0, 2, 100);
    auto const budget = first->size() + second->size();
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .maxTotalTransactionBytes = budget}};
    BOOST_REQUIRE(pool.tryAdd(first) == TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(second) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(pool.transactionBytes(), budget);

    auto const third = makeFeeTx("FFFFFFFFFFFFFFFFFFFF", 0, 3, 100);
    BOOST_REQUIRE(pool.tryAdd(third) == TransactionStatus::None);
    BOOST_CHECK_LE(pool.transactionBytes(), budget);
    BOOST_CHECK_EQUAL(pool.size(), 2U);
    pool.removeByHash(std::vector{first->hash(), second->hash(), third->hash()});
    BOOST_CHECK_EQUAL(pool.transactionBytes(), 0U);
    BOOST_CHECK_EQUAL(pool.blobBytes(), 0U);
}

BOOST_AUTO_TEST_CASE(oversized_transaction_is_refused_before_admission)
{
    auto const tx = makeFeeTx("GGGGGGGGGGGGGGGGGGGG", 0, 1, 100);
    MemPoolImpl pool{
        MemPoolConfig{.chainKind = ChainKind::L1, .maxTransactionBytes = tx->size() - 1}};
    auto const cursor = pool.pendingAdmissionCursor();
    BOOST_CHECK(pool.tryAdd(tx) == TransactionStatus::TxPoolIsFull);
    BOOST_CHECK_EQUAL(pool.size(), 0U);
    BOOST_CHECK_EQUAL(pool.transactionBytes(), 0U);
    BOOST_CHECK(pool.pendingAdmissions(cursor)->empty());
}

BOOST_AUTO_TEST_CASE(capacity_eviction_does_not_publish_a_pending_admission)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .capacity = 1}};
    auto const cursor = pool.pendingAdmissionCursor();
    auto const held = makeFeeTx("LLLLLLLLLLLLLLLLLLLL", 0, 2, 100);
    auto const cheaper = makeFeeTx("MMMMMMMMMMMMMMMMMMMM", 0, 1, 100);
    BOOST_REQUIRE(pool.tryAdd(held) == protocol::TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(cheaper) == protocol::TransactionStatus::TxPoolIsFull);

    auto const fetched = pool.get(std::vector{held->hash(), cheaper->hash()});
    BOOST_CHECK(fetched[0]);
    BOOST_CHECK(!fetched[1]);
    auto const events = pool.pendingAdmissions(cursor);
    BOOST_REQUIRE(events.has_value());
    BOOST_CHECK(*events == std::vector<crypto::HashType>{held->hash()});
}

BOOST_AUTO_TEST_CASE(lifetime_evicts_expired_transactions_on_seal)
{
    int64_t now = static_cast<int64_t>(utcTime());
    MemPoolImpl pool{MemPoolConfig{
        .chainKind = ChainKind::L1, .txLifetimeMs = 60 * 1000, .clock = [&now] { return now; }}};
    std::string senderA("OOOOOOOOOOOOOOOOOOOO", 20);
    std::string senderB("PPPPPPPPPPPPPPPPPPPP", 20);
    auto stale = makeFeeTx(senderA, 0, 100, 100);
    auto fresh = makeFeeTx(senderB, 0, 1, 100);
    pool.add(std::vector{stale});
    now += 9 * 60 * 1000;
    pool.add(std::vector{fresh});
    now += 60 * 1000;

    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kFeeTxGas, state, std::back_inserter(out), u256(1));

    BOOST_REQUIRE_EQUAL(out.size(), 1);
    BOOST_CHECK_EQUAL(out[0]->hash(), fresh->hash());
    auto fetched = pool.get(std::vector{stale->hash()});
    BOOST_CHECK(!fetched[0]);
}

BOOST_AUTO_TEST_CASE(background_cleanup_expires_without_new_admissions)
{
    int64_t now = static_cast<int64_t>(utcTime());
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1,
        .txLifetimeMs = 50,
        .clock = [&now] { return now; },
        .cleanupIntervalMs = 2,
        .statsIntervalMs = 0}};
    BOOST_REQUIRE(
        pool.tryAdd(makeFeeTx("QQQQQQQQQQQQQQQQQQQQ", 0, 100, 100)) == TransactionStatus::None);
    now += 100;
    pool.startCleanup();
    for (int i = 0; i < 200 && pool.size() != 0; ++i)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    pool.stopCleanup();
    BOOST_CHECK_EQUAL(pool.size(), 0U);
    BOOST_CHECK_EQUAL(pool.stats().expiredTransactions, 1U);
}

// Gas budget on the fee-market seal: with room for two transfers, the two best sender heads
// by effective tip are taken and the lowest-tip sender is left for the next block.
BOOST_AUTO_TEST_CASE(seal_gas_budget_keeps_highest_tips)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string senderA("AAAAAAAAAAAAAAAAAAAA", 20);
    std::string senderB("BBBBBBBBBBBBBBBBBBBB", 20);
    std::string senderC("CCCCCCCCCCCCCCCCCCCC", 20);
    pool.add(std::vector{makeFeeTx(senderA, 0, 5, 1000), makeFeeTx(senderB, 0, 100, 1000),
        makeFeeTx(senderC, 0, 10, 1000)});

    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(2 * kFeeTxGas, state, std::back_inserter(out), u256(1));

    BOOST_REQUIRE_EQUAL(out.size(), 2);
    BOOST_CHECK_EQUAL(std::string(out[0]->sender()), senderB);
    BOOST_CHECK_EQUAL(std::string(out[1]->sender()), senderC);
}

// Per-sender cap: a third pooled nonce of the same sender is refused, another sender is not,
// and replacing a held nonce does not count as a new slot.
BOOST_AUTO_TEST_CASE(per_sender_cap_refuses_the_next_nonce_but_not_a_replacement)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .maxTxsPerSender = 2}};
    std::string senderA("AAAAAAAAAAAAAAAAAAAA", 20);
    std::string senderB("BBBBBBBBBBBBBBBBBBBB", 20);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderA, 0, 10, 100)) == protocol::TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderA, 1, 10, 100)) == protocol::TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderA, 2, 10, 100)) ==
                protocol::TransactionStatus::SenderTxLimitExceeded);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderB, 0, 10, 100)) == protocol::TransactionStatus::None);
    // add() replaces nonce 1 with a 10%-bumped fee: the slot count stays at 2.
    pool.add(std::vector{makeFeeTx(senderA, 1, 11, 110)});
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderA, 2, 10, 100)) ==
                protocol::TransactionStatus::SenderTxLimitExceeded);
}

BOOST_AUTO_TEST_CASE(admission_budget_is_reserved_atomically)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("AAAAAAAAAAAAAAAAAAAA", 20);
    auto first = makeFeeTx(sender, 0, 100, 200);
    auto second = makeFeeTx(sender, 1, 100, 200);
    AdmissionBudget budget;
    budget.enabled = true;
    budget.balance = protocol::costAt(*first, protocol::CostBasis::MaxCost);
    budget.basis = protocol::CostBasis::MaxCost;
    budget.senderNonce = 0;
    BOOST_REQUIRE(pool.tryAdd(first, std::nullopt, &budget) == TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(second, std::nullopt, &budget) == TransactionStatus::InsufficientFunds);

    auto replacement = makeFeeTx(sender, 0, 110, 220);
    budget.balance = protocol::costAt(*replacement, protocol::CostBasis::MaxCost);
    BOOST_CHECK(pool.tryAdd(replacement, std::nullopt, &budget) == TransactionStatus::None);
}

BOOST_AUTO_TEST_CASE(concurrent_admissions_cannot_overdraw_one_balance_snapshot)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("AAAAAAAAAAAAAAAAAAAA", 20);
    std::vector<protocol::Transaction::Ptr> transactions;
    for (int64_t nonce = 0; nonce < 8; ++nonce)
    {
        transactions.push_back(makeFeeTx(sender, nonce, 100, 200));
    }
    AdmissionBudget budget;
    budget.enabled = true;
    budget.balance = protocol::costAt(*transactions.front(), protocol::CostBasis::MaxCost);
    budget.basis = protocol::CostBasis::MaxCost;
    budget.senderNonce = 0;
    std::vector<std::future<TransactionStatus>> results;
    for (auto const& tx : transactions)
    {
        results.push_back(std::async(std::launch::async,
            [&pool, &budget, tx] { return pool.tryAdd(tx, std::nullopt, &budget); }));
    }
    std::size_t admitted = 0;
    for (auto& result : results)
    {
        admitted += result.get() == TransactionStatus::None;
    }
    BOOST_CHECK_EQUAL(admitted, 1U);
    BOOST_CHECK_EQUAL(pool.size(), 1U);
}

BOOST_AUTO_TEST_CASE(pending_and_queued_sender_quotas_are_distinct)
{
    MemPoolImpl pool{MemPoolConfig{
        .chainKind = ChainKind::L1, .maxPendingTxsPerSender = 3, .maxQueuedTxsPerSender = 1}};
    std::string sender("BBBBBBBBBBBBBBBBBBBB", 20);
    AdmissionBudget budget;
    budget.enabled = true;
    budget.balance = u512{1} << 60;
    budget.senderNonce = 0;
    auto const admit = [&](int64_t nonce) {
        return pool.tryAdd(makeFeeTx(sender, nonce, 100, 200), std::nullopt, &budget);
    };
    BOOST_REQUIRE(admit(0) == TransactionStatus::None);
    BOOST_REQUIRE(admit(2) == TransactionStatus::None);
    BOOST_REQUIRE(admit(1) == TransactionStatus::None);
    BOOST_REQUIRE(admit(2) == TransactionStatus::AlreadyInTxPool);
    BOOST_CHECK(admit(3) == TransactionStatus::SenderTxLimitExceeded);
    BOOST_REQUIRE(admit(4) == TransactionStatus::None);
    BOOST_CHECK(admit(5) == TransactionStatus::SenderTxLimitExceeded);
}

BOOST_AUTO_TEST_CASE(stale_chain_head_is_rejected_before_mutation)
{
    crypto::HashType head;
    head[0] = 1;
    MemPoolImpl pool{
        MemPoolConfig{.chainKind = ChainKind::L1, .headHash = [&head] { return head; }}};
    auto tx = makeFeeTx("CCCCCCCCCCCCCCCCCCCC", 0, 100, 200);
    AdmissionBudget budget;
    budget.enabled = true;
    budget.balance = u512{1} << 60;
    budget.senderNonce = 0;
    budget.headHash = head;
    head[0] = 2;
    BOOST_CHECK(pool.tryAdd(tx, std::nullopt, &budget) == TransactionStatus::StaleAdmission);
    BOOST_CHECK_EQUAL(pool.size(), 0U);
    budget.headHash = head;
    BOOST_CHECK(pool.tryAdd(tx, std::nullopt, &budget) == TransactionStatus::None);
}

// Executed transactions leave the per-sender count and the pending budget with remove(state):
// a sender at the cap, whose first two transactions the chain has executed (account nonce 2),
// pools the next one again and owes nothing for the executed pair. Every commit lane calls
// remove(state); before, only the build lane did, so a non-building node kept charging.
BOOST_AUTO_TEST_CASE(remove_by_state_releases_sender_count_and_pending_cost)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .maxTxsPerSender = 2}};
    std::string sender("GGGGGGGGGGGGGGGGGGGG", 20);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(sender, 0, 10, 100)) == protocol::TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(sender, 1, 10, 100)) == protocol::TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(sender, 2, 10, 100)) ==
                protocol::TransactionStatus::SenderTxLimitExceeded);
    BOOST_CHECK_EQUAL(
        pool.pendingCost(sender, {}, protocol::CostBasis::MaxCost), u512{kFeeTxGas} * 200);

    FeeMarketStateStorage state{};
    evmc_address addr{};
    std::copy_n(sender.begin(), sizeof(addr.bytes), addr.bytes);
    ledger::account::EVMAccount account(state, addr, ledger::account::nodeAddressTableMode());
    task::syncWait(account.setNonce("2"));
    pool.remove(state);

    BOOST_CHECK_EQUAL(pool.pendingCost(sender, {}, protocol::CostBasis::MaxCost), u512{0});
    BOOST_CHECK(pool.tryAdd(makeFeeTx(sender, 2, 10, 100)) == protocol::TransactionStatus::None);
    BOOST_CHECK_EQUAL(
        pool.pendingCost(sender, {}, protocol::CostBasis::MaxCost), u512{kFeeTxGas} * 100);
}

BOOST_AUTO_TEST_CASE(txpool_snapshot_hides_retained_transactions_until_rewind)
{
    MemPoolImpl pool{MemPoolConfig{}};
    std::string senderA(20, 'A');
    std::string senderB(20, 'B');
    BOOST_REQUIRE(pool.tryAdd(makeFeeTx(senderA, 0, 10, 100)) == TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(makeFeeTx(senderA, 1, 10, 100)) == TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(makeFeeTx(senderA, 3, 10, 100)) == TransactionStatus::None);
    BOOST_REQUIRE(pool.tryAdd(makeFeeTx(senderB, 0, 10, 100)) == TransactionStatus::None);

    FeeMarketStateStorage state{};
    evmc_address addr{};
    std::copy_n(senderA.begin(), sizeof(addr.bytes), addr.bytes);
    ledger::account::EVMAccount account(state, addr, ledger::account::nodeAddressTableMode());
    task::syncWait(account.setNonce("1"));

    auto const current = pool.snapshotPendingQueued(state);
    BOOST_REQUIRE_EQUAL(current.size(), 3);
    BOOST_CHECK_EQUAL(current[0].transaction->sender(), senderA);
    BOOST_CHECK_EQUAL(current[0].nonce, 1);
    BOOST_CHECK(current[0].pending);
    BOOST_CHECK_EQUAL(current[1].nonce, 3);
    BOOST_CHECK(!current[1].pending);
    BOOST_CHECK_EQUAL(current[2].transaction->sender(), senderB);
    BOOST_CHECK(current[2].pending);

    task::syncWait(account.setNonce("0"));
    auto const rewound = pool.snapshotPendingQueued(state);
    BOOST_REQUIRE_EQUAL(rewound.size(), 4);
    BOOST_CHECK_EQUAL(rewound[0].nonce, 0);
    BOOST_CHECK(rewound[0].pending);
    BOOST_CHECK(rewound[1].pending);
    BOOST_CHECK(!rewound[2].pending);
}

// pendingCost sums the sender's pooled transactions at their fee caps (gasLimit × cap + value),
// leaves out the nonce an incoming transaction would replace, and ignores other senders.
BOOST_AUTO_TEST_CASE(pending_cost_sums_the_sender_at_fee_caps)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string senderA("AAAAAAAAAAAAAAAAAAAA", 20);
    std::string senderB("BBBBBBBBBBBBBBBBBBBB", 20);
    pool.add(std::vector{makeFeeTx(senderA, 0, 10, 100), makeFeeTx(senderA, 1, 10, 200),
        makeFeeTx(senderB, 0, 10, 1000)});

    BOOST_CHECK_EQUAL(
        pool.pendingCost(senderA, {}, protocol::CostBasis::MaxCost), u512{kFeeTxGas} * (100 + 200));
    BOOST_CHECK_EQUAL(
        pool.pendingCost(senderA, "1", protocol::CostBasis::MaxCost), u512{kFeeTxGas} * 100);
    BOOST_CHECK_EQUAL(
        pool.pendingCost(senderB, {}, protocol::CostBasis::MaxCost), u512{kFeeTxGas} * 1000);
    BOOST_CHECK_EQUAL(
        pool.pendingCost(std::string("CCCCCCCCCCCCCCCCCCCC", 20), {}, protocol::CostBasis::MaxCost),
        u512{0});
}

BOOST_AUTO_TEST_CASE(pending_cost_excludes_executed_nonces_without_removing_them)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::Op}};
    std::string sender("HHHHHHHHHHHHHHHHHHHH", 20);
    pool.add(std::vector{makeFeeTx(sender, 0, 10, 100), makeFeeTx(sender, 1, 10, 200),
        makeFeeTx(sender, 2, 10, 300), makeFeeTx(sender, 3, 10, 400),
        makeFeeTx(sender, 5, 10, 500)});
    constexpr auto basis = protocol::CostBasis::MaxCost;

    BOOST_CHECK_EQUAL(pool.pendingCost(sender, "3", basis, u256{3}), u512{kFeeTxGas} * 500);
    BOOST_CHECK_EQUAL(pool.pendingCost(sender, {}, basis, u256{3}), u512{kFeeTxGas} * 900);

    // Rewinding the selected nonce to 2 charges that slot again without putting it back.
    BOOST_CHECK_EQUAL(pool.pendingCost(sender, "0x3", basis, u256{2}), u512{kFeeTxGas} * 800);
    BOOST_CHECK_EQUAL(pool.pendingCost(sender, {}, basis, u256{1} << 64), u512{0});
}

// On the value-only basis (a free-gas chain) the pending budget is the sum of values -- these
// transfers carry none -- while the default basis charges gasLimit x fee cap.
BOOST_AUTO_TEST_CASE(pending_cost_honours_the_value_only_basis)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("EEEEEEEEEEEEEEEEEEEE", 20);
    pool.add(std::vector{makeFeeTx(sender, 0, 10, 100), makeFeeTx(sender, 1, 10, 200)});
    BOOST_CHECK_EQUAL(
        pool.pendingCost(sender, {}, protocol::CostBasis::MaxCost), u512{kFeeTxGas} * 300);
    BOOST_CHECK_EQUAL(pool.pendingCost(sender, {}, protocol::CostBasis::ValueOnly), u512{0});
}

// A blob transaction's pending cost includes its blob gas at the blob fee cap (geth
// tx.Cost()): 2 blobs x BLOB_GAS_PER_BLOB x maxFeePerBlobGas on top of gasLimit x fee cap.
BOOST_AUTO_TEST_CASE(pending_cost_includes_blob_gas_at_the_blob_fee_cap)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("DDDDDDDDDDDDDDDDDDDD", 20);
    auto tx = std::static_pointer_cast<FeeMarketTransactionImpl>(makeBlobTx(sender, 0, 2));
    tx->mutableInner().data.gasLimit = 100000;
    tx->mutableInner().data.maxFeePerGas = toHexU256(u256(7));
    tx->mutableInner().data.maxFeePerBlobGas = toHexU256(u256(5));
    tx->markClean();
    BOOST_CHECK(pool.tryAdd(tx) == protocol::TransactionStatus::None);
    BOOST_CHECK_EQUAL(pool.pendingCost(sender, {}, protocol::CostBasis::MaxCost),
        u512{100000} * 7 + u512{2} * u512{protocol::BLOB_GAS_PER_BLOB} * 5);
}

// Expired transactions are removed before both the validator's early budget check and the
// pool's atomic reservation, so they cannot keep reserving the sender's balance.
BOOST_AUTO_TEST_CASE(pending_cost_ignores_expired_transactions)
{
    int64_t now = static_cast<int64_t>(utcTime());
    MemPoolImpl pool{MemPoolConfig{
        .chainKind = ChainKind::L1, .txLifetimeMs = 60 * 1000, .clock = [&now] { return now; }}};
    std::string sender("EEEEEEEEEEEEEEEEEEEE", 20);
    auto stale = makeFeeTx(sender, 5, 1, 200);
    auto fresh = makeFeeTx(sender, 0, 1, 100);
    pool.add(std::vector{stale});
    now += 9 * 60 * 1000;
    pool.add(std::vector{fresh});
    now += 60 * 1000;

    BOOST_CHECK_EQUAL(
        pool.pendingCost(sender, {}, protocol::CostBasis::MaxCost), u512{kFeeTxGas} * 100);
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// EIP-4844 blob sidecars: registration, query, eviction coupling, versioned-hash lookup
// ---------------------------------------------------------------------------

/// A real KZG sidecar for @p blobCount blobs: genuine commitments and proofs, so the
/// versioned-hash lookup hashes the same values an L1 client would.
static engine::BlobTxSidecar makeSidecar(std::size_t blobCount)
{
    engine::BlobTxSidecar sidecar;
    for (std::size_t i = 0; i < blobCount; ++i)
    {
        bcos::bytes blob(crypto::kzg::BlobSize, bcos::byte{0});
        blob[0] = bcos::byte{static_cast<uint8_t>(i + 1)};
        bcos::bytes commitment, proof;
        BOOST_REQUIRE(crypto::kzg::blobToKzgCommitment(bcos::ref(blob), commitment));
        BOOST_REQUIRE(
            crypto::kzg::computeBlobKzgProof(bcos::ref(blob), bcos::ref(commitment), proof));
        sidecar.blobs.push_back(std::move(blob));
        sidecar.commitments.push_back(std::move(commitment));
        sidecar.proofs.push_back(std::move(proof));
    }
    return sidecar;
}

BOOST_AUTO_TEST_SUITE(MemPoolBlobSidecarTest)

BOOST_AUTO_TEST_CASE(sidecar_registers_atomically_and_is_queryable)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("saSaSaSaSaSaSaSaSaSa", 20);
    auto tx = makeBlobTx(sender, 0, 1);
    auto const hash = tx->hash();
    auto sidecar = makeSidecar(1);
    auto const commitment = sidecar.commitments.front();

    BOOST_CHECK(pool.tryAdd(std::move(tx), std::move(sidecar)) == TransactionStatus::None);
    auto fetched = pool.blobSidecar(hash);
    BOOST_REQUIRE(fetched.has_value());
    BOOST_REQUIRE_EQUAL(fetched->commitments.size(), 1);
    BOOST_CHECK(fetched->commitments.front() == commitment);
    BOOST_CHECK_EQUAL(fetched->blobs.front().size(), crypto::kzg::BlobSize);
}

BOOST_AUTO_TEST_CASE(plain_blob_transaction_has_no_sidecar)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("sbSbSbSbSbSbSbSbSbSb", 20);
    auto tx = makeBlobTx(sender, 0, 1);
    auto const hash = tx->hash();
    BOOST_CHECK(pool.tryAdd(std::move(tx)) == TransactionStatus::None);
    BOOST_CHECK(!pool.blobSidecar(hash).has_value());
}

BOOST_AUTO_TEST_CASE(sidecar_dropped_with_its_transaction)
{
    // Capacity eviction: the pool holds one transaction, so admitting a second evicts the
    // cheapest — the blob transaction (its static tip key is 0) — and its sidecar with it.
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .capacity = 1}};
    std::string senderA("scScScScScScScScScSA", 20);
    std::string senderB("scScScScScScScScScSB", 20);
    auto blobTx = makeBlobTx(senderA, 0, 1);
    auto const blobHash = blobTx->hash();
    BOOST_CHECK(pool.tryAdd(std::move(blobTx), makeSidecar(1)) == TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderB, 0, 1, 100)) == TransactionStatus::None);

    BOOST_CHECK(!pool.blobSidecar(blobHash).has_value());

    // Hash removal (the OP build path's removeByHash) clears the sidecar too.
    MemPoolImpl pool2{MemPoolConfig{.chainKind = ChainKind::L1}};
    auto blobTx2 = makeBlobTx(senderA, 0, 1);
    auto const blobHash2 = blobTx2->hash();
    BOOST_CHECK(pool2.tryAdd(std::move(blobTx2), makeSidecar(1)) == TransactionStatus::None);
    pool2.removeByHash(std::vector{blobHash2});
    BOOST_CHECK(!pool2.blobSidecar(blobHash2).has_value());
}

BOOST_AUTO_TEST_CASE(sidecar_dropped_on_expiry)
{
    int64_t now = static_cast<int64_t>(utcTime());
    MemPoolImpl pool{MemPoolConfig{
        .chainKind = ChainKind::L1, .txLifetimeMs = 60 * 1000, .clock = [&now] { return now; }}};
    std::string sender("sdSdSdSdSdSdSdSdSdSd", 20);
    auto stale = makeBlobTx(sender, 0, 1);
    auto const staleHash = stale->hash();
    BOOST_CHECK(pool.tryAdd(std::move(stale), makeSidecar(1)) == TransactionStatus::None);

    now += 9 * 60 * 1000;
    std::string senderB("seSeSeSeSeSeSeSeSeSe", 20);
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderB, 0, 1, 100)) == TransactionStatus::None);
    now += 60 * 1000;
    BOOST_CHECK(pool.tryAdd(makeFeeTx(senderB, 1, 1, 100)) == TransactionStatus::None);
    BOOST_CHECK(!pool.blobSidecar(staleHash).has_value());
}

BOOST_AUTO_TEST_CASE(blob_byte_budget_evicts_the_sidecar_with_its_transaction)
{
    auto sidecar = makeSidecar(1);
    auto const budget = blobSidecarSize(sidecar);
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1, .maxTotalBlobBytes = budget}};
    auto blobTx = makeBlobTx("shShShShShShShShShSh", 0, 1, 1, 100, 100);
    auto const blobHash = blobTx->hash();
    BOOST_REQUIRE(pool.tryAdd(blobTx, std::move(sidecar)) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(pool.blobBytes(), budget);

    auto second = makeBlobTx("siSiSiSiSiSiSiSiSiSi", 0, 1, 2, 100, 100);
    auto const secondHash = second->hash();
    BOOST_REQUIRE(pool.tryAdd(second, makeSidecar(1)) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(pool.size(), 1U);
    BOOST_CHECK(pool.get(std::vector{secondHash})[0]);
    BOOST_CHECK_EQUAL(pool.blobBytes(), budget);
    BOOST_CHECK(!pool.blobSidecar(blobHash));
    BOOST_CHECK(!pool.get(std::vector{blobHash})[0]);
}

BOOST_AUTO_TEST_CASE(blobs_by_versioned_hashes)
{
    MemPoolImpl pool{MemPoolConfig{.chainKind = ChainKind::L1}};
    std::string sender("sfSfSfSfSfSfSfSfSfSf", 20);
    auto tx = makeBlobTx(sender, 0, 2);
    auto sidecar = makeSidecar(2);
    std::vector<crypto::HashType> versionedHashes;
    for (auto const& commitment : sidecar.commitments)
    {
        versionedHashes.push_back(crypto::kzg::versionedHashFromCommitment(bcos::ref(commitment)));
    }
    auto const blobs = sidecar.blobs;
    auto const proofs = sidecar.proofs;
    BOOST_CHECK(pool.tryAdd(std::move(tx), std::move(sidecar)) == TransactionStatus::None);

    crypto::HashType const unknown(
        "0x9999999999999999999999999999999999999999999999999999999999999999");
    std::vector<crypto::HashType> query{versionedHashes[0], unknown, versionedHashes[1]};
    auto items = pool.blobsByVersionedHashes(query);
    BOOST_REQUIRE_EQUAL(items.size(), 3);
    BOOST_REQUIRE(items[0].has_value());
    BOOST_CHECK(!items[1].has_value());
    BOOST_REQUIRE(items[2].has_value());
    BOOST_CHECK(items[0]->blob == blobs[0]);
    BOOST_CHECK(items[0]->proof == proofs[0]);
    BOOST_CHECK(items[2]->blob == blobs[1]);
    // The served pair still verifies under KZG.
    BOOST_CHECK(crypto::kzg::verifyBlobKzgProof(
        bcos::ref(items[0]->blob), bcos::ref(items[0]->commitment), bcos::ref(items[0]->proof)));
}

BOOST_AUTO_TEST_CASE(op_mempool_enforces_capacity_sender_limit_and_lifetime)
{
    MemPoolImpl pool{MemPoolConfig{
        .chainKind = ChainKind::Op, .capacity = 3, .txLifetimeMs = 60'000, .maxTxsPerSender = 2}};
    std::string senderA("11111111111111111111", 20);
    std::string senderB("22222222222222222222", 20);
    std::string senderC("33333333333333333333", 20);
    BOOST_CHECK_THROW(pool.tryAdd(makeBlobTx(senderA, 0, 1)), InvalidBlobTransaction);
    auto a0 = makeFeeTx(senderA, 0, 10, 100);
    auto a1 = makeFeeTx(senderA, 1, 20, 100);
    auto b0 = makeFeeTx(senderB, 0, 40, 100);
    auto b1 = makeFeeTx(senderB, 1, 50, 100);
    BOOST_CHECK(pool.tryAdd(a0) == TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(a1) == TransactionStatus::None);
    BOOST_CHECK(
        pool.tryAdd(makeFeeTx(senderA, 2, 30, 100)) == TransactionStatus::SenderTxLimitExceeded);
    BOOST_CHECK(pool.tryAdd(b0) == TransactionStatus::None);
    BOOST_CHECK(pool.tryAdd(b1) == TransactionStatus::None);
    auto fetched = pool.get(std::vector{a0->hash(), a1->hash(), b0->hash(), b1->hash()});
    BOOST_CHECK(fetched[0]);
    BOOST_CHECK(!fetched[1]);  // the cheapest account loses its nonce suffix
    BOOST_CHECK(fetched[2]);
    BOOST_CHECK(fetched[3]);

    int64_t now = static_cast<int64_t>(utcTime());
    MemPoolImpl expiryPool{MemPoolConfig{
        .chainKind = ChainKind::Op, .txLifetimeMs = 60'000, .clock = [&now] { return now; }}};
    auto stale = makeFeeTx(senderC, 0, 100, 100);
    auto fresh = makeFeeTx(senderB, 0, 1, 100);
    BOOST_CHECK(expiryPool.tryAdd(stale) == TransactionStatus::None);
    now += 9 * 60 * 1000;
    BOOST_CHECK(expiryPool.tryAdd(fresh) == TransactionStatus::None);
    now += 60 * 1000;
    FeeMarketStateStorage state{};
    std::vector<protocol::Transaction::Ptr> sealed;
    expiryPool.seal(100 * kFeeTxGas, state, std::back_inserter(sealed));
    BOOST_REQUIRE_EQUAL(sealed.size(), 1U);
    BOOST_CHECK_EQUAL(sealed[0]->hash(), fresh->hash());
    BOOST_CHECK(!expiryPool.get(std::vector{stale->hash()})[0]);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
