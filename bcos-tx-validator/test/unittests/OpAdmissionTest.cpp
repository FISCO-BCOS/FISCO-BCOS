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
 * @file OpAdmissionTest.cpp
 * @brief OP-lane admission: the head base fee is the fee floor, and the balance covers the
 *        rollup cost (Check::L1Cost) -- op-geth txpool/validation.go shape.
 */

#include "AdmissionHarness.h"
#include "bcos-framework/ledger/LedgerConfig.h"
#include <algorithm>
#include <array>
#include <limits>

namespace bcos::test
{
namespace
{
constexpr u256 kGwei = 1000000000ULL;

/// An OP-lane chain: executor_version 3, a head base fee, and tx_gas_price left at a value the
/// OP lane must NOT govern by. The fixture transaction bids maxFee 30 gwei.
struct OpHarness : AdmitHarness
{
    OpHarness()
    {
        ledgerConfig->setExecutorVersion(ledger::OPSTACK_EXECUTOR_VERSION);
        ledgerConfig->setBaseFeePerGas(u256(20) * kGwei);
        ledgerConfig->setGasPrice({"0x0", 0});
    }
    /// tx.Cost() of admitTx(spec): gasLimit * feeCap + value.
    static u256 txCost(TxSpec const& spec = {})
    {
        return u256(spec.gasLimit) * spec.maxFeePerGas + spec.value;
    }
};
}  // namespace

BOOST_AUTO_TEST_SUITE(OpAdmissionTest)

// Acceptance 1: enough for gas * price + value, not for the L1 fee -> refused at the door with
// InsufficientFunds, the status whose RPC text is op-geth's "insufficient funds for gas * price
// + value" (AdmissionError.cpp).
BOOST_AUTO_TEST_CASE(balanceCoveringGasAndValueButNotTheRollupCostIsRejected)
{
    OpHarness harness;
    harness.account.balance = OpHarness::txCost();
    harness.rollupCost = 1;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
    BOOST_CHECK_EQUAL(harness.rollupCostAsks, 1);
}

// The sequencer between forkchoiceUpdated and newPayload: the built block charged the pending
// plane for a transaction still pooled. Check::L1Cost budgets from the committed balance as
// Check::Balance does, so that transaction is not billed twice.
BOOST_AUTO_TEST_CASE(rollupCostBudgetStartsFromTheCommittedBalance)
{
    OpHarness harness;
    u256 const cost = OpHarness::txCost();
    harness.account.balance = cost * 2 + 1;
    harness.pendingBalance = cost + 1;
    harness.pendingCost = u512{cost};
    harness.rollupCost = 1;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);
}

// The pending budget stacks on the rollup cost: the balance must fund the pooled
// transactions, this one's L2 cost AND its L1 fee; one wei short refuses.
BOOST_AUTO_TEST_CASE(pooledCostStacksOnTheRollupCost)
{
    OpHarness harness;
    harness.rollupCost = 123456789;
    harness.pendingCost = u512{OpHarness::txCost()} * 2;
    harness.account.balance = OpHarness::txCost() * 3 + u256(*harness.rollupCost);
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    harness.account.balance -= 1;
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
}

BOOST_AUTO_TEST_CASE(opAdmissionBudgetIncludesRollupCostAndHeadNonce)
{
    OpHarness harness;
    harness.rollupCost = 123456789;
    txpool::AdmissionBudget budget;
    auto tx = admitTx();
    BOOST_REQUIRE(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Required,
                      &budget) == TransactionStatus::None);
    BOOST_CHECK(budget.enabled);
    BOOST_CHECK(budget.basis == protocol::CostBasis::MaxCost);
    BOOST_CHECK_EQUAL(budget.additionalCost, *harness.rollupCost);
    BOOST_REQUIRE(budget.fromNonce);
    BOOST_CHECK_EQUAL(*budget.fromNonce, harness.account.nonce.value());
}

BOOST_AUTO_TEST_CASE(retainedTransactionsAreChargedOnlyWhenPendingAgainstTheHead)
{
    OpHarness harness;
    harness.rollupCost = 1;
    auto const cost = OpHarness::txCost();
    harness.account.balance = cost + 1;
    harness.publishChainConfig();
    auto validator = harness.make();
    auto tx = admitTx();  // nonce 7, immediately after the three retained transactions
    std::array<u256, 3> const retainedNonces{4, 5, 6};
    validator->setPendingCostFn([&](std::string_view, std::string_view, protocol::CostBasis,
                                    std::optional<u256> const& fromNonce) -> u512 {
        auto const count = std::count_if(retainedNonces.begin(), retainedNonces.end(),
            [&](u256 const& nonce) { return !fromNonce || nonce >= *fromNonce; });
        return u512{cost} * count;
    });
    auto verify = [&] {
        return task::syncWait(
            validator->verify(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Required));
    };

    BOOST_CHECK(verify() == TransactionStatus::None);
    // A rewind restores the last retained nonce to the pending budget and its spend to balance.
    harness.account.nonce = 6;
    harness.account.balance += cost;
    BOOST_CHECK(verify() == TransactionStatus::None);
    harness.account.balance -= 1;
    BOOST_CHECK(verify() == TransactionStatus::InsufficientFunds);
}

BOOST_AUTO_TEST_CASE(balanceCoveringTheRollupCostTooIsAdmitted)
{
    OpHarness harness;
    harness.rollupCost = 123456789;
    harness.account.balance = OpHarness::txCost() + u256(*harness.rollupCost);
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.rollupCostAsks, 1);

    // One wei short of the total is the boundary.
    harness.account.balance -= 1;
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
}

// The row is a no-op without a bound callable: the FISCO and L1 lanes bind none. The plain
// balance rule still charges gas on the OP lane -- the head base fee is non-zero even with
// tx_gas_price at "0x0", so gas * feeCap + value is the floor, one wei short of it is refused.
BOOST_AUTO_TEST_CASE(unboundRollupCostLeavesTheBalanceRuleAlone)
{
    OpHarness harness;
    harness.account.balance = OpHarness::txCost();
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.rollupCostAsks, 0);
    harness.account.balance -= 1;
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
}

// The L1 lane binds no callable (Initializer.cpp keys the binding on OPSTACK_EXECUTOR_VERSION),
// so the row stands down there; its fee floor stays tx_gas_price and the head base fee in the
// snapshot is not consulted. The table itself has no lane column: the lane is expressed by
// what is bound and by readChainView's choice of floor.
BOOST_AUTO_TEST_CASE(ethereumLaneKeepsTxGasPriceAsTheFeeFloor)
{
    OpHarness harness;
    harness.ledgerConfig->setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
    harness.ledgerConfig->setBaseFeePerGas(u256(40) * kGwei);  // above the 30 gwei bid
    harness.ledgerConfig->setGasPrice({"0x1", 0});
    harness.account.balance = OpHarness::txCost();
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.rollupCostAsks, 0);
}

// Acceptance 2: the fee floor follows the head base fee block by block. The existing
// FeeCapVsBaseFee row does the work once the chain view reads the head instead of tx_gas_price.
BOOST_AUTO_TEST_CASE(unfinalizedHeadBaseFeeAndNonceFollowForkchoice)
{
    OpHarness harness;
    harness.publishAccount();
    harness.publishChainConfig();  // stays at block 100 and base fee 20
    auto validator = harness.make();
    auto head = std::make_shared<ledger::LedgerConfig>(*harness.ledgerConfig);
    auto sender = harness.account;
    validator->setAdmissionChainStateFn(
        [&](Transaction const&, Check) -> task::Task<AdmissionChainState> {
            co_return AdmissionChainState{
                .config = head, .revision = EVMC_PRAGUE, .sender = sender, .rollupCost = 0};
        });
    auto tx = admitTx();  // maxFee 30 gwei, nonce 7
    auto verify = [&] {
        return task::syncWait(
            validator->verify(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Required));
    };

    head->setBlockNumber(101);
    head->setBaseFeePerGas(u256(40) * kGwei);
    BOOST_CHECK(verify() == TransactionStatus::FeeCapLessThanBaseFee);
    head->setBlockNumber(102);
    head->setBaseFeePerGas(u256(30) * kGwei);
    BOOST_CHECK(verify() == TransactionStatus::None);
    sender.nonce = 8;
    BOOST_CHECK(verify() == TransactionStatus::NonceCheckFail);
    // Rewind both the fee floor and the sender nonce, despite unchanged finalized inputs.
    head = harness.ledgerConfig;
    sender = harness.account;
    BOOST_CHECK(verify() == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.accountNonceReads(), 0);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);
}

// A zero head base fee does not make gas free on the OP lane: execution always verifies
// balance >= gasLimit * maxFeePerGas + value (+ rollup cost), so admission charges the gas term
// too -- a sender covering only `value` is refused. The FISCO and L1 lanes keep the free-gas
// rule: with tx_gas_price "0x0" the same sender is admitted there.
BOOST_AUTO_TEST_CASE(zeroHeadBaseFeeStillChargesGasOnTheOpLane)
{
    OpHarness harness;
    harness.ledgerConfig->setBaseFeePerGas(u256(0));
    harness.account.balance = TxSpec{}.value;  // value covered, gas * feeCap not
    auto tx = admitTx();                       // maxFee 30 gwei > 0
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
    harness.account.balance = OpHarness::txCost();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);

    // Same balance and gas price row on the L1 lane: free gas, admitted.
    harness.ledgerConfig->setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
    harness.account.balance = TxSpec{}.value;
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// The rollup cost reaches the row at 512 bits. Execution adds the L1 fee and the operator fee at
// 512 bits (OpPolicy::additionalMaxCost), so a sender holding exactly 2^256-1 with no gas or
// value cost is refused once the rollup total reaches 2^256 -- a callable saturating that total
// to 2^256-1 would have admitted it.
BOOST_AUTO_TEST_CASE(rollupCostAtOrAbove2To256RejectsAMaxBalanceSender)
{
    OpHarness harness;
    harness.ledgerConfig->setBaseFeePerGas(u256(0));  // FeeCapVsBaseFee stands down
    harness.account.balance = std::numeric_limits<u256>::max();
    auto tx = admitTx({.maxFeePerGas = 0, .maxPriorityFeePerGas = 0, .value = 0});

    harness.rollupCost = std::numeric_limits<u256>::max();  // the saturated figure: admitted
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);

    harness.rollupCost = u512{1} << 256;  // the true figure: refused
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
    BOOST_CHECK_EQUAL(harness.rollupCostAsks, 2);
}

// tx_gas_price is a FISCO governance row; on the OP lane it neither rejects nor admits.
BOOST_AUTO_TEST_CASE(txGasPriceDoesNotGovernTheOpLane)
{
    OpHarness harness;
    harness.ledgerConfig->setGasPrice({"0xfffffffffff", 0});  // would reject under the old rule
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// Only pool admission prices the envelope: a proposal is judged against pre-block state, where
// the balance rules are off, and a replay fixture has no funded accounts.
BOOST_AUTO_TEST_CASE(proposalAndReplayContextsDoNotPriceTheRollupCost)
{
    OpHarness harness;
    harness.account.balance = 0;
    harness.rollupCost = 1;
    auto tx = admitTx({.value = 0});
    BOOST_CHECK(
        harness.run(*tx, AdmissionContext::ProposalVerification) == TransactionStatus::None);
    BOOST_CHECK(harness.run(*tx, AdmissionContext::EESTReplay) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.rollupCostAsks, 0);
}

// Acceptance 3: the entrance refusals for deposits and blobs are untouched by the new row -- and
// neither reaches it.
BOOST_AUTO_TEST_CASE(depositAndBlobEnvelopesStayRefusedOnTheOpLane)
{
    OpHarness harness;
    harness.rollupCost = 1;
    auto blob = admitTx();
    blob->mutableInner().extraTransactionBytes.at(0) = 0x03;
    BOOST_CHECK(harness.run(*blob) == TransactionStatus::BlobTxNotAllowed);

    auto deposit = admitTx();
    deposit->mutableInner().extraTransactionBytes.at(0) = 0x7e;
    BOOST_CHECK(harness.run(*deposit) == TransactionStatus::TxTypeNotSupported);
    BOOST_CHECK_EQUAL(harness.rollupCostAsks, 0);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
