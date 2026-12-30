/**
 *  Copyright (C) 2025 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */

#include "bcos-rpc/web3jsonrpc/model/CallRequest.h"
#include "bcos-crypto/hash/Keccak256.h"
#include "bcos-crypto/signature/secp256k1/Secp256k1Crypto.h"
#include "bcos-tars-protocol/protocol/TransactionFactoryImpl.h"

#include "bcos-utilities/DataConvertUtility.h"
#include <boost/test/unit_test.hpp>
using namespace bcos;
using namespace bcos::rpc;


BOOST_AUTO_TEST_SUITE(testCallRequest)

BOOST_AUTO_TEST_CASE(decode_non_object_root)
{
    // Given a non-object JSON value
    Json::Value root(Json::arrayValue);
    auto [ok, req] = decodeCallRequest(root);

    // Then decode should fail and request stays default-initialized
    BOOST_TEST(!ok);
    BOOST_TEST(req.to.empty());
    BOOST_TEST(req.data.empty());
    BOOST_TEST(!req.from.has_value());
    BOOST_TEST(!req.gas.has_value());
    BOOST_TEST(!req.gasPrice.has_value());
    BOOST_TEST(!req.value.has_value());
    BOOST_TEST(!req.maxFeePerGas.has_value());
    BOOST_TEST(!req.maxPriorityFeePerGas.has_value());
}

BOOST_AUTO_TEST_CASE(decode_data_and_input_precedence)
{
    // Given both "data" and "input" present, "data" should take precedence
    Json::Value root(Json::objectValue);
    constexpr std::string_view hexData =
        "0x26c8917e00000000000000000000000000000000000000000000000000000000000000600000000000000000"
        "000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
        "00000000000000000003e8000000000000000000000000000000000000000000000000000000000000002chszs"
        "ray4r2rgyr8vmossvvgh2xawx7csbmhn4gbqmwhd00000000000000000000";
    root["data"] = std::string{hexData};
    root["input"] = "0x1122";
    root["to"] = "0xaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

    auto [ok, req] = decodeCallRequest(root);
    BOOST_TEST(ok);

    BOOST_TEST(req.data.empty());
    BOOST_CHECK_EQUAL(req.to, "0xaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
}

BOOST_AUTO_TEST_CASE(decode_all_fields)
{
    // Given a full call object with all supported fields
    Json::Value root(Json::objectValue);
    root["from"] = "0x1234567890abcdef1234567890abcdef12345678";
    root["to"] = "0xabcdefabcdefabcdefabcdefabcdefabcdefabcd";
    root["data"] = "0x010203";
    root["gas"] = "0x5208";  // 21000
    root["gasPrice"] = "0x1";
    root["value"] = "0x2";
    root["maxPriorityFeePerGas"] = "0x3";
    root["maxFeePerGas"] = "0x4";

    auto [ok, req] = decodeCallRequest(root);
    BOOST_TEST(ok);

    BOOST_TEST(req.from.has_value());
    BOOST_CHECK_EQUAL(req.from.value(), "0x1234567890abcdef1234567890abcdef12345678");
    BOOST_CHECK_EQUAL(req.to, "0xabcdefabcdefabcdefabcdefabcdefabcdefabcd");
    constexpr std::string_view dataHex = "0x010203";
    BOOST_TEST(req.data == fromHexWithPrefix(dataHex));

    BOOST_TEST(req.gas.has_value());
    BOOST_CHECK_EQUAL(req.gas.value(), 21000);

    BOOST_TEST(req.gasPrice.has_value());
    BOOST_CHECK_EQUAL(req.gasPrice.value(), "0x1");

    BOOST_TEST(req.value.has_value());
    BOOST_CHECK_EQUAL(req.value.value(), "0x2");

    BOOST_TEST(req.maxPriorityFeePerGas.has_value());
    BOOST_CHECK_EQUAL(req.maxPriorityFeePerGas.value(), "0x3");

    BOOST_TEST(req.maxFeePerGas.has_value());
    BOOST_CHECK_EQUAL(req.maxFeePerGas.value(), "0x4");
}

BOOST_AUTO_TEST_CASE(decode_invalid_hex_data_is_ignored)
{
    // Given invalid hex in data, it should be ignored (kept empty) and not throw
    Json::Value root(Json::objectValue);
    root["data"] = "0xzzzz";  // invalid hex
    root["to"] = "0xbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";

    auto [ok, req] = decodeCallRequest(root);
    BOOST_TEST(ok);
    BOOST_TEST(req.data.empty());
    BOOST_CHECK_EQUAL(req.to, "0xbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
}

BOOST_AUTO_TEST_CASE(decode_uses_input_when_data_missing)
{
    Json::Value root(Json::objectValue);
    root["input"] = "0xabcdef";
    auto [ok, req] = decodeCallRequest(root);
    BOOST_TEST(ok);
    constexpr std::string_view inputHex = "0xabcdef";
    BOOST_TEST(req.data == fromHexWithPrefix(inputHex));
}

BOOST_AUTO_TEST_CASE(decode_invalid_gas_string)
{
    Json::Value root(Json::objectValue);
    root["gas"] = "zz";  // invalid hex with no leading valid digit -> stoull throws -> terminate
    // Call function; expected to abort. If not aborted, exit(0) to mark failure in parent.
    BOOST_CHECK_THROW(auto resultTuple = decodeCallRequest(root), std::invalid_argument);
    int status = 0;
}

BOOST_AUTO_TEST_CASE(decode_numeric_gas_treated_as_hex)
{
    // Given gas as a numeric JSON value, asString() yields decimal text
    // but fromQuantity parses with base-16; verify current behavior is hex parse
    constexpr long long kGasDecimal = 21000;
    constexpr unsigned kExpectedHexParsed = 135168U;  // 0x21000
    Json::Value root(Json::objectValue);
    root["gas"] = Json::Int64(kGasDecimal);  // asString => "21000"; hex 0x21000 == 135168
    auto [ok, req] = decodeCallRequest(root);
    BOOST_TEST(ok);
    BOOST_TEST(req.gas.has_value());
    BOOST_CHECK_EQUAL(req.gas.value(), kExpectedHexParsed);
}

BOOST_AUTO_TEST_CASE(decode_invalid_from_does_not_fail)
{
    // from is passed through without validation at decode stage
    Json::Value root(Json::objectValue);
    root["from"] = "not_an_address";
    auto [ok, req] = decodeCallRequest(root);
    BOOST_TEST(ok);
    BOOST_TEST(req.from.has_value());
    BOOST_CHECK_EQUAL(req.from.value(), "not_an_address");
}

BOOST_AUTO_TEST_CASE(decode_invalid_fee_fields_pass_through)
{
    // gasPrice/value/max* are kept as-is; invalid strings are not parsed here
    Json::Value root(Json::objectValue);
    root["gasPrice"] = "0xzz";
    root["value"] = "-123";
    root["maxPriorityFeePerGas"] = "abc";
    root["maxFeePerGas"] = "\t";
    auto [ok, req] = decodeCallRequest(root);
    BOOST_TEST(ok);
    BOOST_TEST(req.gasPrice.has_value());
    BOOST_CHECK_EQUAL(req.gasPrice.value(), "0xzz");
    BOOST_TEST(req.value.has_value());
    BOOST_CHECK_EQUAL(req.value.value(), "-123");
    BOOST_TEST(req.maxPriorityFeePerGas.has_value());
    BOOST_CHECK_EQUAL(req.maxPriorityFeePerGas.value(), "abc");
    BOOST_TEST(req.maxFeePerGas.has_value());
    BOOST_CHECK_EQUAL(req.maxFeePerGas.value(), "\t");
}

BOOST_AUTO_TEST_CASE(deployEstimateGasParsesDecimalNonce)
{
    // FISCO stores account nonces as DECIMAL strings, and the transaction nonce is
    // parsed as HEX downstream (bcosTransactionToEvmone via safeFromQuantity, and
    // TransactionExecutorImpl via hex2u). A deployment eth_estimateGas must therefore
    // convert the stored decimal "12" to the hex quantity "0xc" — reading it as hex
    // would yield 0x12 = 18 and fail NONCE_TOO_HIGH in the executor.
    auto cryptoSuite =
        std::make_shared<bcos::crypto::CryptoSuite>(std::make_shared<bcos::crypto::Keccak256>(),
            std::make_shared<bcos::crypto::Secp256k1Crypto>(), nullptr);
    auto txFactory = std::make_shared<bcostars::protocol::TransactionFactoryImpl>(cryptoSuite);

    CallRequest req;
    req.from = "0x1234567890abcdef1234567890abcdef12345678";
    req.to = "";  // deployment (no `to`)

    // The endpoint awaits the row and hands the converted nonce in.
    auto tx = req.takeToTransaction(
        txFactory, CallRequest::nonceFromPendingEntry(bcos::storage::Entry("12")));
    // Decimal 12, not hex 0x12 = 18.
    BOOST_CHECK_EQUAL(tx->nonce(), "0xc");
}

BOOST_AUTO_TEST_CASE(deployEstimateGasLeavesCorruptNonceUnset)
{
    // A stored nonce that is empty or non-numeric must not abort the RPC (this
    // function is noexcept) — the nonce is left unset and the executor's dry-run
    // falls back to the sender's state nonce.
    auto cryptoSuite =
        std::make_shared<bcos::crypto::CryptoSuite>(std::make_shared<bcos::crypto::Keccak256>(),
            std::make_shared<bcos::crypto::Secp256k1Crypto>(), nullptr);
    auto txFactory = std::make_shared<bcostars::protocol::TransactionFactoryImpl>(cryptoSuite);

    for (auto const& corrupt : {std::string{}, std::string{"12a"}, std::string{"abc"}})
    {
        CallRequest req;
        req.from = "0x1234567890abcdef1234567890abcdef12345678";
        req.to = "";

        auto tx = req.takeToTransaction(
            txFactory, CallRequest::nonceFromPendingEntry(bcos::storage::Entry(corrupt)));
        BOOST_CHECK(tx->nonce().empty());
    }
}

BOOST_AUTO_TEST_CASE(nonceFromPendingEntryBoundsTheU256Range)
{
    // The length bound must not let an all-digit row that overflows
    // u256 reach the constructor. 2^256-1 has 78 decimal digits, but 10^78-1 exceeds it,
    // so a 78-digit value above the max (and anything longer) must fall back to nullopt
    // like any other corrupt row — not throw.
    std::string const maxU256 =
        "115792089237316195423570985008687907853269984665640564039457584007913129639935";
    std::string const justOverMax =
        "115792089237316195423570985008687907853269984665640564039457584007913129639936";
    std::string const seventyEightNines = std::string(78, '9');
    std::string const seventyNineDigits = std::string(79, '0');

    // The exact max is valid and converted.
    BOOST_CHECK_EQUAL(
        CallRequest::nonceFromPendingEntry(bcos::storage::Entry(maxU256)).has_value(), true);

    // Any 78-digit value above the max, and any longer row, must be rejected, not throw.
    for (auto const& overflow : {justOverMax, seventyEightNines, seventyNineDigits})
    {
        BOOST_CHECK_MESSAGE(
            !CallRequest::nonceFromPendingEntry(bcos::storage::Entry(overflow)).has_value(),
            "overflowing nonce " << overflow.substr(0, 10) << "… was not rejected");
    }
}

BOOST_AUTO_TEST_CASE(estimateGasGasCapComesOnlyFromTheParentHeader)
{
    // eth_estimateGas with no explicit `gas` takes its cap from the target block's header and
    // nowhere else: an unreadable header leaves the limit unset, and the endpoint refuses the
    // request (EthEndpoint::call) instead of substituting a hardcoded constant — which is what
    // the removed 30'000'000 fallback did. An explicit non-zero gas always wins; an explicit
    // zero means "size it for me" and takes the same cap, matching op-geth's estimator.
    auto cryptoSuite =
        std::make_shared<bcos::crypto::CryptoSuite>(std::make_shared<bcos::crypto::Keccak256>(),
            std::make_shared<bcos::crypto::Secp256k1Crypto>(), nullptr);
    auto txFactory = std::make_shared<bcostars::protocol::TransactionFactoryImpl>(cryptoSuite);

    // takeToTransaction consumes the request (it moves `to`, `data` and the fee fields out), so
    // every conversion below needs its own: reusing one would silently convert an empty `to`
    // (contract creation) and still satisfy the gasLimit assertions.
    auto const makeRequest = [] {
        CallRequest request;
        request.to = "0x1234567890abcdef1234567890abcdef12345678";
        return request;
    };

    auto request = makeRequest();
    auto const noLimit = request.takeToTransaction(txFactory, std::nullopt, std::nullopt);
    BOOST_CHECK_EQUAL(noLimit->gasLimit(), 0);

    auto cappedRequest = makeRequest();
    auto const capped =
        cappedRequest.takeToTransaction(txFactory, std::nullopt, uint64_t{30'000'000});
    BOOST_CHECK_EQUAL(capped->gasLimit(), 30'000'000);

    auto explicitRequest = makeRequest();
    explicitRequest.gas = 21000;
    auto const explicitGas =
        explicitRequest.takeToTransaction(txFactory, std::nullopt, uint64_t{30'000'000});
    BOOST_CHECK_EQUAL(explicitGas->gasLimit(), 21000);

    // gas:"0x0" is present-but-zero: op-geth's estimator keeps the header cap for anything
    // below params.TxGas, and the endpoint's guard reads the header for it, so the conversion
    // must apply the same cap (the old code left it at zero and always failed validation).
    auto zeroRequest = makeRequest();
    zeroRequest.gas = 0;
    auto const explicitZero =
        zeroRequest.takeToTransaction(txFactory, std::nullopt, uint64_t{30'000'000});
    BOOST_CHECK_EQUAL(explicitZero->gasLimit(), 30'000'000);
}

BOOST_AUTO_TEST_CASE(takeToTransactionPropagatesExceptionsInsteadOfTerminating)
{
    static_assert(!noexcept(std::declval<CallRequest&>().takeToTransaction(
        std::declval<bcos::protocol::TransactionFactory::Ptr const&>(), std::nullopt,
        std::nullopt)));

    struct ThrowingTransactionFactory : bcostars::protocol::TransactionFactoryImpl
    {
        using bcostars::protocol::TransactionFactoryImpl::TransactionFactoryImpl;
        bcos::protocol::Transaction::Ptr createTransaction(int32_t, std::string, bcos::bytes const&,
            std::string const&, int64_t, std::string, std::string, int64_t, std::string,
            std::string, std::string, int64_t, std::string, std::string) override
        {
            throw std::runtime_error("createTransaction failed");
        }
    };

    auto cryptoSuite =
        std::make_shared<bcos::crypto::CryptoSuite>(std::make_shared<bcos::crypto::Keccak256>(),
            std::make_shared<bcos::crypto::Secp256k1Crypto>(), nullptr);
    auto factory = std::make_shared<ThrowingTransactionFactory>(cryptoSuite);

    CallRequest request;
    request.to = "0x1234567890abcdef1234567890abcdef12345678";
    BOOST_CHECK_THROW(
        request.takeToTransaction(factory, std::nullopt, std::nullopt), std::runtime_error);
}

BOOST_AUTO_TEST_SUITE_END()
