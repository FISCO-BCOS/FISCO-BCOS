/**
 *  Copyright (C) 2025 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */

#include "bcos-mempool/MemPoolImpl.h"
#include "bcos-tars-protocol/protocol/TransactionImpl.h"
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-framework/ledger/EVMAccount.h>
#include <bcos-framework/mempool/MemPool.h>
#include <bcos-framework/transaction-executor/StateKey.h>
#include <bcos-task/Wait.h>
#include <bcos-utilities/Common.h>
#include <boost/test/unit_test.hpp>
#include <algorithm>
#include <chrono>
#include <future>
#include <iterator>
#include <ranges>
#include <thread>
#include <unordered_map>

using namespace bcos;
using namespace bcos::txpool;
using namespace bcos::protocol;
using namespace bcos::crypto;
using namespace bcos::executor_v1;

namespace bcos::test
{
struct MapStateStorage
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
        if constexpr (std::ranges::sized_range<Keys>)
        {
            results.reserve(std::ranges::size(keys));
        }
        else
        {
            results.reserve(std::ranges::distance(keys));
        }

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

struct BlockingNonceState : MapStateStorage
{
    std::promise<void> entered;
    std::promise<void> release;

    task::Task<std::optional<Value>> readOne(StateKeyView key)
    {
        entered.set_value();
        release.get_future().wait();
        co_return co_await MapStateStorage::readOne(key);
    }
};

static_assert(mempool::MemPool<MemPoolImpl, MapStateStorage>);

static bytes toBytes(std::string_view s)
{
    return {reinterpret_cast<const byte*>(s.data()),
        reinterpret_cast<const byte*>(s.data()) + s.size()};
}

class TestTransactionImpl : public bcostars::protocol::TransactionImpl
{
public:
    void markClean() { setTainted(false); }
};

/// seal() budgets by gas: every test transaction declares a plain-transfer gas limit so
/// a budget of N * kTxGas admits exactly N of them.
constexpr int64_t kTxGas = 21000;

static protocol::Transaction::Ptr makeTxWithGas(
    std::string_view senderBytes, int64_t nonce, int64_t gasLimit)
{
    auto tx = std::make_shared<TestTransactionImpl>();
    tx->mutableInner().data.to.assign(senderBytes.begin(), senderBytes.end());
    tx->mutableInner().data.gasLimit = gasLimit;
    tx->setNonce(std::to_string(nonce));
    tx->forceSender(toBytes(senderBytes));
    Keccak256 hasher;
    tx->calculateHash(hasher);
    tx->markClean();
    tx->setImportTime(nonce);
    return tx;
}

static protocol::Transaction::Ptr makeTx(std::string_view senderBytes, int64_t nonce)
{
    return makeTxWithGas(senderBytes, nonce, kTxGas);
}

// The mempool stores senders as raw address bytes (TransactionImpl::sender), while
// EVMAccount resolves accounts under the lower-case hex path via the evmc_address
// overload — the same path the executor writes/reads and MemPoolImpl::seal/remove now
// use. These helpers must therefore build an evmc_address, not pass the raw bytes
// through the string_view overload (which would compute a wrong table path).
static evmc_address senderToEvmc(std::string_view sender)
{
    evmc_address addr{};
    std::copy_n(sender.begin(),
        std::min(sender.size(), static_cast<std::size_t>(sizeof(addr.bytes))), addr.bytes);
    return addr;
}

static std::optional<std::string> readNonce(MapStateStorage& s, std::string_view sender)
{
    ledger::account::EVMAccount acc{
        s, senderToEvmc(sender), bcos::ledger::account::AddressTableMode::Hex};
    return task::syncWait(acc.nonce());
}

static void setNonce(MapStateStorage& s, std::string_view sender, std::string nonce)
{
    ledger::account::EVMAccount acc{
        s, senderToEvmc(sender), bcos::ledger::account::AddressTableMode::Hex};
    task::syncWait(acc.setNonce(std::move(nonce)));
}

BOOST_AUTO_TEST_SUITE(MemPoolImplTest)

BOOST_AUTO_TEST_CASE(add_rejects_blob_web3_transaction)
{
    // Second type-3 gate behind the RPC entry: a Web3 transaction whose signing payload
    // carries the EIP-4844 type byte is rejected by the mempool itself.
    MemPoolImpl pool;
    auto tx = std::make_shared<TestTransactionImpl>();
    tx->mutableInner().type = static_cast<int>(bcos::protocol::TransactionType::Web3Transaction);
    bcos::bytes const blobPayload{0x03, 0x01, 0x02};
    tx->mutableInner().extraTransactionBytes.assign(blobPayload.begin(), blobPayload.end());
    tx->markClean();

    BOOST_CHECK_THROW(
        pool.add(std::vector{protocol::Transaction::Ptr(tx)}), InvalidBlobTransaction);
}

BOOST_AUTO_TEST_CASE(seal_single_sender_contiguous)
{
    MemPoolImpl pool;
    std::string sender("aaaaaaaaaaaaaaaaaaaa", 20);
    std::vector<protocol::Transaction::Ptr> txs;
    txs.emplace_back(makeTx(sender, 0));
    txs.emplace_back(makeTx(sender, 1));
    txs.emplace_back(makeTx(sender, 2));
    pool.add(txs);

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(100 * kTxGas, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 3);
    // seal() is read-only: it must not create or advance the account nonce in `state`.
    auto nonce = readNonce(state, sender);
    BOOST_CHECK(!nonce.has_value());
}

BOOST_AUTO_TEST_CASE(seal_does_not_hold_the_pool_lock_during_state_reads)
{
    MemPoolImpl pool;
    std::string sender("aaaaaaaaaaaaaaaaaaaa", 20);
    pool.add(std::vector{makeTx(sender, 0)});
    BlockingNonceState state;
    std::vector<protocol::Transaction::Ptr> sealed;
    auto sealing = std::async(
        std::launch::async, [&] { pool.seal(kTxGas, state, std::back_inserter(sealed)); });
    state.entered.get_future().wait();

    std::string other("bbbbbbbbbbbbbbbbbbbb", 20);
    auto admission = std::async(std::launch::async, [&] { return pool.tryAdd(makeTx(other, 0)); });
    auto const admittedWhileBlocked =
        admission.wait_for(std::chrono::milliseconds{100}) == std::future_status::ready;
    state.release.set_value();
    sealing.wait();
    BOOST_CHECK(admittedWhileBlocked);
    BOOST_CHECK(admission.get() == TransactionStatus::None);
    BOOST_REQUIRE_EQUAL(sealed.size(), 1U);
}

BOOST_AUTO_TEST_CASE(seal_limit_within_single_sender)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    constexpr int kSealLimit = 2;
    std::string sender("LLLLLLLLLLLLLLLLLLLL", kSenderBytes);

    std::vector<protocol::Transaction::Ptr> txsA{
        makeTx(sender, 0), makeTx(sender, 1), makeTx(sender, 2)};
    pool.add(txsA);
    std::string otherSender("MMMMMMMMMMMMMMMMMMMM", kSenderBytes);
    pool.add(std::vector{makeTx(otherSender, 0)});

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(kSealLimit * kTxGas, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 2);
    auto nonces = std::ranges::views::transform(out, [](auto& txPtr) {
        return std::stoll(std::string(txPtr->nonce()));
    }) | std::ranges::to<std::vector>();
    std::ranges::sort(nonces);
    BOOST_CHECK(nonces[0] == 0 && nonces[1] == 1);

    // seal() is read-only: no sender nonce is created or advanced in `state`.
    auto nonceA = readNonce(state, sender);
    BOOST_CHECK(!nonceA.has_value());
    auto nonceB = readNonce(state, otherSender);
    BOOST_CHECK(!nonceB.has_value());
}

BOOST_AUTO_TEST_CASE(seal_limit_across_senders)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    constexpr int kSealLimit = 2;
    std::string senderA("NNNNNNNNNNNNNNNNNNNN", kSenderBytes);
    std::string senderB("OOOOOOOOOOOOOOOOOOOO", kSenderBytes);

    pool.add(std::vector{makeTx(senderA, 0), makeTx(senderA, 2), makeTx(senderB, 0)});

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(kSealLimit * kTxGas, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 2);
    bool foundA0 = false;
    bool foundB0 = false;
    for (auto& txPtr : out)
    {
        auto senderStr = std::string(txPtr->sender());
        auto nonceVal = std::stoll(std::string(txPtr->nonce()));
        if (senderStr == senderA && nonceVal == 0)
        {
            foundA0 = true;
        }
        if (senderStr == senderB && nonceVal == 0)
        {
            foundB0 = true;
        }
    }
    BOOST_CHECK(foundA0);
    BOOST_CHECK(foundB0);

    // seal() is read-only: no sender nonce is created or advanced in `state`.
    auto nonceA = readNonce(state, senderA);
    BOOST_CHECK(!nonceA.has_value());
    auto nonceB = readNonce(state, senderB);
    BOOST_CHECK(!nonceB.has_value());
}

BOOST_AUTO_TEST_CASE(seal_limit_exact_boundary)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string sender("PPPPPPPPPPPPPPPPPPPP", kSenderBytes);
    pool.add(std::vector{makeTx(sender, 0), makeTx(sender, 1)});

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(2 * kTxGas, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 2);
    // seal() is read-only: it must not create or advance the account nonce in `state`.
    auto nonce = readNonce(state, sender);
    BOOST_CHECK(!nonce.has_value());
}

BOOST_AUTO_TEST_CASE(seal_multiple_senders_and_gaps)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string senderA("QQQQQQQQQQQQQQQQQQQQ", kSenderBytes);
    std::string senderB("RRRRRRRRRRRRRRRRRRRR", kSenderBytes);

    pool.add(std::vector{makeTx(senderA, 0), makeTx(senderA, 2), makeTx(senderA, 3),
        makeTx(senderB, 1), makeTx(senderB, 2)});

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(10 * kTxGas, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 1);
    BOOST_CHECK_EQUAL(std::string(out.front()->sender()), senderA);
    BOOST_CHECK_EQUAL(std::string(out.front()->nonce()), "0");

    // seal() is read-only: no sender nonce is created or advanced in `state`.
    auto nonceA = readNonce(state, senderA);
    BOOST_CHECK(!nonceA.has_value());
    auto nonceB = readNonce(state, senderB);
    BOOST_CHECK(!nonceB.has_value());
}

BOOST_AUTO_TEST_CASE(seal_with_existing_ledger_nonce)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string sender("SSSSSSSSSSSSSSSSSSSS", kSenderBytes);
    pool.add(std::vector{makeTx(sender, 0), makeTx(sender, 1), makeTx(sender, 2)});

    MapStateStorage state{};
    setNonce(state, sender, "1");

    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(10 * kTxGas, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 2);
    auto nonces = std::ranges::views::transform(out, [](auto& txPtr) {
        return std::stoll(std::string(txPtr->nonce()));
    }) | std::ranges::to<std::vector>();
    std::ranges::sort(nonces);
    BOOST_CHECK(nonces == std::vector<long long>({1, 2}));

    auto nonce = readNonce(state, sender);
    BOOST_CHECK(nonce.has_value());
    // seal() is read-only: the pre-existing ledger nonce is left untouched.
    BOOST_CHECK_EQUAL(nonce.value(), "1");
}

BOOST_AUTO_TEST_CASE(remove_by_state_drops_confirmed)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string senderA("TTTTTTTTTTTTTTTTTTTT", kSenderBytes);
    std::string senderB("UUUUUUUUUUUUUUUUUUUU", kSenderBytes);
    auto a0 = makeTx(senderA, 0);
    auto a1 = makeTx(senderA, 1);
    auto a2 = makeTx(senderA, 2);
    auto b0 = makeTx(senderB, 0);
    pool.add(std::vector{a0, a1, a2, b0});

    MapStateStorage state{};
    setNonce(state, senderA, "2");

    pool.remove(state);

    auto fetched = pool.get(std::vector{a0->hash(), a1->hash(), a2->hash(), b0->hash()});
    BOOST_CHECK(!fetched[0]);
    BOOST_CHECK(!fetched[1]);
    BOOST_CHECK(fetched[2]);
    BOOST_CHECK(fetched[3]);
}

BOOST_AUTO_TEST_CASE(remove_by_hashes_respects_per_sender_max)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string senderA("VVVVVVVVVVVVVVVVVVVV", kSenderBytes);
    std::string senderB("WWWWWWWWWWWWWWWWWWWW", kSenderBytes);
    auto a0 = makeTx(senderA, 0);
    auto a1 = makeTx(senderA, 1);
    auto a2 = makeTx(senderA, 2);
    auto b0 = makeTx(senderB, 0);
    auto b1 = makeTx(senderB, 1);
    pool.add(std::vector{a0, a1, a2, b0, b1});

    pool.remove(std::vector{a1->hash(), b0->hash()});

    auto fetched =
        pool.get(std::vector{a0->hash(), a1->hash(), a2->hash(), b0->hash(), b1->hash()});
    BOOST_CHECK(!fetched[0]);
    BOOST_CHECK(!fetched[1]);
    BOOST_CHECK(fetched[2]);
    BOOST_CHECK(!fetched[3]);
    BOOST_CHECK(fetched[4]);
}

// removeByHash drops exactly the named transactions. Contrast with the case above: the same
// input (a1's hash) must leave a0 in the pool, because the OP payload builder evicts one
// transaction that failed inside a candidate block and the sender's lower nonces are still
// valid.
BOOST_AUTO_TEST_CASE(remove_by_hash_keeps_lower_nonces_of_the_same_sender)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string senderA("VVVVVVVVVVVVVVVVVVVV", kSenderBytes);
    std::string senderB("WWWWWWWWWWWWWWWWWWWW", kSenderBytes);
    auto a0 = makeTx(senderA, 0);
    auto a1 = makeTx(senderA, 1);
    auto a2 = makeTx(senderA, 2);
    auto b0 = makeTx(senderB, 0);
    pool.add(std::vector{a0, a1, a2, b0});

    pool.removeByHash(std::vector{a1->hash()});

    auto fetched = pool.get(std::vector{a0->hash(), a1->hash(), a2->hash(), b0->hash()});
    BOOST_CHECK(fetched[0]);   // lower nonce survives -- remove(hashes) would have dropped it
    BOOST_CHECK(!fetched[1]);  // only the named transaction is gone
    BOOST_CHECK(fetched[2]);
    BOOST_CHECK(fetched[3]);
}

BOOST_AUTO_TEST_CASE(get_returns_in_order_with_null_for_missing)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string sender("XXXXXXXXXXXXXXXXXXXX", kSenderBytes);
    auto tx0 = makeTx(sender, 0);
    auto tx1 = makeTx(sender, 1);
    pool.add(std::vector{tx0, tx1});

    auto missingHash = h256("1234567890123456789012345678901234567890123456789012345678901234");
    auto fetched = pool.get(std::vector{tx1->hash(), missingHash, tx0->hash()});

    BOOST_CHECK_EQUAL(fetched.size(), 3);
    BOOST_REQUIRE(fetched[0]);
    BOOST_CHECK_EQUAL(fetched[0]->hash(), tx1->hash());
    BOOST_CHECK(!fetched[1]);
    BOOST_REQUIRE(fetched[2]);
    BOOST_CHECK_EQUAL(fetched[2]->hash(), tx0->hash());
}

BOOST_AUTO_TEST_CASE(get_duplicate_hashes_returns_duplicates)
{
    MemPoolImpl pool;
    constexpr int kSenderBytes = 20;
    std::string sender("YYYYYYYYYYYYYYYYYYYY", kSenderBytes);
    auto tx0 = makeTx(sender, 0);
    pool.add(std::vector{tx0});

    auto fetched = pool.get(std::vector{tx0->hash(), tx0->hash()});

    BOOST_CHECK_EQUAL(fetched.size(), 2);
    BOOST_REQUIRE(fetched[0]);
    BOOST_REQUIRE(fetched[1]);
    BOOST_CHECK_EQUAL(fetched[0]->hash(), tx0->hash());
    BOOST_CHECK_EQUAL(fetched[1]->hash(), tx0->hash());
}

BOOST_AUTO_TEST_CASE(get_empty_input_returns_empty)
{
    MemPoolImpl pool;
    auto fetched = pool.get(std::vector<bcos::crypto::HashType>{});
    BOOST_CHECK(fetched.empty());
}

BOOST_AUTO_TEST_CASE(testAddNullTransaction)
{
    MemPoolImpl pool;
    pool.add(std::vector<protocol::Transaction::Ptr>{nullptr});
    auto fetched = pool.get(std::vector<bcos::crypto::HashType>{});
    BOOST_CHECK(fetched.empty());
}

BOOST_AUTO_TEST_CASE(testAddEmptyHashTransaction)
{
    MemPoolImpl pool;
    auto tx = std::make_shared<TestTransactionImpl>();
    tx->setNonce("0");
    tx->markClean();
    pool.add(std::vector<protocol::Transaction::Ptr>{tx});
    auto fetched = pool.get(std::vector<bcos::crypto::HashType>{});
    BOOST_CHECK(fetched.empty());
}

BOOST_AUTO_TEST_CASE(testAddInvalidNonceTransaction)
{
    MemPoolImpl pool;
    auto tx = makeTx(std::string(20, 'Z'), 0);
    tx->setNonce("invalid");
    pool.add(std::vector{tx});
    auto fetched = pool.get(std::vector{tx->hash()});
    BOOST_CHECK_EQUAL(fetched.size(), 1);
    BOOST_CHECK(!fetched.front());
}

BOOST_AUTO_TEST_CASE(testAddTaintedTransaction)
{
    MemPoolImpl pool;
    auto tx = std::make_shared<TestTransactionImpl>();
    tx->mutableInner().data.to.assign(20, 'a');
    tx->setNonce("0");
    tx->forceSender(bytes(20, byte{'a'}));
    Keccak256 hasher;
    tx->calculateHash(hasher);
    BOOST_CHECK_THROW(
        pool.add(std::vector<protocol::Transaction::Ptr>{tx}), InvalidTaintedTransaction);
}


// Gas budget, not a count: three 21000-gas transfers against a 42000 budget seal exactly the
// first two nonces; the third stays pooled for the next block (the block the executor is
// handed already fits — no culprit eviction and no whole-block rerun).
BOOST_AUTO_TEST_CASE(seal_gas_budget_fits_two_of_three)
{
    MemPoolImpl pool;
    std::string sender("TTTTTTTTTTTTTTTTTTTT", 20);
    pool.add(std::vector{makeTx(sender, 0), makeTx(sender, 1), makeTx(sender, 2)});

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(2 * kTxGas, state, std::back_inserter(out));

    BOOST_REQUIRE_EQUAL(out.size(), 2);
    auto nonces = std::ranges::views::transform(out, [](auto& txPtr) {
        return std::stoll(std::string(txPtr->nonce()));
    }) | std::ranges::to<std::vector>();
    std::ranges::sort(nonces);
    BOOST_CHECK(nonces == std::vector<long long>({0, 1}));
}

// A head that does not fit ends only its sender's run: the other sender's transfer still
// fills the remaining budget, and the oversized sender's later nonce cannot jump the gap.
BOOST_AUTO_TEST_CASE(seal_gas_budget_skips_sender_that_does_not_fit)
{
    MemPoolImpl pool;
    std::string big("UUUUUUUUUUUUUUUUUUUU", 20);
    std::string small("VVVVVVVVVVVVVVVVVVVV", 20);
    pool.add(std::vector{makeTxWithGas(big, 0, 50000), makeTx(big, 1), makeTx(small, 0)});

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(40000, state, std::back_inserter(out));

    BOOST_REQUIRE_EQUAL(out.size(), 1);
    BOOST_CHECK_EQUAL(std::string(out.front()->sender()), small);
}

// No count ceiling: 1500 transfers of 21000 gas fill a 31.5M-gas block in one seal (the old
// constant capped every block at 1000 transactions regardless of gas).
BOOST_AUTO_TEST_CASE(seal_gas_budget_30m_takes_1500_small_transfers)
{
    MemPoolImpl pool;
    std::vector<protocol::Transaction::Ptr> txs;
    for (int senderIndex = 0; senderIndex < 15; ++senderIndex)
    {
        std::string sender(20, static_cast<char>('a' + senderIndex));
        for (int64_t nonce = 0; nonce < 100; ++nonce)
        {
            txs.push_back(makeTxWithGas(sender, nonce, 21000));
        }
    }
    pool.add(txs);

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(31500000, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 1500);
}

// A transaction that declares no gas (gasLimit 0, legal for FISCO transactions on the lanes
// that do not meter gas) still spends c_minSealGas of the budget: a budget that never
// decreased would seal the whole pool into one block.
BOOST_AUTO_TEST_CASE(seal_charges_zero_gas_transactions_the_floor)
{
    MemPoolImpl pool;
    std::string sender(20, 'z');
    std::vector<protocol::Transaction::Ptr> txs;
    for (int64_t nonce = 0; nonce < 30; ++nonce)
    {
        txs.push_back(makeTxWithGas(sender, nonce, 0));
    }
    pool.add(txs);

    MapStateStorage state{};
    std::vector<protocol::Transaction::Ptr> out;
    pool.seal(10 * c_minSealGas, state, std::back_inserter(out));

    BOOST_CHECK_EQUAL(out.size(), 10);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test