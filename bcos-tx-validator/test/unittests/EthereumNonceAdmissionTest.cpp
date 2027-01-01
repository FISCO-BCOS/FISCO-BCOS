// FISCO BCOS
// SPDX-License-Identifier: Apache-2.0

#include "AdmissionHarness.h"
#include "bcos-framework/ledger/EVMAccount.h"
#include "bcos-framework/storage/LegacyStorageMethods.h"
#include "bcos-framework/storage/Serialize.h"
#include "bcos-framework/testutils/ScopedNodeAddressTableMode.h"
#include "bcos-framework/testutils/faker/FakeBlock.h"
#include "bcos-framework/transaction-executor/StateKey.h"
#include "bcos-framework/txpool/Constant.h"
#include "bcos-ledger/Ledger.h"
#include <bcos-table/src/StateStorage.h>
#include <magic_enum/magic_enum.hpp>

namespace bcos::test
{
namespace
{
class EthereumNonceAdmission
{
public:
    EthereumNonceAdmission()
    {
        auto cryptoSuite = createNormalCryptoSuite();
        auto ledger = std::make_shared<bcos::ledger::Ledger>(
            createBlockFactory(cryptoSuite), m_storage, /*blockLimit=*/1000);
        auto const version = bcos::ledger::ETHEREUM_EXECUTOR_VERSION;
        writeRow(bcos::ledger::SYS_CONFIG,
            magic_enum::enum_name(bcos::ledger::SystemConfig::executor_version),
            storage::Entry{storage::serialize::encode(
                bcos::ledger::SystemConfigEntry{std::to_string(version), 0})});
        writeRow(bcos::ledger::SYS_CURRENT_STATE, bcos::ledger::SYS_KEY_CURRENT_NUMBER,
            storage::Entry{"100"});

        auto config = std::make_shared<bcos::ledger::LedgerConfig>();
        config->setExecutorVersion(version);
        config->setChainId(evmc::bytes32{kChainId});
        config->setGasPrice({"0", 0});
        config->setBlockNumber(100);
        config->setGasLimit({3000000000ULL, 0});
        config->setEVMCRevision(EVMC_PRAGUE);
        auto configState = std::make_shared<bcos::ledger::LedgerConfigState>();
        configState->set(std::move(config));

        auto nonceChecker = std::make_shared<Web3NonceChecker>(ledger,
            [storage = m_storage](std::string_view sender) -> task::Task<std::optional<u256>> {
                auto const table = bcos::ledger::account::ethLaneAccountTableName(
                    Address{sender, Address::FromBinary, Address::AcquireEqual});
                auto const entry = co_await storage2::readOne(*storage,
                    executor_v1::StateKeyView{table, bcos::ledger::ACCOUNT_TABLE_FIELDS::NONCE});
                if (!entry)
                {
                    co_return std::nullopt;
                }
                co_return u256(entry->get());
            });
        m_validator = std::make_unique<TxValidator>(
            std::move(cryptoSuite), std::move(ledger), std::move(configState), nullptr,
            std::move(nonceChecker), [](Transaction const&) { return false; }, "group0", "chain0",
            BlobPolicy{}, bcos::ledger::EvmcRevisionSchedule{});
        m_scheduler->balance = u256("1000000000000000000000");
        m_validator->setScheduler(m_scheduler);
    }

    void setCommittedNonce(uint64_t nonce)
    {
        writeRow(m_accountTable, bcos::ledger::ACCOUNT_TABLE_FIELDS::NONCE,
            storage::Entry{std::to_string(nonce)});
    }

    void clearCommittedNonce()
    {
        storage::Entry deleted;
        deleted.setStatus(storage::Entry::DELETED);
        writeRow(m_accountTable, bcos::ledger::ACCOUNT_TABLE_FIELDS::NONCE, std::move(deleted));
    }

    TransactionStatus admit(uint64_t nonce)
    {
        auto tx = admitTx({.nonce = nonce});
        return task::syncWait(
            m_validator->verify(*tx, AdmissionContext::PoolAdmission, SignaturePolicy::Required));
    }

    void useCommittedState()
    {
        setCommittedNonce(7);
        writeRow(m_accountTable, bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE,
            storage::Entry{"1000000000000000000000"});
        m_validator->setPendingCostFn([](std::string_view, std::string_view, protocol::CostBasis,
                                          std::optional<u256> const&) { return u512{0}; });
    }

    void seedHashAddressedContractCode()
    {
        useCommittedState();
        writeRow(m_accountTable, bcos::ledger::ACCOUNT_TABLE_FIELDS::CODE_HASH,
            storage::Entry{std::string(32, '\1')});
        writeRow(bcos::ledger::SYS_CODE_BINARY, std::string(32, '\1'),
            storage::Entry{std::string("60006000")});
    }

    void seedLegacyContractCode()
    {
        useCommittedState();
        writeRow(m_accountTable, bcos::ledger::ACCOUNT_TABLE_FIELDS::CODE,
            storage::Entry{std::string("60006000")});
    }

private:
    void writeRow(std::string_view table, std::string_view key, storage::Entry entry)
    {
        task::syncWait(storage2::writeOne(*m_storage,
            executor_v1::StateKey{std::string(table), std::string(key)}, std::move(entry)));
    }

    ScopedNodeAddressTableMode m_modeGuard{bcos::ledger::account::AddressTableMode::Hex};
    std::string m_accountTable =
        bcos::ledger::account::ethLaneAccountTableName(Address{AdmitHarness::senderHex()});
    std::shared_ptr<storage::StateStorage> m_storage =
        std::make_shared<storage::StateStorage>(nullptr, false);
    std::shared_ptr<CountingScheduler> m_scheduler = std::make_shared<CountingScheduler>();
    std::unique_ptr<TxValidator> m_validator;
};
}  // namespace

BOOST_FIXTURE_TEST_SUITE(EthereumNonceAdmissionTest, EthereumNonceAdmission)

BOOST_AUTO_TEST_CASE(admissionFollowsCommittedNoncePastTheOriginalWindow)
{
    constexpr uint64_t startNonce = 5;
    constexpr uint64_t nextNonce = startNonce + DEFAULT_WEB3_NONCE_CHECK_LIMIT + 1;
    setCommittedNonce(startNonce);
    BOOST_REQUIRE(admit(startNonce) == TransactionStatus::None);

    setCommittedNonce(nextNonce);
    BOOST_CHECK(admit(startNonce) == TransactionStatus::NonceCheckFail);
    BOOST_CHECK(admit(nextNonce) == TransactionStatus::None);
    BOOST_CHECK(
        admit(nextNonce + DEFAULT_WEB3_NONCE_CHECK_LIMIT + 1) == TransactionStatus::NonceCheckFail);
}

BOOST_AUTO_TEST_CASE(admissionUsesRevertedNonceAfterRollback)
{
    setCommittedNonce(10);
    BOOST_REQUIRE(admit(10) == TransactionStatus::None);
    BOOST_CHECK(admit(7) == TransactionStatus::NonceCheckFail);

    setCommittedNonce(7);
    BOOST_CHECK(admit(7) == TransactionStatus::None);
    BOOST_CHECK(admit(6) == TransactionStatus::NonceCheckFail);

    clearCommittedNonce();
    BOOST_CHECK(admit(0) == TransactionStatus::None);
    BOOST_CHECK(admit(DEFAULT_WEB3_NONCE_CHECK_LIMIT + 1) == TransactionStatus::None);
}

BOOST_AUTO_TEST_CASE(admissionLeavesNonceWindowUndecidedWithoutCommittedNonce)
{
    BOOST_CHECK(admit(DEFAULT_WEB3_NONCE_CHECK_LIMIT + 1) == TransactionStatus::None);
}

BOOST_AUTO_TEST_CASE(contractSenderIsRejectedFromHashAddressedCode)
{
    seedHashAddressedContractCode();
    BOOST_CHECK(admit(7) == TransactionStatus::SenderNoEOA);
}

BOOST_AUTO_TEST_CASE(contractSenderIsRejectedFromLegacyCodeRow)
{
    seedLegacyContractCode();
    BOOST_CHECK(admit(7) == TransactionStatus::SenderNoEOA);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
