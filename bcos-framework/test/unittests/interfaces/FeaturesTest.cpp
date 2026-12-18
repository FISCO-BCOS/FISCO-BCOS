#include "bcos-framework/ledger/Features.h"
#include "bcos-tool/Exceptions.h"
#include "protocol/Protocol.h"
#include <bcos-utilities/Common.h>
#include <boost/test/unit_test.hpp>
#include <magic_enum/magic_enum.hpp>
#include <ranges>

using namespace bcos::ledger;

struct FeaturesTestFixture
{
};

BOOST_FIXTURE_TEST_SUITE(FeaturesTest, FeaturesTestFixture)

BOOST_AUTO_TEST_CASE(feature)
{
    Features features1;
    BOOST_CHECK_EQUAL(features1.get(Features::Flag::bugfix_revert), false);
    BOOST_CHECK_EQUAL(features1.get("bugfix_revert"), false);

    features1.set("bugfix_revert");
    BOOST_CHECK_EQUAL(features1.get(Features::Flag::bugfix_revert), true);
    BOOST_CHECK_EQUAL(features1.get("bugfix_revert"), true);

    Features features2;
    BOOST_CHECK_EQUAL(features2.get(Features::Flag::bugfix_revert), false);
    BOOST_CHECK_EQUAL(features2.get("bugfix_revert"), false);

    features2.set(Features::Flag::bugfix_revert);
    BOOST_CHECK_EQUAL(features2.get(Features::Flag::bugfix_revert), true);
    BOOST_CHECK_EQUAL(features2.get("bugfix_revert"), true);

    Features features3;
    features3.setGenesisFeatures(bcos::protocol::BlockVersion::V3_2_VERSION);
    auto flags = features3.flags();
    bcos::ledger::Features::Flag flag{};
    std::string_view name;
    bool value{};

    flag = std::get<0>(flags[0]);
    name = std::get<1>(flags[0]);
    value = std::get<2>(flags[0]);
    BOOST_CHECK_EQUAL(flag, Features::Flag::bugfix_revert);
    BOOST_CHECK_EQUAL(name, "bugfix_revert");
    BOOST_CHECK_EQUAL(value, false);

    features3.setGenesisFeatures(bcos::protocol::BlockVersion::V3_2_3_VERSION);
    flags = features3.flags();
    flag = std::get<0>(flags[0]);
    name = std::get<1>(flags[0]);
    value = std::get<2>(flags[0]);

    BOOST_CHECK_EQUAL(flag, Features::Flag::bugfix_revert);
    BOOST_CHECK_EQUAL(name, "bugfix_revert");
    BOOST_CHECK_EQUAL(value, true);

    BOOST_CHECK_EQUAL(features3.get(Features::Flag::feature_dmc2serial), false);
    BOOST_CHECK_EQUAL(features3.get("feature_dmc2serial"), false);

    BOOST_CHECK_EQUAL(features3.get(Features::Flag::feature_balance), false);
    BOOST_CHECK_EQUAL(features3.get("feature_balance"), false);

    BOOST_CHECK_EQUAL(features3.get(Features::Flag::feature_balance_precompiled), false);
    BOOST_CHECK_EQUAL(features3.get("feature_balance_precompiled"), false);

    BOOST_CHECK_EQUAL(features3.get(Features::Flag::feature_balance_policy1), false);
    BOOST_CHECK_EQUAL(features3.get("feature_balance_policy1"), false);

    Features features4;
    BOOST_CHECK_EQUAL(features4.get(Features::Flag::feature_dmc2serial), false);
    BOOST_CHECK_EQUAL(features4.get("feature_dmc2serial"), false);

    features4.set("feature_dmc2serial");
    BOOST_CHECK_EQUAL(features4.get(Features::Flag::feature_dmc2serial), true);
    BOOST_CHECK_EQUAL(features4.get("feature_dmc2serial"), true);

    Features features5;
    BOOST_CHECK_EQUAL(features5.get(Features::Flag::feature_dmc2serial), false);
    BOOST_CHECK_EQUAL(features5.get("feature_dmc2serial"), false);

    features5.set(Features::Flag::feature_dmc2serial);
    BOOST_CHECK_EQUAL(features5.get(Features::Flag::feature_dmc2serial), true);
    BOOST_CHECK_EQUAL(features5.get("feature_dmc2serial"), true);

    Features features6;
    BOOST_CHECK_EQUAL(features6.get(Features::Flag::feature_balance), false);
    BOOST_CHECK_EQUAL(features6.get("feature_balance"), false);

    BOOST_CHECK_EQUAL(features6.get(Features::Flag::feature_balance_precompiled), false);
    BOOST_CHECK_EQUAL(features6.get("feature_balance_precompiled"), false);

    BOOST_CHECK_EQUAL(features6.get(Features::Flag::feature_balance_policy1), false);
    BOOST_CHECK_EQUAL(features6.get("feature_balance_policy1"), false);

    features6.set("feature_balance");
    features6.set("feature_balance_precompiled");
    features6.set("feature_balance_policy1");
    BOOST_CHECK_EQUAL(features6.get(Features::Flag::feature_balance), true);
    BOOST_CHECK_EQUAL(features6.get("feature_balance"), true);

    BOOST_CHECK_EQUAL(features6.get(Features::Flag::feature_balance_precompiled), true);
    BOOST_CHECK_EQUAL(features6.get("feature_balance_precompiled"), true);

    BOOST_CHECK_EQUAL(features6.get(Features::Flag::feature_balance_policy1), true);
    BOOST_CHECK_EQUAL(features6.get("feature_balance_policy1"), true);

    Features features7;
    BOOST_CHECK_EQUAL(features7.get(Features::Flag::feature_balance), false);
    BOOST_CHECK_EQUAL(features7.get("feature_balance"), false);

    BOOST_CHECK_EQUAL(features7.get(Features::Flag::feature_balance_precompiled), false);
    BOOST_CHECK_EQUAL(features7.get("feature_balance_precompiled"), false);

    BOOST_CHECK_EQUAL(features7.get(Features::Flag::feature_balance_policy1), false);
    BOOST_CHECK_EQUAL(features7.get("feature_balance_policy1"), false);

    features7.set(Features::Flag::feature_balance);
    features7.set(Features::Flag::feature_balance_precompiled);
    features7.set(Features::Flag::feature_balance_policy1);
    BOOST_CHECK_EQUAL(features7.get(Features::Flag::feature_balance), true);
    BOOST_CHECK_EQUAL(features7.get("feature_balance"), true);

    BOOST_CHECK_EQUAL(features7.get(Features::Flag::feature_balance_precompiled), true);
    BOOST_CHECK_EQUAL(features7.get("feature_balance_precompiled"), true);

    BOOST_CHECK_EQUAL(features7.get(Features::Flag::feature_balance_policy1), true);
    BOOST_CHECK_EQUAL(features7.get("feature_balance_policy1"), true);

    // bugfix_revert_logs default false and set via string
    Features features8;
    BOOST_CHECK_EQUAL(features8.get(Features::Flag::bugfix_revert_logs), false);
    BOOST_CHECK_EQUAL(features8.get("bugfix_revert_logs"), false);

    features8.set("bugfix_revert_logs");
    BOOST_CHECK_EQUAL(features8.get(Features::Flag::bugfix_revert_logs), true);
    BOOST_CHECK_EQUAL(features8.get("bugfix_revert_logs"), true);

    // bugfix_revert_logs set via enum
    Features features9;
    BOOST_CHECK_EQUAL(features9.get(Features::Flag::bugfix_revert_logs), false);
    BOOST_CHECK_EQUAL(features9.get("bugfix_revert_logs"), false);

    features9.set(Features::Flag::bugfix_revert_logs);
    BOOST_CHECK_EQUAL(features9.get(Features::Flag::bugfix_revert_logs), true);
    BOOST_CHECK_EQUAL(features9.get("bugfix_revert_logs"), true);

    auto keys = Features::featureKeys();
    // clang-format off
    std::vector<std::string> compareKeys = {
        "bugfix_revert",
        "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy",
        "bugfix_event_log_order",
        "bugfix_call_noaddr_return",
        "bugfix_precompiled_codehash",
        "bugfix_dmc_revert",
        "bugfix_keypage_system_entry_hash",
        "bugfix_internal_create_redundant_storage",
        "bugfix_internal_create_permission_denied",
        "bugfix_sharding_call_in_child_executive",
        "bugfix_empty_abi_reset",
        "bugfix_eip55_addr",
        "bugfix_eoa_as_contract",
        "bugfix_eoa_match_failed",
        "bugfix_evm_exception_gas_used",
        "bugfix_dmc_deploy_gas_used",
        "bugfix_staticcall_noaddr_return",
        "bugfix_support_transfer_receive_fallback",
        "bugfix_set_row_with_dirty_flag",
        "bugfix_rpbft_vrf_blocknumber_input",
        "bugfix_delete_account_code",
        "bugfix_policy1_empty_code_address",
        "bugfix_precompiled_gasused",
        "bugfix_nonce_not_increase_when_revert",
        "bugfix_set_contract_nonce_when_create",
        "bugfix_precompiled_gascalc",
        "bugfix_method_auth_sender",
        "bugfix_precompiled_evm_status",
        "bugfix_delegatecall_transfer",
        "bugfix_nonce_initialize",
        "bugfix_v1_timestamp",
        "bugfix_revert_logs",
        "bugfix_auth_check",
        "bugfix_v1_error_handling",
        "bugfix_gas_payment_balance_precheck",
        "bugfix_precompiled_feature_gate",
        "bugfix_evm_storage_status",
        "bugfix_statestorage_hash_v3_17",
        "feature_dmc2serial",
        "feature_sharding",
        "feature_rpbft",
        "feature_paillier",
        "feature_balance",
        "feature_balance_precompiled",
        "feature_balance_policy1",
        "feature_paillier_add_raw",
        "feature_evm_cancun",
        "feature_evm_prague",
        "feature_evm_osaka",
        "feature_evm_timestamp",
        "feature_evm_address",
        "feature_rpbft_term_weight",
        "feature_raw_address",
        "feature_rpbft_vrf_type_secp256k1",
        "feature_balance_policy2",
        "feature_mpt_state_root",
        "bugfix_nonce_ordering",
        "bugfix_eip161_1052_account_semantics",
        "bugfix_tx_intrinsic_gas",
    };
    // clang-format on
    BOOST_CHECK_EQUAL(keys.size(), compareKeys.size());
    for (size_t i = 0; i < keys.size(); ++i)
    {
        BOOST_CHECK_EQUAL(keys[i], compareKeys[i]);
    }
}

// A flag exists only by its name: every declared name resolves back to itself.
BOOST_AUTO_TEST_CASE(allFlagNamesRoundTrip)
{
    for (auto name : Features::featureKeys())
    {
        BOOST_CHECK(Features::contains(name));
        BOOST_CHECK_EQUAL(magic_enum::enum_name(Features::string2Flag(name)), name);
    }
}

// Retired names must not resolve: a genesis still carrying one of them fails at load instead of
// silently enabling nothing.
BOOST_AUTO_TEST_CASE(retiredNamesAreRejected)
{
    for (auto name : {"feature_l2_ethereum_compat", "feature_op_jovian",
             "reserved_removed_l2_ethereum_compat", "reserved_removed_op_jovian"})
    {
        BOOST_CHECK(!Features::contains(name));
        BOOST_CHECK_THROW(Features::string2Flag(name), NoSuchFeatureError);
    }
}

BOOST_AUTO_TEST_CASE(featureDependenciesRequireEnabledFlag)
{
    Features features;
    BOOST_CHECK_THROW(
        features.validate("feature_balance_precompiled"), bcos::tool::InvalidSetFeature);
    BOOST_CHECK_THROW(features.validate("feature_balance_policy1"), bcos::tool::InvalidSetFeature);

    features.set(Features::Flag::feature_balance);
    BOOST_CHECK_NO_THROW(features.validate("feature_balance_precompiled"));
    BOOST_CHECK_THROW(features.validate("feature_balance_policy1"), bcos::tool::InvalidSetFeature);

    features.set(Features::Flag::feature_balance_precompiled);
    BOOST_CHECK_NO_THROW(features.validate("feature_balance_policy1"));
}

BOOST_AUTO_TEST_CASE(evmForkFlagsRequireThePreviousFork)
{
    Features features;
    BOOST_CHECK_THROW(features.validate("feature_evm_prague"), bcos::tool::InvalidSetFeature);
    BOOST_CHECK_THROW(features.validate("feature_evm_osaka"), bcos::tool::InvalidSetFeature);

    features.set(Features::Flag::feature_evm_cancun);
    features.set(Features::Flag::bugfix_evm_create2_delegatecall_staticcall_codecopy);
    BOOST_CHECK_NO_THROW(features.validate("feature_evm_prague"));
    BOOST_CHECK_THROW(features.validate("feature_evm_osaka"), bcos::tool::InvalidSetFeature);

    features.set(Features::Flag::feature_evm_prague);
    BOOST_CHECK_NO_THROW(features.validate("feature_evm_osaka"));
}

// A chain whose genesis predates 3.2.4 (or is 3.3 to 3.5) and never upgraded past 3.2.4 / 3.6
// lacks bugfix_evm_create2_delegatecall_staticcall_codecopy, so its CREATE2, STATICCALL and
// DELEGATECALL still run the pre-3.2.4 semantics; it must enable the bugfix before Prague.
BOOST_AUTO_TEST_CASE(pragueRequiresTheCodecopyBugfix)
{
    Features features;
    features.set(Features::Flag::feature_evm_cancun);
    BOOST_CHECK_EXCEPTION(features.validate("feature_evm_prague"), bcos::tool::InvalidSetFeature,
        [](bcos::tool::InvalidSetFeature const& e) {
            auto const* comment = boost::get_error_info<bcos::errinfo_comment>(e);
            return comment != nullptr &&
                   comment->find("bugfix_evm_create2_delegatecall_staticcall_codecopy") !=
                       std::string::npos;
        });

    features.set(Features::Flag::bugfix_evm_create2_delegatecall_staticcall_codecopy);
    BOOST_CHECK_NO_THROW(features.validate("feature_evm_prague"));

    // a 3.18.0 genesis carries the flag already
    Features genesis;
    genesis.setGenesisFeatures(bcos::protocol::BlockVersion::V3_18_0_VERSION);
    genesis.set(Features::Flag::feature_evm_cancun);
    BOOST_CHECK_NO_THROW(genesis.validate("feature_evm_prague"));
}

BOOST_AUTO_TEST_CASE(flagCountWithinReflectionRange)
{
    // magic_enum's default reflection range is [-128,128]; a flag outside it would silently
    // drop out of get/set/string2Flag.
    BOOST_CHECK_LE(magic_enum::enum_count<Features::Flag>(), 128U);
}

auto validFlags(const Features& features)
{
    return features.flags() |
           std::ranges::views::filter([](auto feature) { return std::get<2>(feature); }) |
           std::ranges::to<std::vector>();
}

BOOST_AUTO_TEST_CASE(upgrade)
{
    // 3.2 to 3.2.7
    Features features1;
    features1.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_2_VERSION, bcos::protocol::BlockVersion::V3_2_7_VERSION);
    auto expect1 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert"});
    auto flags1 = validFlags(features1);
    BOOST_CHECK_EQUAL(flags1.size(), expect1.size());
    for (auto feature : expect1)
    {
        BOOST_CHECK(features1.get(feature));
    }

    // 3.2.7 to 3.3
    Features features2;
    features2.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_2_7_VERSION, bcos::protocol::BlockVersion::V3_3_VERSION);
    BOOST_CHECK(validFlags(features2).empty());

    // 3.3 to 3.4
    Features features3;
    features3.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_3_VERSION, bcos::protocol::BlockVersion::V3_4_VERSION);
    BOOST_CHECK(validFlags(features3).empty());

    // 3.2.7 to 3.6.0
    Features features4;
    features4.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_2_7_VERSION, bcos::protocol::BlockVersion::V3_6_VERSION);
    auto expect4 =
        std::to_array<std::string_view>({"bugfix_event_log_order", "bugfix_call_noaddr_return",
            "bugfix_precompiled_codehash", "bugfix_revert", "bugfix_dmc_revert",
            "bugfix_statestorage_hash", "bugfix_evm_create2_delegatecall_staticcall_codecopy"});
    BOOST_CHECK_EQUAL(validFlags(features4).size(), expect4.size());
    for (auto feature : expect4)
    {
        BOOST_CHECK(features4.get(feature));
    }

    // 3.2.4 to 3.6.0
    Features features5;
    features5.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_2_4_VERSION, bcos::protocol::BlockVersion::V3_6_VERSION);
    auto expect2 =
        std::to_array<std::string_view>({"bugfix_event_log_order", "bugfix_call_noaddr_return",
            "bugfix_precompiled_codehash", "bugfix_revert", "bugfix_dmc_revert",
            "bugfix_statestorage_hash", "bugfix_evm_create2_delegatecall_staticcall_codecopy"});
    BOOST_CHECK_EQUAL(validFlags(features5).size(), expect2.size());
    for (auto feature : expect2)
    {
        BOOST_CHECK(features5.get(feature));
    }

    // 3.4 to 3.5
    Features features6;
    features6.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_4_VERSION, bcos::protocol::BlockVersion::V3_5_VERSION);
    auto expect3 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash"});
    BOOST_CHECK_EQUAL(validFlags(features6).size(), expect3.size());
    for (auto feature : expect3)
    {
        BOOST_CHECK(features6.get(feature));
    }

    // 3.2.2 to 3.2.3
    Features features7;
    features7.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_2_2_VERSION, bcos::protocol::BlockVersion::V3_2_3_VERSION);
    auto expect5 = std::to_array<std::string_view>({"bugfix_revert"});
    BOOST_CHECK_EQUAL(validFlags(features7).size(), expect5.size());
    for (auto feature : expect5)
    {
        BOOST_CHECK(features7.get(feature));
    }

    // 3.2.5 to 3.2.7
    Features features8;
    features8.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_2_5_VERSION, bcos::protocol::BlockVersion::V3_2_7_VERSION);
    auto expect6 = std::to_array<std::string_view>({"bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert"});
    BOOST_CHECK_EQUAL(validFlags(features8).size(), expect6.size());
    for (auto feature : expect6)
    {
        BOOST_CHECK(features8.get(feature));
    }

    // 3.5.0 to 3.6.0
    Features features9;
    features9.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_5_VERSION, bcos::protocol::BlockVersion::V3_6_VERSION);
    auto expect7 = std::to_array<std::string_view>({"bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert"});
    BOOST_CHECK_EQUAL(validFlags(features9).size(), expect7.size());
    for (auto feature : expect7)
    {
        BOOST_CHECK(features9.get(feature));
    }

    // 3.4.0  to 3.5.0
    Features features10;
    features10.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_4_VERSION, bcos::protocol::BlockVersion::V3_5_VERSION);
    auto expect8 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash"});
    BOOST_CHECK_EQUAL(validFlags(features10).size(), expect8.size());
    for (auto feature : expect8)
    {
        BOOST_CHECK(features10.get(feature));
    }

    // 3.6.0 to 3.7.0
    Features features11;
    features11.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_6_VERSION, bcos::protocol::BlockVersion::V3_7_0_VERSION);
    auto expect9 = std::to_array<std::string_view>({"bugfix_keypage_system_entry_hash",
        "bugfix_internal_create_redundant_storage", "bugfix_empty_abi_reset", "bugfix_eip55_addr",
        "bugfix_sharding_call_in_child_executive", "bugfix_internal_create_permission_denied"});
    BOOST_CHECK_EQUAL(validFlags(features11).size(), expect9.size());
    for (auto feature : expect9)
    {
        BOOST_CHECK(features11.get(feature));
    }

    // 3.2.4 to 3.2.6
    Features features12;
    features12.setUpgradeFeatures(
        bcos::protocol::BlockVersion::V3_2_4_VERSION, bcos::protocol::BlockVersion::V3_2_6_VERSION);
    auto expect10 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy"});
    BOOST_CHECK_EQUAL(validFlags(features12).size(), expect10.size());
    for (auto feature : expect10)
    {
        BOOST_CHECK(features12.get(feature));
    }

    // 3.16.0 to 3.16.4: bugfix_revert_logs only
    Features features13;
    features13.setUpgradeFeatures(bcos::protocol::BlockVersion::V3_16_0_VERSION,
        bcos::protocol::BlockVersion::V3_16_4_VERSION);
    BOOST_TEST(validFlags(features13).size() == 1);

    // 3.16.4 to 3.16.5: ghost version, no flags activate
    Features features14;
    features14.setUpgradeFeatures(bcos::protocol::BlockVersion::V3_16_4_VERSION,
        bcos::protocol::BlockVersion::V3_16_5_VERSION);
    BOOST_CHECK_EQUAL(validFlags(features14).size(), 0);

    // 3.16.4 to 3.17.0: the six consolidated audit flags plus bugfix_nonce_ordering
    Features features15;
    features15.setUpgradeFeatures(bcos::protocol::BlockVersion::V3_16_4_VERSION,
        bcos::protocol::BlockVersion::V3_17_0_VERSION);
    auto expect12 = std::to_array<std::string_view>(
        {"bugfix_auth_check", "bugfix_v1_error_handling", "bugfix_gas_payment_balance_precheck",
            "bugfix_precompiled_feature_gate", "bugfix_evm_storage_status",
            "bugfix_statestorage_hash_v3_17", "bugfix_nonce_ordering"});
    BOOST_CHECK_EQUAL(validFlags(features15).size(), expect12.size());
    for (auto feature : expect12)
    {
        BOOST_CHECK(features15.get(feature));
    }

    // 3.16.5 to 3.17.0: same six flags (3.16.5 chains, if any existed, lose nothing)
    Features features16;
    features16.setUpgradeFeatures(bcos::protocol::BlockVersion::V3_16_5_VERSION,
        bcos::protocol::BlockVersion::V3_17_0_VERSION);
    BOOST_CHECK_EQUAL(validFlags(features16).size(), expect12.size());

    // 3.17.0 to 3.18.0: the two fixes that change gas or account semantics on the FISCO lanes
    Features features17;
    features17.setUpgradeFeatures(bcos::protocol::BlockVersion::V3_17_0_VERSION,
        bcos::protocol::BlockVersion::V3_18_0_VERSION);
    auto expect17 = std::to_array<std::string_view>(
        {"bugfix_eip161_1052_account_semantics", "bugfix_tx_intrinsic_gas"});
    BOOST_CHECK_EQUAL(validFlags(features17).size(), expect17.size());
    for (auto feature : expect17)
    {
        BOOST_CHECK(features17.get(feature));
    }
}

BOOST_AUTO_TEST_CASE(genesis)
{
    // 3.2.4
    Features features1;
    features1.setGenesisFeatures(bcos::protocol::BlockVersion::V3_2_4_VERSION);
    auto expect1 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy"});
    BOOST_CHECK_EQUAL(validFlags(features1).size(), expect1.size());
    for (auto feature : expect1)
    {
        BOOST_CHECK(features1.get(feature));
    }

    // 3.5.0
    Features features2;
    features2.setGenesisFeatures(bcos::protocol::BlockVersion::V3_5_VERSION);
    auto expect2 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash"});
    BOOST_CHECK_EQUAL(validFlags(features2).size(), expect2.size());
    for (auto feature : expect2)
    {
        BOOST_CHECK(features2.get(feature));
    }

    // 3.6.0
    Features features3;
    features3.setGenesisFeatures(bcos::protocol::BlockVersion::V3_6_VERSION);
    auto expect3 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert"});
    BOOST_CHECK_EQUAL(validFlags(features3).size(), expect3.size());
    for (auto feature : expect3)
    {
        BOOST_CHECK(features3.get(feature));
    }

    // 3.7.0
    Features features37;
    features37.setGenesisFeatures(bcos::protocol::BlockVersion::V3_7_0_VERSION);
    auto expect37 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert",
        "bugfix_keypage_system_entry_hash", "bugfix_internal_create_redundant_storage",
        "bugfix_empty_abi_reset", "bugfix_eip55_addr", "bugfix_sharding_call_in_child_executive",
        "bugfix_internal_create_permission_denied"});
    BOOST_CHECK_EQUAL(validFlags(features37).size(), expect37.size());
    for (auto feature : expect37)
    {
        BOOST_CHECK(features37.get(feature));
    }

    // 3.8.0
    Features features38;
    features38.setGenesisFeatures(bcos::protocol::BlockVersion::V3_8_0_VERSION);
    auto expect38 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert",
        "bugfix_keypage_system_entry_hash", "bugfix_internal_create_redundant_storage",
        "bugfix_empty_abi_reset", "bugfix_eip55_addr", "bugfix_sharding_call_in_child_executive",
        "bugfix_internal_create_permission_denied", "bugfix_eoa_as_contract",
        "bugfix_dmc_deploy_gas_used", "bugfix_evm_exception_gas_used",
        "bugfix_set_row_with_dirty_flag"});

    BOOST_CHECK_EQUAL(validFlags(features38).size(), expect38.size());
    for (auto feature : expect38)
    {
        BOOST_CHECK(features38.get(feature));
    }

    // 3.4.0
    Features features4;
    features4.setGenesisFeatures(bcos::protocol::BlockVersion::V3_4_VERSION);
    auto expect4 = std::to_array<std::string_view>({"feature_sharding"});
    BOOST_CHECK_EQUAL(validFlags(features4).size(), expect4.size());
    for (auto feature : expect4)
    {
        BOOST_CHECK(features4.get(feature));
    }

    // 3.12.0
    Features features3_12;
    features3_12.setGenesisFeatures(bcos::protocol::BlockVersion::V3_12_0_VERSION);
    auto expect3_12 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert",
        "bugfix_keypage_system_entry_hash", "bugfix_internal_create_redundant_storage",
        "bugfix_internal_create_permission_denied", "bugfix_sharding_call_in_child_executive",
        "bugfix_empty_abi_reset", "bugfix_eip55_addr", "bugfix_eoa_as_contract",
        "bugfix_eoa_match_failed", "bugfix_evm_exception_gas_used", "bugfix_dmc_deploy_gas_used",
        "bugfix_staticcall_noaddr_return", "bugfix_support_transfer_receive_fallback",
        "bugfix_set_row_with_dirty_flag", "bugfix_rpbft_vrf_blocknumber_input"});

    BOOST_CHECK_EQUAL(validFlags(features3_12).size(), expect3_12.size());
    for (auto feature : expect3_12)
    {
        BOOST_CHECK(features3_12.get(feature));
    }

    // 3.15.1
    Features features3_15;
    features3_15.setGenesisFeatures(bcos::protocol::BlockVersion::V3_15_1_VERSION);
    auto expect3_15 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert",
        "bugfix_keypage_system_entry_hash", "bugfix_internal_create_redundant_storage",
        "bugfix_internal_create_permission_denied", "bugfix_sharding_call_in_child_executive",
        "bugfix_empty_abi_reset", "bugfix_eip55_addr", "bugfix_eoa_as_contract",
        "bugfix_eoa_match_failed", "bugfix_evm_exception_gas_used", "bugfix_dmc_deploy_gas_used",
        "bugfix_staticcall_noaddr_return", "bugfix_support_transfer_receive_fallback",
        "bugfix_set_row_with_dirty_flag", "bugfix_rpbft_vrf_blocknumber_input",
        "bugfix_delete_account_code", "bugfix_policy1_empty_code_address",
        "bugfix_precompiled_gasused", "bugfix_nonce_not_increase_when_revert",
        "bugfix_set_contract_nonce_when_create", "bugfix_precompiled_gascalc"});

    BOOST_CHECK_EQUAL(validFlags(features3_15).size(), expect3_15.size());
    for (auto feature : expect3_15)
    {
        BOOST_CHECK(features3_15.get(feature));
    }

    // 3.15.1
    Features features3_152;
    features3_152.setGenesisFeatures(bcos::protocol::BlockVersion::V3_15_2_VERSION);
    auto expect3_152 = std::to_array<std::string_view>({"bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert",
        "bugfix_keypage_system_entry_hash", "bugfix_internal_create_redundant_storage",
        "bugfix_internal_create_permission_denied", "bugfix_sharding_call_in_child_executive",
        "bugfix_empty_abi_reset", "bugfix_eip55_addr", "bugfix_eoa_as_contract",
        "bugfix_eoa_match_failed", "bugfix_evm_exception_gas_used", "bugfix_dmc_deploy_gas_used",
        "bugfix_staticcall_noaddr_return", "bugfix_support_transfer_receive_fallback",
        "bugfix_set_row_with_dirty_flag", "bugfix_rpbft_vrf_blocknumber_input",
        "bugfix_delete_account_code", "bugfix_policy1_empty_code_address",
        "bugfix_precompiled_gasused", "bugfix_nonce_not_increase_when_revert",
        "bugfix_set_contract_nonce_when_create", "bugfix_precompiled_gascalc",
        "bugfix_method_auth_sender", "bugfix_precompiled_evm_status"});

    BOOST_CHECK_EQUAL(validFlags(features3_152).size(), expect3_152.size());
    for (auto feature : expect3_152)
    {
        BOOST_CHECK(features3_152.get(feature));
    }

    // 3.16.5 (ghost version, behaves as 3.16.4)
    Features features3_16_5;
    features3_16_5.setGenesisFeatures(bcos::protocol::BlockVersion::V3_16_5_VERSION);
    auto expect3_16_5 = std::to_array<std::string_view>({// up to 3.15.1
        "bugfix_revert", "bugfix_statestorage_hash",
        "bugfix_evm_create2_delegatecall_staticcall_codecopy", "bugfix_event_log_order",
        "bugfix_call_noaddr_return", "bugfix_precompiled_codehash", "bugfix_dmc_revert",
        "bugfix_keypage_system_entry_hash", "bugfix_internal_create_redundant_storage",
        "bugfix_internal_create_permission_denied", "bugfix_sharding_call_in_child_executive",
        "bugfix_empty_abi_reset", "bugfix_eip55_addr", "bugfix_eoa_as_contract",
        "bugfix_eoa_match_failed", "bugfix_evm_exception_gas_used", "bugfix_dmc_deploy_gas_used",
        "bugfix_staticcall_noaddr_return", "bugfix_support_transfer_receive_fallback",
        "bugfix_set_row_with_dirty_flag", "bugfix_rpbft_vrf_blocknumber_input",
        "bugfix_delete_account_code", "bugfix_policy1_empty_code_address",
        "bugfix_precompiled_gasused", "bugfix_nonce_not_increase_when_revert",
        "bugfix_set_contract_nonce_when_create", "bugfix_precompiled_gascalc",
        // 3.15.2
        "bugfix_method_auth_sender", "bugfix_precompiled_evm_status",
        // 3.16.0
        "bugfix_delegatecall_transfer", "bugfix_nonce_initialize", "bugfix_v1_timestamp",
        // 3.16.4
        "bugfix_revert_logs"});
    BOOST_CHECK_EQUAL(validFlags(features3_16_5).size(), expect3_16_5.size());
    for (auto feature : expect3_16_5)
    {
        BOOST_CHECK(features3_16_5.get(feature));
    }
    BOOST_CHECK_EQUAL(features3_16_5.get(bcos::ledger::Features::Flag::bugfix_revert_logs), true);

    // 3.17.0: everything in 3.16.5 plus the six consolidated audit flags and bugfix_nonce_ordering
    Features features3_17_0;
    features3_17_0.setGenesisFeatures(bcos::protocol::BlockVersion::V3_17_0_VERSION);
    auto extra3_17_0 = std::to_array<std::string_view>(
        {"bugfix_auth_check", "bugfix_v1_error_handling", "bugfix_gas_payment_balance_precheck",
            "bugfix_precompiled_feature_gate", "bugfix_evm_storage_status",
            "bugfix_statestorage_hash_v3_17", "bugfix_nonce_ordering"});
    BOOST_CHECK_EQUAL(validFlags(features3_17_0).size(), expect3_16_5.size() + extra3_17_0.size());
    for (auto feature : expect3_16_5)
    {
        BOOST_CHECK(features3_17_0.get(feature));
    }
    for (auto feature : extra3_17_0)
    {
        BOOST_CHECK(features3_17_0.get(feature));
    }
}


BOOST_AUTO_TEST_CASE(testDependenciesFeatures)
{
    Features features;
    // features.set(ledger::Features::Flag::feature_ethereum_compatible);
    // BOOST_CHECK(features.get(ledger::Features::Flag::feature_balance));
    // BOOST_CHECK(features.get(ledger::Features::Flag::feature_balance_precompiled));
    // BOOST_CHECK(features.get(ledger::Features::Flag::feature_calculate_gasPrice));
    // BOOST_CHECK(features.get(ledger::Features::Flag::feature_evm_address));
    // BOOST_CHECK(features.get(ledger::Features::Flag::feature_evm_cancun));
}


BOOST_AUTO_TEST_SUITE_END()
