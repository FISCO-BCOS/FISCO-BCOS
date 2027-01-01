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
 * @file AdmitTest.cpp
 * @brief TxValidator::verify -- the checks that have no counterpart in the tree today.
 *
 * The harness these cases run on lives in AdmissionHarness.h, shared with every other admission
 * test file.
 */

#include "AdmissionHarness.h"
#include "bcos-framework/protocol/TxGasModel.h"
#include "bcos-framework/txpool/Constant.h"
#include "bcos-rlp-protocol/Web3TxEnvelope.h"
#include "bcos-tx-validator/Normalize.h"
#include "bcos-tx-validator/TxPoolNonceChecker.h"
#include <boost/test/unit_test.hpp>
#include <memory>

using namespace bcos;
using namespace bcos::protocol;
using namespace bcos::txvalidator;

namespace bcos::test
{
BOOST_AUTO_TEST_SUITE(AdmitTest)

BOOST_AUTO_TEST_CASE(wellFormedTransactionIsAdmitted)
{
    AdmitHarness harness;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// ------------------------------------------------------------ checks with no counterpart today

// A gasLimit that cannot pay the base transaction cost is accepted today, sealed into a block,
// and fails deterministically in the executor with OutOfGasLimit.
BOOST_AUTO_TEST_CASE(gasLimitBelowIntrinsicCostIsRejected)
{
    // Accepted today, sealed into a block, then failed deterministically by the executor with
    // OutOfGasLimit -- a block carrying a transaction that cannot succeed.
    AdmitHarness harness;
    auto tx = admitTx({.gasLimit = 20000});  // below the 21000 base cost
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::OutOfGasLimit);
}

BOOST_AUTO_TEST_CASE(intrinsicGasBoundaryMatchesTheExecutorsCostModel)
{
    AdmitHarness harness;
    const auto calldata = bcos::bytes(100, 0x01);

    // Take the floor from the same function the executor uses rather than restating the
    // formula. Restating it is what the shared header exists to prevent -- and it would be
    // wrong here: with 100 non-zero bytes the intrinsic cost is 22600, but EIP-7623's minimum
    // (21000 + 400 tokens * 10) is 25000, and the transaction is charged the larger one.
    auto probe = admitTx({.gasLimit = 1000000, .data = calldata});
    const auto cost = protocol::gas::compute_tx_intrinsic_cost(EVMC_PRAGUE, *probe);
    const auto floor = static_cast<uint64_t>(std::max(cost.intrinsic, cost.min));
    BOOST_REQUIRE_GT(cost.min, cost.intrinsic);  // the EIP-7623 floor is what binds here

    auto atFloor = admitTx({.gasLimit = floor, .data = calldata});
    BOOST_CHECK(harness.run(*atFloor) == TransactionStatus::None);

    auto belowFloor = admitTx({.gasLimit = floor - 1, .data = calldata});
    BOOST_CHECK(harness.run(*belowFloor) == TransactionStatus::OutOfGasLimit);
}

// EIP-3860. The cap applies to contract CREATION only. The implementation this replaces keyed
// on transaction type alone, so a large call to an already-deployed contract was rejected as if
// its calldata were initcode.
BOOST_AUTO_TEST_CASE(oversizedInitCodeIsRejectedOnCreationOnly)
{
    AdmitHarness harness;
    const auto oversized = bcos::bytes(MAX_INITCODE_SIZE + 1, 0x01);

    auto creation = admitTx({.to = std::nullopt, .data = oversized});
    BOOST_CHECK(harness.run(*creation) == TransactionStatus::MaxInitCodeSizeExceeded);

    // The same payload as calldata to a deployed contract is not initcode. It still fails --
    // this gasLimit cannot pay for that much calldata -- but not with the initcode code, which
    // is the distinction under test.
    auto call = admitTx({.data = oversized});
    BOOST_CHECK(harness.run(*call) != TransactionStatus::MaxInitCodeSizeExceeded);
}

// EIP-3607. A contract address must not be able to originate a transaction.
BOOST_AUTO_TEST_CASE(contractSenderIsRejected)
{
    AdmitHarness harness;
    harness.account.code = {0x60, 0x60, 0x60};
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::SenderNoEOA);
}

BOOST_AUTO_TEST_CASE(contractSenderIsRejectedFromCommittedState)
{
    AdmitHarness harness;
    harness.account.code = {0x60, 0x60, 0x60};
    harness.pendingCost = 0;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::SenderNoEOA);
}

// ... but EIP-7702 delegated code still belongs to an EOA.
BOOST_AUTO_TEST_CASE(delegatedSenderIsAccepted)
{
    AdmitHarness harness;
    harness.account.code.assign(23, 0xaa);
    harness.account.code[0] = 0xef;
    harness.account.code[1] = 0x01;
    harness.account.code[2] = 0x00;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

BOOST_AUTO_TEST_CASE(invalidDelegationLengthsAreRejected)
{
    for (auto const size : {3, 22, 24})
    {
        AdmitHarness harness;
        harness.account.code.assign(size, 0xaa);
        harness.account.code[0] = 0xef;
        harness.account.code[1] = 0x01;
        harness.account.code[2] = 0x00;
        auto tx = admitTx();
        BOOST_CHECK(harness.run(*tx) == TransactionStatus::SenderNoEOA);
    }
}

// EIP-2681.
BOOST_AUTO_TEST_CASE(accountNonceAtMaxIsRejected)
{
    AdmitHarness harness;
    harness.account.nonce = u256(std::numeric_limits<uint64_t>::max());
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::NonceHasMaxValue);
}

BOOST_AUTO_TEST_CASE(alreadyUsedNonceIsRejected)
{
    AdmitHarness harness;
    harness.account.nonce = u256(12);  // fixture nonce is 7
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::NonceCheckFail);
}

BOOST_AUTO_TEST_CASE(nonceBeyondTheQueueWindowIsRejected)
{
    AdmitHarness harness;
    harness.account.nonce = u256(0);
    // Just inside the window: queued, not rejected. Admission keeps future-nonce transactions,
    // unlike execution, which requires an exact match.
    auto inside = admitTx({.nonce = DEFAULT_WEB3_NONCE_CHECK_LIMIT});
    BOOST_CHECK(harness.run(*inside) == TransactionStatus::None);

    auto beyond = admitTx({.nonce = DEFAULT_WEB3_NONCE_CHECK_LIMIT + 1});
    BOOST_CHECK(harness.run(*beyond) == TransactionStatus::NonceCheckFail);
}

// The chain's base fee. Today this is reported as InsufficientFunds, which points the user at
// their balance instead of at their fee cap.
BOOST_AUTO_TEST_CASE(feeCapBelowBaseFeeIsRejectedWithItsOwnCode)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"0xfffffffffff", 0});
    auto tx = admitTx({.maxFeePerGas = 1000, .maxPriorityFeePerGas = 1});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::FeeCapLessThanBaseFee);
}

// A typed transaction on a chain whose revision predates its EIP.
BOOST_AUTO_TEST_CASE(typedTransactionBeforeItsForkIsRejected)
{
    AdmitHarness harness;
    harness.ledgerConfig->setEVMCRevision(EVMC_ISTANBUL);  // pre-Berlin, pre-London
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::TxTypeNotSupported);
}

BOOST_AUTO_TEST_CASE(gasLimitAboveTheChainCapIsRejected)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasLimit({50000, 0});
    auto tx = admitTx({.gasLimit = 60000});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::MaxGasLimitExceeded);
}

// ------------------------------------------------------------ balance, 512-bit

BOOST_AUTO_TEST_CASE(insufficientBalanceIsRejected)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"1", 0});
    harness.account.balance = 1;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
}

BOOST_AUTO_TEST_CASE(validation_exposes_the_atomic_admission_budget)
{
    AdmitHarness harness;
    harness.pendingCost = 0;
    txpool::AdmissionBudget budget;
    auto tx = admitTx();
    BOOST_REQUIRE(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Required,
                      &budget) == TransactionStatus::None);
    BOOST_CHECK(budget.enabled);
    BOOST_CHECK_EQUAL(budget.balance, harness.account.balance);
    BOOST_CHECK_EQUAL(budget.senderNonce.value(), harness.account.nonce.value());
    BOOST_CHECK(budget.basis == protocol::CostBasis::ValueOnly);
    BOOST_CHECK_EQUAL(budget.additionalCost, 0);
    BOOST_CHECK(!budget.fromNonce);
    BOOST_REQUIRE(budget.headHash);
    BOOST_CHECK(*budget.headHash == harness.ledgerConfigState->get()->hash());
}

BOOST_AUTO_TEST_CASE(eestReplayDoesNotEnableTheAdmissionBudget)
{
    AdmitHarness harness;
    harness.account.balance = 0;
    txpool::AdmissionBudget budget;
    auto tx = admitTx();
    BOOST_REQUIRE(harness.run(*tx, AdmissionContext::EESTReplay, SignaturePolicy::Required,
                      &budget) == TransactionStatus::None);
    BOOST_CHECK(!budget.enabled);
}

// The pending balance budget: the sender's pooled transactions are paid before this one, so the
// balance must cover their cost plus this transaction's. A balance that funds exactly two
// fixture transactions admits a third only while at most one is pooled.
BOOST_AUTO_TEST_CASE(pooledCostCountsAgainstTheBalance)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"1", 0});
    // The fixture transaction: gasLimit 100000 at a 30 gwei fee cap plus value 1.
    u512 const cost = u512{100000} * u512{30000000000ULL} + 1;
    harness.account.balance = (cost * 2).convert_to<u256>();

    harness.pendingCost = cost;  // one pooled: this one still fits
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.lastPendingCostSender, std::string(tx->sender()));
    BOOST_CHECK_EQUAL(harness.lastPendingCostNonce, std::string(tx->nonce()));
    BOOST_CHECK(!harness.lastPendingCostFromNonce);

    harness.pendingCost = cost * 2;  // two pooled: the third does not
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);

    harness.pendingCost.reset();  // nothing bound: committed balance alone, as before
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// A block built but not committed has charged its transactions in the pending plane while they
// are still pooled (the OP sequencer between forkchoiceUpdated and newPayload). The budget charges
// the pool, so it must start from the committed balance or those transactions pay twice.
BOOST_AUTO_TEST_CASE(pooledCostIsChargedAgainstTheCommittedBalance)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"1", 0});
    u512 const cost = u512{100000} * u512{30000000000ULL} + 1;
    harness.account.balance = (cost * 2).convert_to<u256>();
    harness.pendingBalance = cost.convert_to<u256>();  // the built block paid for one
    harness.pendingCost = cost;                        // and that one is still pooled

    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);

    // No budget bound (the FISCO lanes): the pending plane still answers.
    harness.pendingCost.reset();
    harness.account.balance = (cost * 10).convert_to<u256>();
    harness.pendingBalance = u256(0);
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
    BOOST_CHECK_GT(harness.accountStateReads(), 0);
}

// The budget reads the balance row on its own: an account funded by a deposit has a balance and
// no nonce row yet, and Ledger::getStorageState answers nullopt for it.
BOOST_AUTO_TEST_CASE(committedBalanceDoesNotNeedANonceRow)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"1", 0});
    harness.accountExists = false;
    harness.account.balance = 0;  // the pending plane holds nothing: only the row below can fund
    harness.pendingCost = u512{0};
    bcos::storage::Entry balance;
    balance.set(u256("0xffffffffffffffffffffffffffff").convert_to<std::string>());
    harness.ledger->setStorageAt(AdmitHarness::senderHex(),
        std::string(ledger::ACCOUNT_TABLE_FIELDS::BALANCE), std::move(balance));

    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// The pending budget is charged on the chain's cost basis, the one Check::Balance charges the
// new transaction on: a free-gas chain (no tx_gas_price) asks the pool for values only, so a
// sender whose balance covers its pooled values is not refused for fee caps the chain never
// debits; a chain with a base fee asks for the full maxCost.
BOOST_AUTO_TEST_CASE(pendingBudgetFollowsTheChainsCostBasis)
{
    AdmitHarness harness;
    harness.pendingCost = u512{1};  // one pooled transfer's value on the free-gas chain
    harness.account.balance = 2;    // funds that value and this transaction's value (1)
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_REQUIRE(harness.lastPendingCostBasis.has_value());
    BOOST_CHECK(*harness.lastPendingCostBasis == protocol::CostBasis::ValueOnly);

    harness.ledgerConfig->setGasPrice({"1", 0});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);  // gas is charged now
    BOOST_CHECK(*harness.lastPendingCostBasis == protocol::CostBasis::MaxCost);
}

// The overflow regression. gasLimit * effectiveGasPrice + value is computed at 512 bits because
// bcos::u256 carries boost::multiprecision::unchecked: at 256 bits the product of the fixture's
// gasLimit and a near-2^256 gas price wraps to a small number and an unfundable transaction is
// admitted. Asserted against the arithmetic directly -- the fixture's own gas price cannot be
// changed without re-signing it.
// The old validateBalance rejected on `balance < required || balance == 0`. The second clause
// is not carried over, and these two cases are why. On a free-gas chain it was unreachable --
// that implementation set skipBalanceCheck and returned before reaching it -- and on a
// gas-charging chain `balance < required` already covers a zero balance, because required is
// then value + gasLimit * gasPrice > 0. What is left is a zero-value transaction on a free-gas
// chain, which costs its sender nothing and which execution accepts.
BOOST_AUTO_TEST_CASE(zeroBalanceSenderMayStillSendAFreeZeroValueTransaction)
{
    AdmitHarness harness;  // tx_gas_price is "0" by default here
    harness.account.balance = 0;
    auto tx = admitTx({.value = 0});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// Free gas does not make `value` free: the old implementation skipped the whole balance check
// when gas was free, so an unfunded transfer was admitted and then failed in the executor.
BOOST_AUTO_TEST_CASE(freeGasStillRequiresTheValueToBeCovered)
{
    AdmitHarness harness;
    harness.account.balance = 0;
    auto tx = admitTx({.value = 5});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
}

BOOST_AUTO_TEST_CASE(feeArithmeticDoesNotWrapAt256Bits)
{
    // bcos::u256 carries boost::multiprecision::unchecked, so gasLimit * gasPrice is reduced mod
    // 2^256 with no signal. This drives a real transaction through checkBalance with a balance
    // sitting BETWEEN the wrapped product and the true one: a 256-bit implementation computes a
    // small requirement and admits it, a 512-bit one computes the real requirement and refuses.
    //
    // Asserting on the arithmetic alone (which an earlier version of this case did) passes
    // whatever checkBalance is implemented in, so it pins nothing.
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"0x1", 0});  // gas is charged

    constexpr uint64_t gasLimit = 100000;
    const auto gasPrice = std::numeric_limits<u256>::max();
    const u256 wrapped = u256(gasLimit) * gasPrice;
    BOOST_REQUIRE_MESSAGE(u512{wrapped} < u512{gasLimit} * u512{gasPrice},
        "the 256-bit product must be strictly smaller than the true one");

    // Clears the wrapped figure by one, nowhere near the real one.
    harness.account.balance = wrapped + 1;

    auto tx = admitTx(
        {.gasLimit = gasLimit, .maxFeePerGas = gasPrice, .maxPriorityFeePerGas = 0, .value = 0});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);
}

// ------------------------------------------------------------ chainId

BOOST_AUTO_TEST_CASE(wrongChainIdIsRejected)
{
    AdmitHarness harness;
    harness.ledgerConfig->setChainId(evmc::bytes32{9999});
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InvalidChainId);
}

// Fail closed. Skipping the check when the chain has no web3_chain_id would accept transactions
// signed for any chain -- today EthEndpoint does exactly that. A holder nothing has published
// to is the one snapshot without a chain id (getLedgerConfig always sets one): the state between
// a node's construction and its first publish. It refuses rather than skips.
BOOST_AUTO_TEST_CASE(missingChainIdConfigRejectsRatherThanSkips)
{
    AdmitHarness harness;
    harness.ledgerConfig.reset();  // publish nothing: the holder stays in its empty state
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InvalidChainId);
}

// The classifier answers three ways and the two cases above drive one of them. A pre-EIP-155
// legacy transaction makes no claim about which chain it is for -- its signing preimage is the
// bare six fields, with no chainId item to compare -- so the check stands down even though the
// chain HAS a configured id, which is what separates this from the case above.
BOOST_AUTO_TEST_CASE(unprotectedLegacyTransactionIsExemptFromTheChainIdCheck)
{
    AdmitHarness harness;
    auto tx = admitTx({.type = rpc::TransactionType::Legacy, .chainId = std::nullopt});
    BOOST_REQUIRE(harness.ledgerConfig->chainId().has_value());
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// The third answer: Malformed, which checkChainId refuses rather than granting it the exemption
// above. It never gets that far -- decoding rejects the same bytes first and normalization
// reports that as Malformed -- so what this pins is the ORDER, not checkChainId's Malformed arm.
// That arm is the second line of a defence whose first line is the decoder, kept because the
// walker and the decoder are only in sync as long as someone keeps them so (Web3TxEnvelope.h
// says exactly that). Should the order ever change, this case turns red and points at the arm
// that then becomes reachable. Blob and deposit envelopes below are pinned the same way.
//
// The mutation is a junk item, not an invalid `v`: a transaction built the way this fixture (and
// the RPC ingress) builds one carries the SIGNING PREIMAGE, with r/s/v in a separate tars field,
// because that is what Web3TarsBridge's encodeForSign produces. A peer chooses its own
// extraTransactionBytes and the block path carries sealed envelopes, so the classifier handles
// both forms; there is simply no v in THESE bytes to corrupt.
BOOST_AUTO_TEST_CASE(malformedEnvelopeIsRejectedBeforeTheChainIdCheck)
{
    AdmitHarness harness;
    auto tx = admitTx({.type = rpc::TransactionType::Legacy});
    auto& envelope = tx->mutableInner().extraTransactionBytes;
    // Short list header (0xc0..0xf7): one length byte, so appending one item is a bump plus a
    // push_back. The REQUIRE says so, rather than assuming it.
    const auto header = static_cast<uint8_t>(envelope.at(0));
    BOOST_REQUIRE(header >= 0xc0 && header < 0xf7);
    envelope.at(0) = static_cast<tars::Char>(header + 1);
    envelope.push_back(static_cast<tars::Char>(0x09));
    // Both halves of the claim: the classifier calls these bytes Malformed, and verify() still
    // answers with normalization's verdict rather than checkChainId's.
    BOOST_REQUIRE(rlp::protocol::classifyWeb3EnvelopeChainId(tx->extraTransactionBytes()).kind ==
                  rlp::protocol::Web3EnvelopeChainIdKind::Malformed);
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::Malformed);
}

/// A ledger whose SYS_CONFIG reads fail outright.
struct SystemConfigUnreadableLedger : FakeLedger
{
    std::size_t systemConfigReads = 0;

    bcos::task::Task<bcos::ledger::SystemConfigEntry> getSystemConfigByKey(
        std::string_view) override
    {
        ++systemConfigReads;
        return []() -> bcos::task::Task<bcos::ledger::SystemConfigEntry> {
            throw std::runtime_error("SYS_CONFIG must not be read at admission");
            co_return bcos::ledger::SystemConfigEntry{};
        }();
    }
};

// The snapshot is the only source of chain configuration: the chain id and the base fee come
// from the LedgerConfig that getLedgerConfig built, not from a per-transaction getSystemConfig.
// Two storage round trips fewer on the hot path, and one source of truth instead of two -- this
// case is what keeps a later check from quietly bringing the second one back.
BOOST_AUTO_TEST_CASE(admissionReadsNoSystemConfig)
{
    AdmitHarness harness;
    auto ledger = std::make_shared<SystemConfigUnreadableLedger>();
    harness.ledger = ledger;
    harness.web3NonceChecker = std::make_shared<CountingWeb3NonceChecker>(harness.ledger);
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(ledger->systemConfigReads, 0);
}

// ------------------------------------------------------------ contexts and policy

// Proposal verification touches NO account state at all -- not balance, not code, not even the
// nonce. Counting the reads is the only way to state that as a test; a status assertion would
// pass just as well with every read still happening.
//
// This is stronger than it was: dropping Web3NonceWindow from the proposal column removed the
// last check that needed a nonce, so the consensus path now runs entirely on the transaction and
// the chain config. Anything that reintroduces a read here puts it on the hot path for every
// transaction of every block, and this case is what says so.
BOOST_AUTO_TEST_CASE(proposalVerificationReadsNoAccountState)
{
    AdmitHarness harness;
    auto tx = admitTx();
    BOOST_CHECK(
        harness.run(*tx, AdmissionContext::ProposalVerification) == TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);
    BOOST_CHECK_EQUAL(harness.accountNonceReads(), 0);
}

// The vulnerability F2 names: nothing downstream re-checks tx.chainId (EthereumTransition.h
// says validate_transaction does not look at that field), so if proposal verification skips it
// a leader can have every follower execute a transaction signed for another chain.
BOOST_AUTO_TEST_CASE(proposalVerificationRejectsAForeignChainId)
{
    AdmitHarness harness;
    harness.ledgerConfig->setChainId(evmc::bytes32{9999});
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx, AdmissionContext::ProposalVerification) ==
                TransactionStatus::InvalidChainId);
}

// Protocol invariants are enforced on the proposal column too -- they cost no account read and
// their answer is the same on every honest node.
BOOST_AUTO_TEST_CASE(proposalVerificationRejectsUnderIntrinsicGas)
{
    AdmitHarness harness;
    auto tx = admitTx({.gasLimit = 20000});
    BOOST_CHECK(harness.run(*tx, AdmissionContext::ProposalVerification) ==
                TransactionStatus::OutOfGasLimit);
}

BOOST_AUTO_TEST_CASE(poolAdmissionReadsTheFullAccountState)
{
    AdmitHarness harness;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
    BOOST_CHECK_GT(harness.accountStateReads(), 0);
}

// Proposal verification skips the checks whose inputs are local state, so a transaction the
// local node would refuse to admit does not fail the whole proposal.
BOOST_AUTO_TEST_CASE(proposalVerificationIgnoresLocalBalance)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"1", 0});
    harness.account.balance = 0;
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);

    auto same = admitTx();
    BOOST_CHECK(
        harness.run(*same, AdmissionContext::ProposalVerification) == TransactionStatus::None);
}

// EEST fixtures use arbitrary nonces and unfunded accounts.
BOOST_AUTO_TEST_CASE(eestReplaySkipsBalanceAndNonceWindowOnly)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"1", 0});
    harness.account.balance = 0;
    harness.account.nonce = u256(999999);
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx, AdmissionContext::EESTReplay) == TransactionStatus::None);

    // The chainId check is NOT relaxed.
    harness.ledgerConfig->setChainId(evmc::bytes32{9999});
    auto wrongChain = admitTx();
    BOOST_CHECK(harness.run(*wrongChain, AdmissionContext::EESTReplay) ==
                TransactionStatus::InvalidChainId);
}

// SignaturePolicy::Disabled drops the sender-dependent checks explicitly, instead of relying on
// the sender happening to be empty -- which today makes every transaction look like it has a
// zero balance.
BOOST_AUTO_TEST_CASE(disabledSignaturePolicySkipsSenderDependentChecks)
{
    AdmitHarness harness;
    harness.ledgerConfig->setGasPrice({"1", 0});
    harness.account.balance = 0;
    harness.account.nonce = u256(999999);
    auto tx = admitTx();
    BOOST_CHECK(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Disabled) ==
                TransactionStatus::None);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);

    // Checks that need no sender still run.
    harness.ledgerConfig->setChainId(evmc::bytes32{9999});
    auto wrongChain = admitTx();
    BOOST_CHECK(harness.run(*wrongChain, AdmissionContext::PoolAdmission,
                    SignaturePolicy::Disabled) == TransactionStatus::InvalidChainId);
}

// Web3PoolNonce is sender-dependent for a reason worth its own case: its key is the PAIR
// (sender, nonce), where BcosPoolNonce's is a nonce value alone. Run with no recovered sender it
// would file every pending Web3 transaction under the empty string, and one sender's nonce would
// then refuse another's.
//
// The reservation here is the one such an admission would have written: nonce 7 under the empty
// sender. A transaction with nonce 7 from a real sender must still be admitted.
BOOST_AUTO_TEST_CASE(disabledSignaturePolicySkipsTheWeb3PendingNonceCheck)
{
    AdmitHarness harness;
    BOOST_REQUIRE(task::syncWait(harness.web3NonceChecker->insertMemoryNonce("", "7")));
    auto tx = admitTx({.nonce = 7});
    BOOST_CHECK(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Disabled) ==
                TransactionStatus::None);
}

// The P0 regression. This transaction is built exactly the way EthEndpoint::sendRawTransaction
// builds one -- constructed directly, so tainted() is true. An implementation that read
// tainted() as "already verified" would admit it despite the broken signature.
BOOST_AUTO_TEST_CASE(taintedTransactionWithABrokenSignatureIsStillRejected)
{
    AdmitHarness harness;
    auto tx = admitTx();
    BOOST_REQUIRE(tx->tainted());
    tx->mutableInner().signature[0] = static_cast<tars::Char>(tx->inner().signature[0] ^ 0x01);
    // The hash commits to the signature, so normalization catches it first; either way it must
    // not be admitted.
    BOOST_CHECK(harness.run(*tx) != TransactionStatus::None);
}

// ------------------------------------------------------------ stages

// The gate stage reads nothing. A transaction refused there -- here by an unrecoverable
// signature, the case a P2P peer can manufacture for free -- costs no account read, which is what
// keeps unauthenticated input cheap to refuse. Pinned by counting, as the proposal case above
// is: a status assertion would pass just as well with the reads still happening.
BOOST_AUTO_TEST_CASE(aRejectionAtTheGateReadsNoAccountState)
{
    AdmitHarness harness;
    auto tx = admitTx({.unrecoverableSignature = true});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InvalidSignature);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);
    BOOST_CHECK_EQUAL(harness.accountNonceReads(), 0);
}

// The system-transaction mark is a property of the transaction (its `to` is a system contract),
// not of any check. The pool-side validator set it inside its signature path, which
// SignaturePolicy::Disabled would switch off along with the signature; it is set before the
// stages run, so the policy cannot reach it.
BOOST_AUTO_TEST_CASE(systemTransactionIsMarkedRegardlessOfSignaturePolicy)
{
    AdmitHarness harness;
    harness.isSystemTx = [](Transaction const&) { return true; };
    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>();
    tx->mutableInner().type = static_cast<tars::Char>(TransactionType::BCOSTransaction);
    tx->mutableInner().data.to = "0x0000000000000000000000000000000000001000";
    tx->mutableInner().data.groupID = "group0";
    tx->mutableInner().data.chainID = "chain0";
    BOOST_REQUIRE(!tx->systemTx());

    BOOST_CHECK(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Disabled) ==
                TransactionStatus::None);
    BOOST_CHECK(tx->systemTx());
}

// ------------------------------------------------------------ every kind, through verify()

// The routing table names five kinds and the cases above drive one of them. These drive the rest,
// so that each kind's own checks are exercised by verify() and not pinned on the table alone.
BOOST_AUTO_TEST_CASE(legacyTransactionIsAdmitted)
{
    AdmitHarness harness;
    auto tx = admitTx({.type = rpc::TransactionType::Legacy});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

BOOST_AUTO_TEST_CASE(accessListTransactionIsAdmitted)
{
    AdmitHarness harness;
    auto tx = admitTx({.type = rpc::TransactionType::EIP2930});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

BOOST_AUTO_TEST_CASE(setCodeTransactionIsAdmitted)
{
    AdmitHarness harness;
    auto tx = admitTx({.type = rpc::TransactionType::EIP7702, .withAuthorization = true});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// EIP-7702: a set-code transaction cannot create a contract, and cannot carry nothing to set.
BOOST_AUTO_TEST_CASE(setCodeTransactionWithoutRecipientIsRejected)
{
    AdmitHarness harness;
    auto tx = admitTx(
        {.type = rpc::TransactionType::EIP7702, .to = std::nullopt, .withAuthorization = true});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::CreateSetCodeTx);
}

BOOST_AUTO_TEST_CASE(setCodeTransactionWithEmptyAuthorizationListIsRejected)
{
    AdmitHarness harness;
    auto tx = admitTx({.type = rpc::TransactionType::EIP7702});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::EmptyAuthorizationList);
}

BOOST_AUTO_TEST_CASE(priorityFeeAboveTheFeeCapIsRejected)
{
    AdmitHarness harness;
    auto tx = admitTx({.maxFeePerGas = 1000, .maxPriorityFeePerGas = 2000});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::TipGreaterThanFeeCap);
}

// A blob or deposit envelope is refused before the table is consulted: normalization classifies
// the envelope and rejects both, so Check::TypeGate's Rejected arm is the second line, not the
// first. What verify() answers for them is pinned here, whichever line answered.
BOOST_AUTO_TEST_CASE(blobAndDepositEnvelopesAreRefused)
{
    AdmitHarness harness;
    auto blob = admitTx();
    blob->mutableInner().extraTransactionBytes.at(0) = 0x03;
    BOOST_CHECK(harness.run(*blob) == TransactionStatus::BlobTxNotAllowed);

    auto deposit = admitTx();
    deposit->mutableInner().extraTransactionBytes.at(0) = 0x7e;
    BOOST_CHECK(harness.run(*deposit) == TransactionStatus::TxTypeNotSupported);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);
}

// ------------------------------------------------------------ blob admission (BlobPolicy::allow)

// The mirror image of the refusal above: with the policy on, a well-formed blob envelope takes
// the Web3Blob column -- the Web3 common set plus the revision gate, the tip rule and "to
// present" -- and a conforming transaction is admitted.
BOOST_AUTO_TEST_CASE(blobTransactionIsAdmittedWhenTheChainAllowsIt)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true};
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = {h256("0x01" + std::string(62, '0'))}});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// Check::Balance charges blob gas at the blob fee cap (geth tx.Cost(), protocol::maxCost): a
// balance that funds exactly gasLimit x fee cap + value refuses the one-blob transaction, and
// one blob's gas more (BLOB_GAS_PER_BLOB = 131072 at maxFeePerBlobGas 1) admits it.
BOOST_AUTO_TEST_CASE(blobGasCountsAgainstTheBalance)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true};
    harness.ledgerConfig->setGasPrice({"1", 0});
    u512 const executionCost = u512{100000} * u512{30000000000ULL} + 1;
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = {h256("0x01" + std::string(62, '0'))}});

    harness.account.balance = executionCost.convert_to<u256>();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InsufficientFunds);

    harness.account.balance = (executionCost + u512{131072}).convert_to<u256>();
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// EIP-4844: a blob transaction cannot create a contract (evmone's CREATE_BLOB_TX).
BOOST_AUTO_TEST_CASE(blobTransactionWithoutRecipientIsRejected)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true};
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .to = std::nullopt,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = {h256("0x01" + std::string(62, '0'))}});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::BlobTxMissingHashes);
}

// EIP-4844: at least one blob (evmone's EMPTY_BLOB_HASHES_LIST). This fires while normalizing,
// before any check runs -- an empty list cannot survive into the mirror.
BOOST_AUTO_TEST_CASE(blobTransactionWithoutBlobsIsRejected)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true};
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844, .maxFeePerBlobGas = 1});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::BlobTxMissingHashes);
}

// EIP-4844: every versioned hash must carry the 0x01 (KZG) version byte (evmone's
// INVALID_BLOB_HASH_VERSION).
BOOST_AUTO_TEST_CASE(blobTransactionWithAWrongHashVersionIsRejected)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true};
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = {h256("0x02" + std::string(62, '0'))}});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::Malformed);
}

// The per-transaction blob bound comes from the policy, not a constant: the schedule's max.
BOOST_AUTO_TEST_CASE(blobTransactionAboveThePerTransactionBlobCapIsRejected)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true, .maxBlobsPerTransaction = 6};
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = h256s(7, h256("0x01" + std::string(62, '0')))});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::Malformed);
}

BOOST_AUTO_TEST_CASE(blobLimitFollowsTheActiveScheduleProvider)
{
    AdmitHarness harness;
    std::size_t limit = 6;
    harness.blobPolicy = {.allow = true, .maxBlobsPerTransactionFn = [&limit] { return limit; }};
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = h256s(7, h256("0x01" + std::string(62, '0')))});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::Malformed);
    limit = 7;
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::None);
}

// TypeByRevision on the Web3Blob kind: EIP-4844 is Cancun, and the harness chain is Prague by
// default, so this needs an explicit step down.
BOOST_AUTO_TEST_CASE(blobTransactionBeforeCancunIsRejected)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true};
    harness.ledgerConfig->setEVMCRevision(EVMC_SHANGHAI);
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = {h256("0x01" + std::string(62, '0'))}});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::TxTypeNotSupported);
}

// evmone routes the blob type through the eip1559 hierarchy for TIP_GT_FEE_CAP, so the admission
// column carries TipNotAboveCap too -- admission stricter or weaker than execution is the failure
// this module exists to prevent.
BOOST_AUTO_TEST_CASE(blobTransactionWithTipAboveTheFeeCapIsRejected)
{
    AdmitHarness harness;
    harness.blobPolicy = {.allow = true};
    auto tx = admitTx({.type = rpc::TransactionType::EIP4844,
        .maxFeePerGas = 1000,
        .maxPriorityFeePerGas = 2000,
        .maxFeePerBlobGas = 1,
        .blobVersionedHashes = {h256("0x01" + std::string(62, '0'))}});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::TipGreaterThanFeeCap);
}

// The gate's `to` format check, on the only kind whose `to` is a free-form string: a Web3 `to`
// is decoded from the envelope and is 20 bytes or empty by construction.
BOOST_AUTO_TEST_CASE(malformedRecipientIsRejectedAtTheGate)
{
    AdmitHarness harness;
    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>();
    tx->mutableInner().type = static_cast<tars::Char>(TransactionType::BCOSTransaction);
    tx->mutableInner().data.to = "0x12";
    tx->mutableInner().data.groupID = "group0";
    tx->mutableInner().data.chainID = "chain0";
    BOOST_CHECK(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Disabled) ==
                TransactionStatus::Malformed);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);
}

// EIP-2. Every ECDSA signature has a twin with s' = n - s over the same message, and recovery
// succeeds on it -- to a different address. Without the low-s rule the same envelope enters the
// pool a second time, under a second sender and a second hash. This is the only place a
// tars-form Web3 transaction from a peer meets the rule: the raw-bytes decode on the RPC
// ingress is not on that path. Without the rule this case reaches the balance check as the
// twin's sender and fails there instead.
BOOST_AUTO_TEST_CASE(highSSignatureIsRejected)
{
    AdmitHarness harness;
    auto tx = admitTx({.highS = true});
    BOOST_CHECK(harness.run(*tx) == TransactionStatus::InvalidSignature);
    BOOST_CHECK_EQUAL(harness.accountStateReads(), 0);
}

// ------------------------------------------------------------ wiring guard

// Two of the constructor's arguments are mandatory and the rest are not, so the difference is
// pinned here. A null snapshot holder would turn every revision-dependent check into a
// stand-down; a null Web3 nonce checker would be dereferenced by the first Web3 transaction's
// account read. Neither can be answered with a transaction status, so neither is allowed to be
// built.
BOOST_AUTO_TEST_CASE(mandatoryCollaboratorsAreRefusedAtConstruction)
{
    AdmitHarness harness;
    auto cryptoSuite = std::make_shared<crypto::CryptoSuite>(std::make_shared<crypto::Keccak256>(),
        std::make_shared<crypto::Secp256k1Crypto>(), nullptr);
    BOOST_CHECK_THROW(TxValidator(cryptoSuite, harness.ledger, nullptr, nullptr,
                          harness.web3NonceChecker, harness.isSystemTx, "group0", "chain0"),
        std::invalid_argument);
    BOOST_CHECK_THROW(TxValidator(cryptoSuite, harness.ledger, harness.ledgerConfigState, nullptr,
                          nullptr, harness.isSystemTx, "group0", "chain0"),
        std::invalid_argument);
}

BOOST_AUTO_TEST_CASE(bcosLedgerNonceWithoutABoundCheckerPasses)
{
    AdmitHarness harness;
    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>();
    tx->mutableInner().type = static_cast<tars::Char>(TransactionType::BCOSTransaction);
    tx->mutableInner().data.to = "0x1234567890123456789012345678901234567890";
    tx->mutableInner().data.groupID = "group0";
    tx->mutableInner().data.chainID = "chain0";
    // The ledger nonce checker is bound only once the pool has read the chain's block limit.
    // Before that there is no window to judge against, and PASSING is the correct answer:
    // execution still enforces the nonce, whereas rejecting would refuse every transaction
    // submitted during startup.
    BOOST_CHECK(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Disabled) ==
                TransactionStatus::None);
}

BOOST_AUTO_TEST_CASE(bcosLedgerNonceVerdictIsPropagated)
{
    AdmitHarness harness;
    harness.ledgerNonceChecker =
        std::make_shared<StubLedgerNonceChecker>(TransactionStatus::BlockLimitCheckFail);
    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>();
    tx->mutableInner().type = static_cast<tars::Char>(TransactionType::BCOSTransaction);
    tx->mutableInner().data.to = "0x1234567890123456789012345678901234567890";
    tx->mutableInner().data.groupID = "group0";
    tx->mutableInner().data.chainID = "chain0";

    BOOST_CHECK(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Disabled) ==
                TransactionStatus::BlockLimitCheckFail);
}

// The pending-nonce set is this node's own pool: a leader's transactions are legitimately absent
// from it, and two honest nodes' pools differ by what each has admitted and not yet sealed. So
// it decides admission but not proposal verification -- the pool-side validator this module
// replaces made the same call with checkTransaction(tx, onlyCheckLedgerNonce = true). The
// routing table now says it (BcosPoolNonce is off the proposal column) and this case pins it
// end to end, with the committed-nonce half still enforced on both paths.
BOOST_AUTO_TEST_CASE(bcosPendingNonceRejectsAdmissionButNotProposals)
{
    AdmitHarness harness;
    auto pool = std::make_shared<TxPoolNonceChecker>();
    pool->insert("pending-nonce");
    harness.txPoolNonceChecker = pool;
    harness.ledgerNonceChecker = std::make_shared<StubLedgerNonceChecker>(TransactionStatus::None);

    auto tx = std::make_shared<bcostars::protocol::TransactionImpl>();
    tx->mutableInner().type = static_cast<tars::Char>(TransactionType::BCOSTransaction);
    tx->mutableInner().data.to = "0x1234567890123456789012345678901234567890";
    tx->mutableInner().data.groupID = "group0";
    tx->mutableInner().data.chainID = "chain0";
    tx->mutableInner().data.nonce = "pending-nonce";

    BOOST_CHECK(harness.run(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Disabled) ==
                TransactionStatus::NonceCheckFail);
    BOOST_CHECK(harness.run(*tx, AdmissionContext::ProposalVerification,
                    SignaturePolicy::Disabled) == TransactionStatus::None);

    // ... and the committed-nonce half is not what let the proposal through: a ledger verdict
    // still fails it.
    harness.ledgerNonceChecker =
        std::make_shared<StubLedgerNonceChecker>(TransactionStatus::NonceCheckFail);
    BOOST_CHECK(harness.run(*tx, AdmissionContext::ProposalVerification,
                    SignaturePolicy::Disabled) == TransactionStatus::NonceCheckFail);
}

// The Web3 counterpart, and the rule this module dropped when it stopped calling the pool-side
// validator's checkWeb3Nonce: a (sender, nonce) pair a pending transaction already holds is
// refused at admission, and ignored on the proposal path where two honest nodes' pools differ.
//
// MemoryStorage reserves the pair with insertMemoryNonce once verify() has passed, and THAT is
// what refuses two concurrent submissions of one pair -- one atomic step, no window. What this
// pins is that the answer is also given here, by a rule the table names, rather than only inside
// that storage call.
BOOST_AUTO_TEST_CASE(web3PendingNonceRejectsAdmissionButNotProposals)
{
    AdmitHarness harness;
    auto first = admitTx();
    BOOST_REQUIRE(harness.run(*first) == TransactionStatus::None);
    // Exactly the call MemoryStorage makes after a successful admission.
    BOOST_REQUIRE(task::syncWait(harness.web3NonceChecker->insertMemoryNonce(
        std::string(first->sender()), std::string(first->nonce()))));

    auto second = admitTx();
    BOOST_CHECK(harness.run(*second) == TransactionStatus::NonceCheckFail);
    BOOST_CHECK(
        harness.run(*second, AdmissionContext::ProposalVerification) == TransactionStatus::None);
}

// A BCOS transaction's hash is NOT recomputed from its data when the wire already carries one:
// TarsHashable.h returns the supplied dataHash verbatim. So signature recovery runs against
// whatever hash the sender put on the wire, and binds the recovered address to data that hash
// does not cover.
//
// Concretely: take any (hash, signature) pair from a victim's broadcast transaction, attach it to
// a body of your own choosing, and admission recovers the victim as the sender. The pool-side
// validator this module replaces defended against exactly this by calling clearSenderAndHash()
// before verify(), which wipes the wire hash and forces recomputation from `data`.
BOOST_AUTO_TEST_CASE(forgedBcosDataHashDoesNotBindTheVictimAsSender)
{
    AdmitHarness harness;
    auto hashImpl = std::make_shared<crypto::Keccak256>();
    auto signatureImpl = std::make_shared<crypto::Secp256k1Crypto>();

    // A legitimate transaction the victim broadcast. Its hash and signature are public.
    bcostars::Transaction victimInner;
    victimInner.data.to = "0x1111111111111111111111111111111111111111";
    victimInner.data.nonce = "1";
    victimInner.data.groupID = "group0";
    victimInner.data.chainID = "chain0";
    auto victim = std::make_shared<bcostars::protocol::TransactionImpl>(
        [inner = std::move(victimInner)]() mutable { return &inner; });
    victim->calculateHash(*hashImpl);
    auto signature = signatureImpl->sign(senderKey(), victim->hash(), true);
    victim->setSignatureData(signature);
    auto const stolenHash = victim->hash();

    // The attacker's body, carrying the victim's hash and signature.
    bcostars::Transaction forgedInner;
    forgedInner.data.to = "0x2222222222222222222222222222222222222222";
    forgedInner.data.nonce = "2";
    forgedInner.data.groupID = "group0";
    forgedInner.data.chainID = "chain0";
    forgedInner.dataHash.assign(stolenHash.begin(), stolenHash.end());
    forgedInner.signature.assign(signature.begin(), signature.end());
    auto forged = std::make_shared<bcostars::protocol::TransactionImpl>(
        [inner = std::move(forgedInner)]() mutable { return &inner; });

    harness.run(*forged, AdmissionContext::PoolAdmission, SignaturePolicy::Required);

    // What the victim's key actually signed.
    auto const victimAddress = signatureImpl->recoverAddress(*hashImpl, stolenHash, ref(signature));

    // The forged body must NOT be attributed to the victim. Admission may still accept it as
    // some other (meaningless) sender -- what must never happen is the victim's address ending
    // up on a body the victim never signed.
    std::string_view const victimView(
        reinterpret_cast<char const*>(victimAddress.data()), victimAddress.size());
    BOOST_CHECK(forged->sender() != victimView);
}

BOOST_AUTO_TEST_SUITE_END()

}  // namespace bcos::test
