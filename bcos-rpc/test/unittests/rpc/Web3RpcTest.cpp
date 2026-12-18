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
 * @file Web3RpcTest.cpp
 * @author: kyonGuo
 * @date 2024/3/29
 */


#include "../common/RPCFixture.h"
#include "../common/Web3TxSamples.h"
#include "bcos-utilities/DataConvertUtility.h"
#include <bcos-crypto/kzg/Kzg4844.h>
#include <bcos-framework/engine/AnyEngineService.h>
#include <bcos-framework/testutils/faker/FakeLedger.h>
#include <bcos-mempool/MemPoolImpl.h>
#include <bcos-rlp-protocol/Web3BlobTxWrapper.h>
#include <bcos-rlp-protocol/Web3Transaction.h>
#include <bcos-rpc/filter/LogMatcher.h>
#include <bcos-rpc/jwtAuth/JwtConfig.h>
#include <bcos-rpc/jwtAuth/JwtVerifier.h>
#include <bcos-rpc/web3jsonrpc/model/Web3FilterRequest.h>
#include <bcos-rpc/web3jsonrpc/utils/Common.h>
#include <bcos-task/Task.h>
#include <boost/test/unit_test.hpp>
#include <array>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <ostream>
#include <string_view>

using namespace bcos;
using namespace bcos::rpc;
using namespace bcos::crypto;

namespace bcos::test
{

class TestEngineService
{
public:
    /// Shared mutable state — both the original TestEngineService and copies
    /// inside AnyEngineService's proxy share the same state via this pointer.
    struct State
    {
        engine::PayloadStatus payloadStatusResult{.latestValidHash = std::nullopt,
            .validationError = std::nullopt,
            .status = engine::PayloadValidationStatus::Valid};
        engine::GetPayloadResult getPayloadResult = std::make_unique<engine::GetPayloadData>();
        std::optional<engine::NewPayloadRequest> capturedNewPayloadRequest;
        std::optional<std::uint32_t> capturedNewPayloadVersion;
        std::optional<engine::PayloadID> capturedPayloadId;
        std::optional<std::uint32_t> capturedGetPayloadVersion;
    };
    std::shared_ptr<State> m_state = std::make_shared<State>();

    task::Task<std::vector<std::string>> exchangeCapabilities(
        std::vector<std::string> remoteCapabilities)
    {
        co_return remoteCapabilities;
    }

    task::Task<engine::ForkchoiceUpdatedResult> updateForkchoice(
        const engine::ForkchoiceState&, const engine::PayloadAttributes*, std::uint32_t)
    {
        co_return engine::ForkchoiceUpdatedResult{
            .payloadStatus = m_state->payloadStatusResult, .payloadId = std::nullopt};
    }

    task::Task<engine::GetPayloadResult> getPayload(
        const engine::PayloadID& payloadId, std::uint32_t version)
    {
        m_state->capturedPayloadId = payloadId;
        m_state->capturedGetPayloadVersion = version;
        co_return std::make_unique<engine::GetPayloadData>(*m_state->getPayloadResult);
    }

    task::Task<engine::PayloadStatus> newPayload(
        const engine::NewPayloadRequest& request, std::uint32_t version)
    {
        m_state->capturedNewPayloadRequest = request;
        m_state->capturedNewPayloadVersion = version;
        co_return m_state->payloadStatusResult;
    }

    std::optional<bcos::protocol::BlockNumber> getSafeBlockNumber() const { return std::nullopt; }
    std::optional<bcos::protocol::BlockNumber> getFinalizedBlockNumber() const
    {
        return std::nullopt;
    }
    std::optional<bcos::protocol::BlockNumber> getHeadBlockNumber() const { return std::nullopt; }
};

class Web3TestFixture : public RPCFixture
{
public:
    Web3TestFixture()
    {
        rpc = factory->buildLocalRpc(groupInfo, nodeService);
        web3JsonRpc = rpc->web3JsonRpc();
        BOOST_TEST(web3JsonRpc != nullptr);
    }
    Json::Value onRPCRequestWrapper(std::string_view request, rpc::Sender _diySender = nullptr)
    {
        Json::Value value;
        Json::Reader reader;
        if (!_diySender)
        {
            std::promise<bcos::bytes> promise;
            web3JsonRpc->onRPCRequest(
                request, [&promise](bcos::bytes resp, boost::beast::http::status) {
                    promise.set_value(std::move(resp));
                });
            auto jsonBytes = promise.get_future().get();
            std::string_view json(
                (char*)jsonBytes.data(), (char*)jsonBytes.data() + jsonBytes.size());
            reader.parse(json.begin(), json.end(), value);
        }
        else
        {
            web3JsonRpc->onRPCRequest(request, std::move(_diySender));
        }
        return value;
    }
    static void validRespCheck(Json::Value const& resp)
    {
        BOOST_TEST(!resp.isMember("error"));
        BOOST_TEST(resp.isMember("result"));
        BOOST_TEST(resp.isMember("id"));
        BOOST_TEST(resp.isMember("jsonrpc"));
        BOOST_TEST(resp["jsonrpc"].asString() == "2.0");
    };

    Rpc::Ptr rpc;
    Web3JsonRpcImpl::Ptr web3JsonRpc;
};
BOOST_FIXTURE_TEST_SUITE(testWeb3RPC, Web3TestFixture)
BOOST_AUTO_TEST_CASE(handleInvalidTest)
{
    // no method
    {
        const auto request = R"({"jsonrpc":"2.0","id":1})";
        auto response = onRPCRequestWrapper(request);
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == InvalidRequest);
    }

    // invalid json
    {
        const auto request = R"({{"jsonrpc":"2.0","id":1, "method":"eth_blockNumber","params":[]})";
        auto response = onRPCRequestWrapper(request);
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == InvalidRequest);
    }

    // invalid params type
    {
        const auto request = R"({"jsonrpc":"2.0","id":1, "method":"eth_blockNumber","params":{}})";
        auto response = onRPCRequestWrapper(request);
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == InvalidRequest);
    }

    // invalid method
    {
        const auto request = R"({"jsonrpc":"2.0","id":1, "method":"eth_AAA","params":[]})";
        auto response = onRPCRequestWrapper(request);
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == MethodNotFound);
        BOOST_TEST(response["error"]["message"].asString() == "Method not found");
    }
}

BOOST_AUTO_TEST_CASE(handleValidTest)
{
    // method eth_chainId
    {
        const auto request = R"({"jsonrpc":"2.0","id":123, "method":"eth_chainId","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 123);
        BOOST_TEST(fromQuantity(response["result"].asString()) == 0);
    }

    // method eth_mining
    {
        const auto request = R"({"jsonrpc":"2.0","id":3214, "method":"eth_mining","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 3214);
        BOOST_TEST(response["result"].asBool() == false);
    }

    // method eth_hashrate
    {
        const auto request = R"({"jsonrpc":"2.0","id":3214, "method":"eth_hashrate","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 3214);
        BOOST_TEST(fromQuantity(response["result"].asString()) == 0);
    }

    // method eth_gasPrice
    {
        m_ledger->setSystemConfig(SYSTEM_KEY_TX_GAS_PRICE, "0x99e670");
        const auto request =
            R"({"jsonrpc":"2.0","id":541321, "method":"eth_gasPrice","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 541321);
        auto b = fromQuantity(response["result"].asString());
        std::cout << b << std::endl;
        BOOST_TEST(b == 10086000);
        BOOST_TEST(fromQuantity(response["result"].asString()) == 10086000);
    }

    // method eth_accounts
    {
        const auto request = R"({"jsonrpc":"2.0","id":3214, "method":"eth_accounts","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 3214);
        BOOST_TEST(response["result"].size() == 0);
    }

    // method eth_blockNumber
    {
        const auto request =
            R"({"jsonrpc":"2.0","id":996886, "method":"eth_blockNumber","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 996886);
        auto const blkNum = toQuantity(m_ledger->blockNumber());
        BOOST_TEST(response["result"].asString() == blkNum);
    }

    // method eth_blockNumber
    {
        const auto request =
            R"({"id":1655516568316917,"jsonrpc":"2.0","method":"eth_blockNumber","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asUInt64() == 1655516568316917);
        auto const blkNum = toQuantity(m_ledger->blockNumber());
        BOOST_TEST(response["result"].asString() == blkNum);
    }

    // method eth_blockNumber
    {
        const auto request =
            R"({"id":"e4df2b99-f80b-4e23-91c7-b9471b46af26","jsonrpc":"2.0","method":"eth_blockNumber","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asString() == "e4df2b99-f80b-4e23-91c7-b9471b46af26");
        auto const blkNum = toQuantity(m_ledger->blockNumber());
        BOOST_TEST(response["result"].asString() == blkNum);
    }

    // method eth_estimateGas
    {
        // clang-format off
        std::string rawTx = "0xf902ee83031ae9850256506a88831b40d094d56e4eab23cb81f43168f9f45211eb027b9ac7cc80b90284b143044b00000000000000000000000000000000000000000000000000000000000000200000000000000000000000000000000000000000000000000000000000000001000000000000000000000000000000000000000000000000000000000000002000000000000000000000000000000000000000000000000000000000000000650000000000000000000000004d73adb72bc3dd368966edd0f0b2148401a178e200000000000000000000000000000000000000000000000000000000000000a000000000000000000000000000000000000000000000000000000000661d084300000000000000000000000000000000000000000000000000000000000001600000000000000000000000000000000000000000000000000000000000000084704316e5000000000000000000000000000000000000000000000000000000000000006e740e551c6ee78d757128b8e476b390f891c54e96538e1bb4469a62105220215a0000000000000000000000000000000000000000000000000000000000000014740e551c6ee78d757128b8e476b390f891c54e96538e1bb4469a62105220215a000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000082ce44cffc92754f8825e1c60cadc5f54a504b769ee616e9f28a9797c2a4b84d11542a1aa4a06a6aa60ee062a36c4fb467145b8914959e42323a13068e2475bff41c67af8dd96034675776cb78036711c1f320b82085df5ee005ffca77959f29a0a07a226241787f06b57483d509e0befd84e5ac84d960e881c7b0853ee1d7c63dff1b00000000000000000000000000000000000000000000000000000000000026a04932608e9743aaa76626f082cedb5da11ff8a1ebe6b5a62a372c81393b5912aea012f36de80608ba3b0f72f3e8f299379ce2802e64b1cbb55275ad9aaa81190b44";
        // clang-format on
        auto request =
            R"({"id":"e4df2b99-f80b-4e23-123231","jsonrpc":"2.0","method":"eth_estimateGas","params":[")" +
            rawTx + R"("]})";
        auto response = onRPCRequestWrapper(request);
        BOOST_TEST(response["id"].asString() == "e4df2b99-f80b-4e23-123231");
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == -32602);

        // after set config, return config
        auto txGasLimit = 3000000U;
        m_ledger->setSystemConfig(ledger::SYSTEM_KEY_TX_GAS_LIMIT, std::to_string(txGasLimit));
        response = onRPCRequestWrapper(request);
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == -32602);

        using namespace std::string_literals;
        auto request2 =
            R"({"jsonrpc":"2.0","method":"eth_estimateGas","params":[{"from":"0x2a09be8823b80f337170650802d1a0f8a99fe2d8","data":"0x608060405234801561000f575f5ffd5b5060408051808201909152600b81526a12195b1b1bc815dbdc9b1960aa1b60208201525f9061003e90826100dc565b50610196565b634e487b7160e01b5f52604160045260245ffd5b600181811c9082168061006c57607f821691505b60208210810361008a57634e487b7160e01b5f52602260045260245ffd5b50919050565b601f8211156100d757805f5260205f20601f840160051c810160208510156100b55750805b601f840160051c820191505b818110156100d4575f81556001016100c1565b50505b505050565b81516001600160401b038111156100f5576100f5610044565b610109816101038454610058565b84610090565b6020601f82116001811461013b575f83156101245750848201515b5f19600385901b1c1916600184901b1784556100d4565b5f84815260208120601f198516915b8281101561016a578785015182556020948501946001909201910161014a565b508482101561018757868401515f19600387901b60f8161c191681555b50505050600190811b01905550565b61037a806101a35f395ff3fe608060405234801561000f575f5ffd5b5060043610610034575f3560e01c80634ed3885e146100385780636d4ce63c1461004d575b5f5ffd5b61004b61004636600461011d565b61006b565b005b61005561007a565b60405161006291906101d0565b60405180910390f35b5f6100768282610289565b5050565b60605f805461008890610205565b80601f01602080910402602001604051908101604052809291908181526020018280546100b490610205565b80156100ff5780601f106100d6576101008083540402835291602001916100ff565b820191905f5260205f20905b8154815290600101906020018083116100e257829003601f168201915b5050505050905090565b634e487b7160e01b5f52604160045260245ffd5b5f6020828403121561012d575f5ffd5b813567ffffffffffffffff811115610143575f5ffd5b8201601f81018413610153575f5ffd5b803567ffffffffffffffff81111561016d5761016d610109565b604051601f8201601f19908116603f0116810167ffffffffffffffff8111828210171561019c5761019c610109565b6040528181528282016020018610156101b3575f5ffd5b816020840160208301375f91810160200191909152949350505050565b602081525f82518060208401528060208501604085015e5f604082850101526040601f19601f83011684010191505092915050565b600181811c9082168061021957607f821691505b60208210810361023757634e487b7160e01b5f52602260045260245ffd5b50919050565b601f82111561028457805f5260205f20601f840160051c810160208510156102625750805b601f840160051c820191505b81811015610281575f815560010161026e565b50505b505050565b815167ffffffffffffffff8111156102a3576102a3610109565b6102b7816102b18454610205565b8461023d565b6020601f8211600181146102e9575f83156102d25750848201515b5f19600385901b1c1916600184901b178455610281565b5f84815260208120601f198516915b8281101561031857878501518255602094850194600190920191016102f8565b508482101561033557868401515f19600387901b60f8161c191681555b50505050600190811b0190555056fea2646970667358221220a57cc7c4c4b178df95e2a8c140734de9e3c49c8623eccd4425c20df3902a074f64736f6c634300081c0033"},"pending"],"id":4}))"s;
        response = onRPCRequestWrapper(request2);
        validRespCheck(response);
    }
}

BOOST_AUTO_TEST_CASE(handleWeb3NamespaceValidTest)
{
    auto validRespCheck = [](Json::Value const& resp) {
        BOOST_TEST(!resp.isMember("error"));
        BOOST_TEST(resp.isMember("result"));
        BOOST_TEST(resp.isMember("id"));
        BOOST_TEST(resp.isMember("jsonrpc"));
        BOOST_TEST(resp["jsonrpc"].asString() == "2.0");
    };

    // method web3_clientVersion
    {
        const auto request =
            R"({"jsonrpc":"2.0","id":24243, "method":"web3_clientVersion","params":[]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 24243);
        std::string result = response["result"].asString();
        BOOST_TEST(result.find("FISCO-BCOS-Web3RPC") != std::string::npos);
    }

    // method web3_sha3
    {
        const auto request =
            R"({"jsonrpc":"2.0","id":321314, "method":"web3_sha3","params":["0x68656c6c6f20776f726c64"]})";
        auto response = onRPCRequestWrapper(request);
        validRespCheck(response);
        BOOST_TEST(response["id"].asInt64() == 321314);
        BOOST_TEST(response["result"].asString() ==
                   "0x47173285a8d7341e5e972fc677286384f802f8ef42a5ec5f03bbfa254cb01fad");
    }
}

BOOST_AUTO_TEST_CASE(handleLegacyTxTest)
{
    // method eth_sendRawTransaction
    auto testLegacyTx = [&](std::string const& rawTx, std::string const& expectHash) {
        const std::string request =
            R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
            rawTx + R"("]})";
        auto rawTxBytes = fromHexWithPrefix(rawTx);
        auto rawTxBytesRef = bcos::ref(rawTxBytes);
        Web3Transaction rawWeb3Tx;
        codec::rlp::decode(rawTxBytesRef, rawWeb3Tx);
        onRPCRequestWrapper(request, [](auto&&, auto&&) {});
        // validRespCheck(response);
        // BOOST_TEST(response["id"].asInt64() == 1132123);
        // BOOST_TEST(response["result"].asString() == expectHash);

        std::vector<crypto::HashType> hashes = {HashType(expectHash)};
        task::wait([](Web3TestFixture* self, decltype(hashes) m_hashes,
                       decltype(rawWeb3Tx) rawWeb3Tx) -> task::Task<void> {
            auto txs = co_await self->txPool->getTransactions(m_hashes);
            BOOST_TEST(txs.size() == 1);
            BOOST_TEST(txs[0]->hash() == m_hashes[0]);
            BOOST_TEST(txs[0]->type() == 1);
            BOOST_TEST(!txs[0]->extraTransactionBytes().empty());
            auto ref = bytesRef(const_cast<unsigned char*>(txs[0]->extraTransactionBytes().data()),
                txs[0]->extraTransactionBytes().size());
            auto const chainId = txs[0]->chainId();
            BOOST_TEST(chainId == std::to_string(rawWeb3Tx.chainId.value_or(0)));
            Web3Transaction tx;
            // extraTransactionBytes stores the encodeForSign() preimage (no signature), so
            // decode it without the signature arm.
            bcos::codec::rlp::decodeFromPayload(ref, tx);
            BOOST_TEST(tx.type == rawWeb3Tx.type);
            BOOST_TEST(tx.data == rawWeb3Tx.data);
            BOOST_TEST(tx.nonce == rawWeb3Tx.nonce);
            BOOST_CHECK(tx.to == rawWeb3Tx.to);
            BOOST_TEST(tx.value == rawWeb3Tx.value);
            BOOST_TEST(tx.maxFeePerGas == rawWeb3Tx.maxFeePerGas);
            BOOST_TEST(tx.maxPriorityFeePerGas == rawWeb3Tx.maxPriorityFeePerGas);
            BOOST_TEST(tx.gasLimit == rawWeb3Tx.gasLimit);
            BOOST_TEST(tx.accessList == rawWeb3Tx.accessList);
        }(this, std::move(hashes), std::move(rawWeb3Tx)));
    };

    m_ledger->setSystemConfig(ledger::SYSTEM_KEY_WEB3_CHAIN_ID, std::to_string(1));
    // clang-format off
    // legacy Tx without chain id
    // https://etherscan.io/tx/0xf6ecaffaf808cdfe1d9ef02ec461f2ab5674f72f9c6f954743e0c2d74608b751
    std::optional<storage::Entry> balanceOp = storage::Entry();
    balanceOp->set(asBytes("8921810000000000000"));
    std::string address = "7ee79be7871ff709d67baadbf1a45bbb65bd3f8b";
    m_ledger->setStorageAt(address,
        std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balanceOp);
    testLegacyTx(
            "0xf86c808504a817c800825208945dc98fe6cd853f7f5a44399cfb1c60682d5d62ef887bd0a2ecdb872000801ca0e90ef078b60e3a186fae6071c92dbfec1256f423f5a40cd5cba69ca423eb4e44a028e14398b1a1059388cbc5eb03cfcb6f9493bdd1efd6a17e54dcabbb2eaace16",
            "0xf6ecaffaf808cdfe1d9ef02ec461f2ab5674f72f9c6f954743e0c2d74608b751");
    // https://etherscan.io/tx/0x6f55e12280765243993c76e80e244ecad548aff22380c8e89e060a60deab4b28
    m_ledger->setStorageAt("21c3de23d98caddc406e3d31b25e807addf33633",
        std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balanceOp);
    testLegacyTx(
        "0xf902ee83031ae9850256506a88831b40d094d56e4eab23cb81f43168f9f45211eb027b9ac7cc80b90284b143044b00000000000000000000000000000000000000000000000000000000000000200000000000000000000000000000000000000000000000000000000000000001000000000000000000000000000000000000000000000000000000000000002000000000000000000000000000000000000000000000000000000000000000650000000000000000000000004d73adb72bc3dd368966edd0f0b2148401a178e200000000000000000000000000000000000000000000000000000000000000a000000000000000000000000000000000000000000000000000000000661d084300000000000000000000000000000000000000000000000000000000000001600000000000000000000000000000000000000000000000000000000000000084704316e5000000000000000000000000000000000000000000000000000000000000006e740e551c6ee78d757128b8e476b390f891c54e96538e1bb4469a62105220215a0000000000000000000000000000000000000000000000000000000000000014740e551c6ee78d757128b8e476b390f891c54e96538e1bb4469a62105220215a000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000082ce44cffc92754f8825e1c60cadc5f54a504b769ee616e9f28a9797c2a4b84d11542a1aa4a06a6aa60ee062a36c4fb467145b8914959e42323a13068e2475bff41c67af8dd96034675776cb78036711c1f320b82085df5ee005ffca77959f29a0a07a226241787f06b57483d509e0befd84e5ac84d960e881c7b0853ee1d7c63dff1b00000000000000000000000000000000000000000000000000000000000026a04932608e9743aaa76626f082cedb5da11ff8a1ebe6b5a62a372c81393b5912aea012f36de80608ba3b0f72f3e8f299379ce2802e64b1cbb55275ad9aaa81190b44",
        "0x6f55e12280765243993c76e80e244ecad548aff22380c8e89e060a60deab4b28");
    // https://etherscan.io/tx/0xdd2294fae0bce9409e3f52684b9947613147b9fe2fcb8efb648ca096728236f5
    m_ledger->setStorageAt("d6c9710363cdb12eb585e817f431d44cfa442dde",
       std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balanceOp);
    m_ledger->setSystemConfig(ledger::SYSTEM_KEY_WEB3_CHAIN_ID, std::to_string(0));
    testLegacyTx("0xf9014d8203bb8504a817c800830f42408080b8f9606060405260008054600160a060020a0319163317905560d78060226000396000f36060604052361560275760e060020a600035046341c0e1b58114606e578063e5225381146096575b60d56000341115606c57346060908152605890600160a060020a033316907f90890809c654f11d6e72a28fa60149770a0d11ec6c92319d6ceb2bb0a4ea1a1590602090a35b565b60d5600054600160a060020a0390811633919091161415606c57600054600160a060020a0316ff5b60d5600054600160a060020a0390811633919091161415606c5760008054600160a060020a039081169190301631606082818181858883f15050505050565b001ca0e97321e5cdb2d677b840337568b057cdf9748659f47fc92e3d29c5d418c36f01a02c2eb384060b1784c0c5b4029d704bc75ae9cbcd17994db535e2cc4863ec1973",
        "0xdd2294fae0bce9409e3f52684b9947613147b9fe2fcb8efb648ca096728236f5");
    // https://etherscan.io/tx/0x4cbe0f1e383e4aec60cedd0e8dc01832efd160415d82557a72853ec1a58e615b
    m_ledger->setStorageAt("d6c9710363cdb12eb585e817f431d44cfa442dde",
   std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balanceOp);
    testLegacyTx("0xf9014d8203ca8504a817c800830f42408080b8f9606060405260008054600160a060020a0319163317905560d78060226000396000f36060604052361560275760e060020a600035046341c0e1b58114606e578063e5225381146096575b60d56000341115606c57346060908152605890600160a060020a033316907f90890809c654f11d6e72a28fa60149770a0d11ec6c92319d6ceb2bb0a4ea1a1590602090a35b565b60d5600054600160a060020a0390811633919091161415606c57600054600160a060020a0316ff5b60d5600054600160a060020a0390811633919091161415606c5760008054600160a060020a039081169190301631606082818181858883f15050505050565b001ca0c11d1e703f19bd676fcd8cb0c2f6d9febd4c117692215e92a8933f0c34e2ea85a03a9cd0c207899aa699d287025fa13073a461485a59a4fe0aa246db9a2428e7a7",
        "0x4cbe0f1e383e4aec60cedd0e8dc01832efd160415d82557a72853ec1a58e615b");
    // clang-format on
}

BOOST_AUTO_TEST_CASE(handleEIP1559TxTest)
{
    // method eth_sendRawTransaction
    auto testEIP1559Tx = [&](std::string const& rawTx, std::string const& expectHash) {
        // clang-format off
        const std::string request = R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" + rawTx + R"("]})";
        // clang-format on
        auto rawTxBytes = fromHexWithPrefix(rawTx);
        auto rawTxBytesRef = bcos::ref(rawTxBytes);
        Web3Transaction rawWeb3Tx;
        codec::rlp::decode(rawTxBytesRef, rawWeb3Tx);
        onRPCRequestWrapper(request, [](auto&&, auto&&) {});
        // validRespCheck(response);
        // BOOST_TEST(response["id"].asInt64() == 1132123);
        // BOOST_TEST(response["result"].asString() == expectHash);
        std::vector<crypto::HashType> hashes = {HashType(expectHash)};
        task::wait([&rawWeb3Tx](
                       Web3TestFixture* self, decltype(hashes) m_hashes) -> task::Task<void> {
            auto txs = co_await self->txPool->getTransactions(m_hashes);
            BOOST_TEST(txs.size() == 1);
            BOOST_TEST(txs[0] != nullptr);
            BOOST_TEST(txs[0]->hash() == m_hashes[0]);
            BOOST_TEST(txs[0]->type() == 1);
            BOOST_TEST(!txs[0]->extraTransactionBytes().empty());
            auto ref = bytesRef(const_cast<unsigned char*>(txs[0]->extraTransactionBytes().data()),
                txs[0]->extraTransactionBytes().size());
            Web3Transaction tx;
            // extraTransactionBytes stores the encodeForSign() preimage (no signature), so
            // decode it without the signature arm.
            bcos::codec::rlp::decodeFromPayload(ref, tx);
            BOOST_TEST(tx.type == rawWeb3Tx.type);
            BOOST_TEST(tx.data == rawWeb3Tx.data);
            BOOST_TEST(tx.nonce == rawWeb3Tx.nonce);
            BOOST_CHECK(tx.to == rawWeb3Tx.to);
            BOOST_TEST(tx.value == rawWeb3Tx.value);
            BOOST_TEST(tx.maxFeePerGas == rawWeb3Tx.maxFeePerGas);
            BOOST_TEST(tx.maxPriorityFeePerGas == rawWeb3Tx.maxPriorityFeePerGas);
            BOOST_TEST(tx.gasLimit == rawWeb3Tx.gasLimit);
            BOOST_TEST(tx.accessList == rawWeb3Tx.accessList);
            BOOST_CHECK(tx.chainId == rawWeb3Tx.chainId);
        }(this, std::move(hashes)));
        return rawWeb3Tx;
    };

    std::optional<storage::Entry> balanceOp = storage::Entry();
    balanceOp->set(asBytes("123456700000000000"));
    m_ledger->setSystemConfig(ledger::SYSTEM_KEY_WEB3_CHAIN_ID, std::to_string(1));
    // clang-format off
    m_ledger->setStorageAt("1f9090aae28b8a3dceadf281b0f12828e676c326", std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balanceOp);
    // https://etherscan.io/tx/0x5b2f242c755ec9f9ed36628331991bd6c90b712b5867a0c7f3a4516caf09cc68
    testEIP1559Tx(
        "0x02f871018308b3e6808501cd2ec1d7826ac194ba1951df0c0a52af23857c5ab48b4c43a57e7ed1872700f2d0ba3db080c001a069be171dfa805790a28f1bfcd131eb2aa8f345f601c4a3659de4ae8d624a7b89a06e0f6ed7d035397547aeac0e5130847570f4b607350f71c1391b7cb7f9dd604c",
        "0x5b2f242c755ec9f9ed36628331991bd6c90b712b5867a0c7f3a4516caf09cc68");
    // https://etherscan.io/tx/0x698f4dc5e9948d62733d84c4adce663e06fe9c2a42c1bce9dc675fc0ae66cfdc
    m_ledger->setStorageAt("4569c4f05d70eb110c93ee8840925754a8978c78", std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balanceOp);
    testEIP1559Tx("0x02f8b00181c4830ecd1085026856b07782b744944c9edd5852cd905f086c759e8383e09bff1e68b380b844095ea7b3000000000000000000000000000000000022d473030f116ddee9f6b43ac78ba3ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffc080a0170f981789f3265ec823403335db3c9da85a191720417b9d29253cbd56e6a3c9a05f8dd3422141cc9c158a776069769fd6b6ac35d1a9c6a2b3d3722b28fd5f9759",
        "0x698f4dc5e9948d62733d84c4adce663e06fe9c2a42c1bce9dc675fc0ae66cfdc");
    // https://etherscan.io/tx/0x91d638aec203ed00f60ac4b89916d6a79532a6acc24088286891c978d66106ce
    m_ledger->setStorageAt("55fe002aeff02f77364de339a1292923a15844b8", std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balanceOp);
    testEIP1559Tx("0x02f8b3018310468983e4e1c085746a528800830249f094a0b86991c6218b36c1d19d4a2e9eb0ce3606eb4880b844a9059cbb000000000000000000000000a4909347fe9cfd582a382253fc4a5710d32c016b0000000000000000000000000000000000000000000000000000000042968240c080a06d687ed8689c5f022c97cb4be0053d01e2d7c03236fc4bc5765169a29600fa2ca023bee5a2365088addf6ac5844d6ccfebdeddb979165aaa7371813eb1b3a89e37",
        "0x91d638aec203ed00f60ac4b89916d6a79532a6acc24088286891c978d66106ce");
    // clang-format on
}

// Single-node mempool path (NodeService::memPool wired): the chainId gate must FAIL CLOSED
// when the node has no chain id — EIP-155-protected and typed txs are rejected (without one to
// compare against, accepting them would disable EIP-155 replay protection), while pre-EIP-155
// legacy stays exempt (it claims no chain, so there is nothing to compare).
//
// "No chain id" is now a property of the published snapshot, not of the SYS_CONFIG row:
// admission reads the configuration a node publishes at boot and after every commit. An empty
// holder is the state between construction and that first publish.
BOOST_AUTO_TEST_CASE(handleMempoolChainIdGateUnconfiguredTest)
{
    bcos::txpool::MemPoolImpl memPool;
    nodeService->setMemPool(memPool);
    m_ledgerConfigState->set(std::make_shared<const bcos::ledger::LedgerConfig>());
    auto submit = [&](std::string const& rawTx) {
        const std::string request =
            R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
            rawTx + R"("]})";
        return onRPCRequestWrapper(request);
    };
    // EIP-155 protected legacy (chainId=1, v=38; etherscan 0x6f55e1...): rejected.
    {
        auto response = submit(
            "0xf902ee83031ae9850256506a88831b40d094d56e4eab23cb81f43168f9f45211eb027b9ac7cc80b90284"
            "b143044b000000000000000000000000000000000000000000000000000000000000002000000000000000"
            "00000000000000000000000000000000000000000000000001000000000000000000000000000000000000"
            "00000000000000000000000000200000000000000000000000000000000000000000000000000000000000"
            "0000650000000000000000000000004d73adb72bc3dd368966edd0f0b2148401a178e20000000000000000"
            "0000000000000000000000000000000000000000000000a000000000000000000000000000000000000000"
            "000000000000000000661d0843000000000000000000000000000000000000000000000000000000000000"
            "01600000000000000000000000000000000000000000000000000000000000000084704316e50000000000"
            "00000000000000000000000000000000000000000000000000006e740e551c6ee78d757128b8e476b390f8"
            "91c54e96538e1bb4469a62105220215a000000000000000000000000000000000000000000000000000000"
            "0000000014740e551c6ee78d757128b8e476b390f891c54e96538e1bb4469a62105220215a000000000000"
            "00000000000000000000000000000000000000000000000000000000000000000000000000000000000000"
            "0000000000000000000082ce44cffc92754f8825e1c60cadc5f54a504b769ee616e9f28a9797c2a4b84d11"
            "542a1aa4a06a6aa60ee062a36c4fb467145b8914959e42323a13068e2475bff41c67af8dd96034675776cb"
            "78036711c1f320b82085df5ee005ffca77959f29a0a07a226241787f06b57483d509e0befd84e5ac84d960"
            "e881c7b0853ee1d7c63dff1b00000000000000000000000000000000000000000000000000000000000026"
            "a04932608e9743aaa76626f082cedb5da11ff8a1ebe6b5a62a372c81393b5912aea012f36de80608ba3b0f"
            "72f3e8f299379ce2802e64b1cbb55275ad9aaa81190b44");
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == InvalidParams);
        BOOST_TEST(response["error"]["message"].asString() == "invalid chain id for signer");
    }
    // Typed EIP-1559 (chainId=1; etherscan 0x5b2f24...): rejected on the same rule.
    {
        auto response = submit(
            "0x02f871018308b3e6808501cd2ec1d7826ac194ba1951df0c0a52af23857c5ab48b4c43a57e7ed1872700"
            "f2d0ba3db080c001a069be171dfa805790a28f1bfcd131eb2aa8f345f601c4a3659de4ae8d624a7b89a06e"
            "0f6ed7d035397547aeac0e5130847570f4b607350f71c1391b7cb7f9dd604c");
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == InvalidParams);
        BOOST_TEST(response["error"]["message"].asString() == "invalid chain id for signer");
    }
    // Pre-EIP-155 legacy (v=28; etherscan 0xf6ecaf...): exempt — accepted into the mempool.
    // Funded first: this path now runs the balance check, which it did not before.
    {
        std::optional<storage::Entry> balance = storage::Entry();
        balance->set(asBytes("8921810000000000000"));
        m_ledger->setStorageAt("7ee79be7871ff709d67baadbf1a45bbb65bd3f8b",
            std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balance);
        auto response = submit(
            "0xf86c808504a817c800825208945dc98fe6cd853f7f5a44399cfb1c60682d5d62ef887bd0a2ecdb872000"
            "801ca0e90ef078b60e3a186fae6071c92dbfec1256f423f5a40cd5cba69ca423eb4e44a028e14398b1a105"
            "9388cbc5eb03cfcb6f9493bdd1efd6a17e54dcabbb2eaace16");
        validRespCheck(response);
        BOOST_TEST(response["result"].asString() ==
                   "0xf6ecaffaf808cdfe1d9ef02ec461f2ab5674f72f9c6f954743e0c2d74608b751");
    }
}

// Configured-mismatch: a typed EIP-1559 envelope with chainId=1 must be rejected when
// web3_chain_id is some other value. Same sendRaw gate as the unconfigured case above.
BOOST_AUTO_TEST_CASE(handleSendRawTypedChainIdMismatchTest)
{
    bcos::txpool::MemPoolImpl memPool;
    nodeService->setMemPool(memPool);
    auto ledgerConfig = std::make_shared<bcos::ledger::LedgerConfig>();
    ledgerConfig->setChainId(evmc::bytes32{999});
    m_ledgerConfigState->set(std::move(ledgerConfig));
    const std::string request =
        R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")"
        "0x02f871018308b3e6808501cd2ec1d7826ac194ba1951df0c0a52af23857c5ab48b4c43a57e7ed1872700"
        "f2d0ba3db080c001a069be171dfa805790a28f1bfcd131eb2aa8f345f601c4a3659de4ae8d624a7b89a06e"
        "0f6ed7d035397547aeac0e5130847570f4b607350f71c1391b7cb7f9dd604c"
        R"("]})";
    auto response = onRPCRequestWrapper(request);
    BOOST_TEST(response.isMember("error"));
    BOOST_TEST(response["error"]["code"].asInt() == InvalidParams);
    BOOST_TEST(response["error"]["message"].asString() == "invalid chain id for signer");
}

// A transaction the pool did not take must not come back as a transaction hash. MemPoolImpl::add
// returned void and swallowed four different refusals, so this method answered every one of them
// with a hash the user could then poll for until they gave up; tryAdd reports them instead.
BOOST_AUTO_TEST_CASE(handleMempoolRejectionIsReportedRatherThanHashed)
{
    bcos::txpool::MemPoolImpl memPool;
    nodeService->setMemPool(memPool);
    std::optional<storage::Entry> balance = storage::Entry();
    balance->set(asBytes("8921810000000000000"));
    m_ledger->setStorageAt(std::string(c_unprotectedSender),
        std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balance);

    const std::string request =
        R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
        std::string(c_unprotectedRawTx) + R"("]})";

    auto first = onRPCRequestWrapper(request);
    validRespCheck(first);
    BOOST_TEST(first["result"].asString() == std::string(c_unprotectedTxHash));

    // The same bytes again: one transaction, one hash, already held.
    auto second = onRPCRequestWrapper(request);
    BOOST_TEST(second.isMember("error"));
    BOOST_TEST(second["error"]["code"].asInt() == Web3DefaultError);
    BOOST_TEST(second["error"]["message"].asString() == "already known");
    BOOST_TEST(!second.isMember("result"));
}

// [executor] eest_replay_mode selects the EESTReplay column of the routing table and nothing
// else: the balance and nonce-window checks stand down, every other check stays. Both halves run
// the same unfunded transaction, so the only difference is the column.
BOOST_AUTO_TEST_CASE(handleMempoolEestReplayContextDropsTheBalanceCheck)
{
    bcos::txpool::MemPoolImpl memPool;
    nodeService->setMemPool(memPool);
    const std::string request =
        R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
        std::string(c_unprotectedRawTx) + R"("]})";

    // Unfunded, under the ordinary column.
    auto rejected = onRPCRequestWrapper(request);
    BOOST_TEST(rejected.isMember("error"));
    BOOST_TEST(rejected["error"]["code"].asInt() == Web3DefaultError);
    BOOST_TEST(
        rejected["error"]["message"].asString() == "insufficient funds for gas * price + value");

    nodeService->setAdmissionValidator(
        m_admissionValidator, bcos::txvalidator::AdmissionContext::EESTReplay);
    auto accepted = onRPCRequestWrapper(request);
    validRespCheck(accepted);
    BOOST_TEST(accepted["result"].asString() == std::string(c_unprotectedTxHash));
}

// The typed EIP-1559 envelope for chain 1 the chain-id cases above use (etherscan 0x5b2f24...).
static constexpr std::string_view c_typedChain1RawTx =
    "0x02f871018308b3e6808501cd2ec1d7826ac194ba1951df0c0a52af23857c5ab48b4c43a57e7ed1872700f2d0"
    "ba3db080c001a069be171dfa805790a28f1bfcd131eb2aa8f345f601c4a3659de4ae8d624a7b89a06e0f6ed7d0"
    "35397547aeac0e5130847570f4b607350f71c1391b7cb7f9dd604c";

// Both pools refuse through one table (AdmissionError.h). The txpool branch used to let the
// pool's refusal escape as a bcos::Error into the catch-all, which answered -32603 with the status
// name; the mempool branch answered -32602 with the same name. Same transaction, same rule, same
// answer now: a structural refusal is -32602 in geth's words, a well-formed transaction a rule
// turned away is -32000 in geth's words.
BOOST_AUTO_TEST_CASE(handleTxpoolRefusalAnswersWithTheMempoolShape)
{
    // No mempool set: this is the txpool branch.
    BOOST_REQUIRE(nodeService->memPool() == nullptr);
    auto ledgerConfig = std::make_shared<bcos::ledger::LedgerConfig>();
    ledgerConfig->setChainId(evmc::bytes32{999});
    ledgerConfig->setGasPrice({"0", 0});
    m_ledgerConfigState->set(std::move(ledgerConfig));
    auto submit = [&](std::string_view rawTx) {
        const std::string request =
            R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
            std::string(rawTx) + R"("]})";
        return onRPCRequestWrapper(request);
    };
    // Signed for chain 1, sent to a node on chain 999: not a transaction for this chain.
    {
        auto response = submit(c_typedChain1RawTx);
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == InvalidParams);
        BOOST_TEST(response["error"]["message"].asString() == "invalid chain id for signer");
        BOOST_TEST(!response.isMember("result"));
    }
    // Pre-EIP-155 and unfunded: well-formed, turned away by the balance rule.
    {
        auto response = submit(c_unprotectedRawTx);
        BOOST_TEST(response.isMember("error"));
        BOOST_TEST(response["error"]["code"].asInt() == Web3DefaultError);
        BOOST_TEST(response["error"]["message"].asString() ==
                   "insufficient funds for gas * price + value");
        BOOST_TEST(!response.isMember("result"));
    }
}

// verify() throws when the data it needs cannot be read (TxValidator.h). That is the node's
// fault, not a verdict on the transaction, and the storage diagnostic belongs in the log, not in
// the response: the client gets the same -32603 sentence the txpool branch gives for it (there
// verifyAndSubmitTransaction catches the throw and refuses with Unknown).
BOOST_AUTO_TEST_CASE(handleMempoolAdmissionFaultIsAnsweredAsTheNodesFault)
{
    struct FaultingLedger : FakeLedger
    {
        using FakeLedger::FakeLedger;
        task::Task<std::optional<ledger::StorageState>> getStorageState(
            std::string_view, protocol::BlockNumber) override
        {
            throw std::runtime_error("storage unavailable");
            co_return std::nullopt;
        }
    };
    auto faulting = std::make_shared<FaultingLedger>(m_blockFactory, 20, 10, 10);
    auto validator = std::make_shared<bcos::txvalidator::TxValidator>(
        cryptoSuite, faulting, m_ledgerConfigState, /*txPoolNonceChecker=*/nullptr,
        std::make_shared<bcos::txvalidator::Web3NonceChecker>(faulting),
        [](bcos::protocol::Transaction const&) { return false; }, groupId, chainId);
    validator->setScheduler(scheduler);
    bcos::txpool::MemPoolImpl memPool;
    nodeService->setMemPool(memPool);
    nodeService->setAdmissionValidator(
        validator, bcos::txvalidator::AdmissionContext::PoolAdmission);
    // Funded in the fixture's ledger, so the only thing standing between this transaction and
    // the pool is the read that faults.
    std::optional<storage::Entry> balance = storage::Entry();
    balance->set(asBytes("8921810000000000000"));
    m_ledger->setStorageAt(std::string(c_unprotectedSender),
        std::string(bcos::ledger::ACCOUNT_TABLE_FIELDS::BALANCE), balance);

    const std::string request =
        R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
        std::string(c_unprotectedRawTx) + R"("]})";
    auto response = onRPCRequestWrapper(request);
    BOOST_TEST(response.isMember("error"));
    BOOST_TEST(response["error"]["code"].asInt() == InternalError);
    BOOST_TEST(response["error"]["message"].asString() == "admission could not be decided");
    BOOST_TEST(!response.isMember("result"));
}

BOOST_AUTO_TEST_CASE(handleEIP4844TxTest)
{
    // L2 (OP Stack, Ecotone onwards) never admits blob transactions:
    // eth_sendRawTransaction rejects type-3 envelopes before RLP decoding, and the
    // transaction must not enter the pool. (These three mainnet blob transactions were
    // previously asserted to be accepted — that acceptance was vestigial: FISCO carries
    // no KZG/blob-sidecar support.)
    m_ledger->setSystemConfig(ledger::SYSTEM_KEY_WEB3_CHAIN_ID, std::to_string(1));
    auto testRejectedEIP4844Tx = [&](std::string const& rawTx, std::string const& txHash) {
        const std::string request =
            R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
            rawTx + R"("]})";
        auto response = onRPCRequestWrapper(request);
        BOOST_REQUIRE(response.isMember("error"));
        BOOST_CHECK_EQUAL(response["error"]["code"].asInt(), Web3DefaultError);
        BOOST_CHECK_EQUAL(
            response["error"]["message"].asString(), "transaction type not supported (blob)");
        std::vector<crypto::HashType> hashes = {HashType(txHash)};
        task::wait([](Web3TestFixture* self, decltype(hashes) m_hashes) -> task::Task<void> {
            auto txs = co_await self->txPool->getTransactions(m_hashes);
            BOOST_REQUIRE_EQUAL(txs.size(), 1);
            BOOST_CHECK(!txs[0]);  // rejected transactions never reach the pool
        }(this, std::move(hashes)));
    };
    // clang-format off
    testRejectedEIP4844Tx(
        "0x03f902fd018309a7ee8405f5e1008522ecb25c008353ec6094c662c410c0ecf747543f5ba90660f6abebd9c8c480b90264b72d42a100000000000000000000000000000000000000000000000000000000000000400000000000000000000000000000000000000000000000000000000000000200000000000000000000000000000000000000000000000000000000000000000d06ad5334c4498113f3cc1548635e7c32bb72562421fddef1e60d165d8035ebe2031fe8a2addb2bec3c5c43b6168e3dac21f84cddbfae7d9e24977fbee8038772000000000000000000000000000000000000000000000000000000000009a7ed04ef432aa69fe0dd81c5d5d07464120008bbaede9cf73c4ca149f0be56acfbf605ba2078240f1585f96424c2d1ee48211da3b3f9177bf2b9880b4fc91d59e9a200000000000000000000000000000000000000000000000000000000000000010000000000000000df5459e0fefcbcfb5585179c4dfde48bc334f5836ad2821f0000000000000000883e48453eb072b0e184b27522f52d8324ee5d6ee778b05002c8df8c56bb3f47ab53b12be77ca1192abf4821a3e2b32c24d34af793fbcdca00000000000000000000000000000000cf420df13fc18924e41f7b0bd34de6a6000000000000000000000000000000000f389c6a65227d0e916c9670e8398e0d00000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000000003088cf8a7c3410fc132c573b94603dd2cf6e25555808a487c925ae595f6e2d1907907ba57a3fb42729eb1de453ebeda6bc00000000000000000000000000000000c08522ecb25c00e1a00131e940049304bb30d0da71fcccc542712238c5e2aa6ad96cf7eb5fa8ef974880a0f9ea6a59f3f160f36e1e2248085ec9d3bc3797462b4e5fd2c53f6753ddc88cc3a06e0aa62f613475a881564eb9269762b466560d4870835a198e12f6d5e05a9eaa",
        "0x637b7e88d7a0992b62a973acd41736ee2b63be1c86d0ffeb683747964daea892");
    testRejectedEIP4844Tx(
        "0x03f9013b018310fcdb847735940085041e2a063282520894ff000000000000000000000000000000000000108080c0843b9aca00f8c6a001a74d77682287763fc9a460f1c0a2f686daa8bdbb8757564c0fc05f54bbd6d5a0015d0db22bb787710c9d112373a0a49132646f0813c478d15ed247c148982172a00185ece9183ab795a0bfd3326d5b64848d9839992ac3f3ce4a55afb6e7ba4520a0013d1e438e3fb85830cb49bad9598a1ac720b778796c67a00ed8e20eebde05c5a001ff9dae3fb9320795caa1b474a9f667f2022e0e3d8a678ebfe163d7801908c1a001622f10864730dcd603857f00824ad18e070c64b57f9878738db1f85cfad33880a04539a1636f5c431241be963c898bc59491ed7c01853b75ed9e9e9bc47d0aa9ada031880afe746833518e6ea271ecd6a3943fa6da09ba1f889531729a1c8270e7cc",
        "0x82d366c93c5fb2cbe8f1b6f0f19c260d11a958875560a398d75784ce9f4d6adf");
    testRejectedEIP4844Tx(
        "0x03f9013a0182a8f98477359400850432ec4812825208946f54ca6f6ede96662024ffd61bfd18f3f4e34dff8080c0843b9aca00f8c6a001fb60d5b0abeff9e3d47099386a31eed62cd55d54aa146b42d10eb81b0a9b2aa00156b2193030eb7c9496d8586492934a57a5ebd0fac816ef1ea01dc4d09498c5a001bd78704a4b015adec86a654a123045312b083641ababec0e60ef17be4453e7a001b59b9a8b8d35bd6afcff91c6afc56ebcaf4a62f6e83f5e57aac4484f022cc4a00110aac506aff4957e40d4640f0763015b84bbb8c23f50f1b13d501067bea878a001f100a97a70563cd623e588c976155ffe5999d1e9258302d969964d7524bd0280a08c1cff27365c5fe0a6ebfe5e010b3460747489302547f3ba5b181390fad485ada02af2f430e0dfad48ba78853b59486ea7425835c3a7034bb22702234f8994288f",
        "0xa8fd95a70b4f2b6cea8c52bcb782b5c3f806a0d5250cf75a1d97a6e899f09979");
    // clang-format on
}

// The blob-count gate runs before the KZG batch verify: a wrapper whose blob count exceeds
// the pool's per-transaction limit is refused on the count alone — the proofs below are
// deliberate garbage, so reaching verifyBlobKzgProofBatch would answer with the KZG message
// instead and fail this test.
BOOST_AUTO_TEST_CASE(handleBlobTxOverCountLimitRejectedBeforeKzg)
{
    nodeService->setExecutorVersion(bcos::ledger::ETHEREUM_EXECUTOR_VERSION);
    nodeService->setEthereumELMode(true);
    bcos::txpool::MemPoolImpl memPool{
        bcos::txpool::MemPoolConfig{.chainKind = bcos::txpool::ChainKind::L1}};
    nodeService->setMemPool(memPool);

    auto const blobCount = memPool.maxBlobsPerTransaction() + 1;
    bcos::bytes blob(crypto::kzg::BlobSize, bcos::byte{0});
    blob.back() = bcos::byte{0x2a};
    bcos::bytes commitment;
    BOOST_REQUIRE(crypto::kzg::blobToKzgCommitment(bcos::ref(blob), commitment));
    auto const versionedHash = crypto::kzg::versionedHashFromCommitment(bcos::ref(commitment));

    rpc::Web3Transaction web3Tx;
    web3Tx.type = rpc::TransactionType::EIP4844;
    web3Tx.chainId = 1;
    web3Tx.nonce = 0;
    web3Tx.maxPriorityFeePerGas = u256(1);
    web3Tx.maxFeePerGas = u256(2);
    web3Tx.gasLimit = 21000;
    web3Tx.to = Address("1111111111111111111111111111111111111111");
    web3Tx.value = u256(0);
    web3Tx.maxFeePerBlobGas = u256(1);
    engine::BlobTxSidecar sidecar;
    for (std::size_t i = 0; i < blobCount; ++i)
    {
        sidecar.blobs.push_back(blob);
        sidecar.commitments.push_back(commitment);
        sidecar.proofs.emplace_back(crypto::kzg::ProofSize, bcos::byte{0x11});
        web3Tx.blobVersionedHashes.push_back(versionedHash);
    }
    auto const wrapper = rpc::encodeBlobTxNetworkWrapper(web3Tx, sidecar);

    const std::string request =
        R"({"jsonrpc":"2.0","id":1132123, "method":"eth_sendRawTransaction","params":[")" +
        bcos::toHexStringWithPrefix(wrapper) + R"("]})";
    auto response = onRPCRequestWrapper(request);
    BOOST_REQUIRE(response.isMember("error"));
    BOOST_CHECK_EQUAL(response["error"]["code"].asInt(), InvalidParams);
    BOOST_CHECK(response["error"]["message"].asString().find("outside [1,") != std::string::npos);
    BOOST_CHECK(!response.isMember("result"));
}

// EIP-7594 at eth_sendRawTransaction: the wrapper version must be the one the chain head's
// fork calls for. With the pool's head at Osaka a version-1 wrapper (cell proofs) is
// admitted and its sidecar pooled, a version-0 wrapper is refused by name before any KZG
// work; with the head before Osaka the version-1 wrapper is the one refused.
BOOST_AUTO_TEST_CASE(handleBlobTxWrapperVersionFollowsTheHeadFork)
{
    nodeService->setExecutorVersion(bcos::ledger::ETHEREUM_EXECUTOR_VERSION);
    nodeService->setEthereumELMode(true);
    m_ledger->setSystemConfig(ledger::SYSTEM_KEY_WEB3_CHAIN_ID, std::to_string(1));
    // The type gate judges blob envelopes by the snapshot's revision (Cancun or later) and by
    // the lane's blob policy (the fixture's validator is the L2 default: no blobs); the
    // unfunded sender rides the replay column, which drops the balance / nonce-window checks
    // and keeps every other one, the sidecar gates included.
    auto ledgerConfig = std::make_shared<bcos::ledger::LedgerConfig>(*m_ledgerConfigState->get());
    ledgerConfig->setEVMCRevision(EVMC_OSAKA);
    m_ledgerConfigState->set(std::move(ledgerConfig));
    auto blobValidator = std::make_shared<bcos::txvalidator::TxValidator>(
        cryptoSuite, m_ledger, m_ledgerConfigState, /*txPoolNonceChecker=*/nullptr,
        std::make_shared<bcos::txvalidator::Web3NonceChecker>(m_ledger),
        [](bcos::protocol::Transaction const&) { return false; }, groupId, chainId,
        bcos::txvalidator::BlobPolicy{.allow = true});
    blobValidator->setScheduler(scheduler);
    nodeService->setAdmissionValidator(
        blobValidator, bcos::txvalidator::AdmissionContext::EESTReplay);
    uint64_t headSeconds = 5000;  // Osaka (osaka_time 4000)
    bcos::txpool::MemPoolImpl memPool{
        bcos::txpool::MemPoolConfig{.chainKind = bcos::txpool::ChainKind::L1,
            .headTimestampSeconds = [&headSeconds] { return headSeconds; },
            .blobForks = bcos::protocol::BlobForkTimes{
                .cancunTime = 1000, .pragueTime = 2000, .osakaTime = 4000}}};
    nodeService->setMemPool(memPool);

    bcos::bytes blob(crypto::kzg::BlobSize, bcos::byte{0});
    blob.back() = bcos::byte{0x2c};
    bcos::bytes commitment;
    BOOST_REQUIRE(crypto::kzg::blobToKzgCommitment(bcos::ref(blob), commitment));
    auto const versionedHash = crypto::kzg::versionedHashFromCommitment(bcos::ref(commitment));
    engine::BlobTxSidecar v0;
    v0.blobs = {blob};
    v0.commitments = {commitment};
    v0.proofs.emplace_back();
    BOOST_REQUIRE(crypto::kzg::computeBlobKzgProof(
        bcos::ref(blob), bcos::ref(commitment), v0.proofs.front()));
    engine::BlobTxSidecar v1;
    v1.version = engine::BLOB_SIDECAR_VERSION_1;
    v1.blobs = {blob};
    v1.commitments = {commitment};
    BOOST_REQUIRE(crypto::kzg::computeCellKzgProofs(bcos::ref(blob), v1.proofs));

    crypto::Secp256k1Crypto secp;
    auto const keyPair = secp.generateKeyPair();
    auto const makeSigned = [&](uint64_t nonce) {
        rpc::Web3Transaction web3Tx;
        web3Tx.type = rpc::TransactionType::EIP4844;
        web3Tx.chainId = 1;
        web3Tx.nonce = nonce;
        web3Tx.maxPriorityFeePerGas = u256(1);
        web3Tx.maxFeePerGas = u256(2);
        web3Tx.gasLimit = 21000;
        web3Tx.to = Address("1111111111111111111111111111111111111111");
        web3Tx.value = u256(0);
        web3Tx.maxFeePerBlobGas = u256(1);
        web3Tx.blobVersionedHashes = {versionedHash};
        auto const signature = secp.sign(*keyPair, web3Tx.hashForSign(), false);
        BOOST_REQUIRE_EQUAL(signature.size(), 65);
        web3Tx.signatureR.assign(signature.begin(), signature.begin() + 32);
        web3Tx.signatureS.assign(signature.begin() + 32, signature.begin() + 64);
        web3Tx.signatureV = signature[64];
        return web3Tx;
    };
    auto const send = [&](bcos::bytes const& wrapper) {
        return onRPCRequestWrapper(
            R"({"jsonrpc":"2.0","id":7,"method":"eth_sendRawTransaction","params":[")" +
            bcos::toHexStringWithPrefix(wrapper) + R"("]})");
    };

    // Osaka head: version 0 refused by name, version 1 admitted with its sidecar.
    auto const tx0 = makeSigned(0);
    auto const refusedV0 = send(rpc::encodeBlobTxNetworkWrapper(tx0, v0));
    BOOST_REQUIRE(refusedV0.isMember("error"));
    BOOST_CHECK(refusedV0["error"]["message"].asString().find("wrapper version 0 not admissible") !=
                std::string::npos);
    BOOST_CHECK(
        refusedV0["error"]["message"].asString().find("requires version 1") != std::string::npos);
    auto const admittedV1 = send(rpc::encodeBlobTxNetworkWrapper(tx0, v1));
    BOOST_REQUIRE_MESSAGE(admittedV1.isMember("result"), admittedV1.toStyledString());
    BOOST_CHECK_EQUAL(admittedV1["result"].asString(), tx0.txHash().hexPrefixed());
    BOOST_CHECK(memPool.blobSidecarVersion(tx0.txHash()) == std::optional<std::uint8_t>{1});
    // engine_getBlobs' pool half answers the pooled cell proofs for the versioned hash.
    auto const items = memPool.blobsByVersionedHashes(std::vector{versionedHash});
    BOOST_REQUIRE(items.at(0).has_value());
    BOOST_CHECK_EQUAL(items[0]->proofs.size(), engine::CELL_PROOFS_PER_BLOB);

    // Pre-Osaka head: the mirror image.
    headSeconds = 3000;
    auto const tx1 = makeSigned(1);
    auto const refusedV1 = send(rpc::encodeBlobTxNetworkWrapper(tx1, v1));
    BOOST_REQUIRE(refusedV1.isMember("error"));
    BOOST_CHECK(refusedV1["error"]["message"].asString().find("wrapper version 1 not admissible") !=
                std::string::npos);
    auto const admittedV0 = send(rpc::encodeBlobTxNetworkWrapper(tx1, v0));
    BOOST_REQUIRE_MESSAGE(admittedV0.isMember("result"), admittedV0.toStyledString());
    BOOST_CHECK(memPool.blobSidecarVersion(tx1.txHash()) == std::optional<std::uint8_t>{0});
}

BOOST_AUTO_TEST_CASE(handleEngineNotAvailableTest)
{
    const auto request =
        R"({"jsonrpc":"2.0","id":7,"method":"engine_exchangeCapabilities","params":["engine_newPayloadV2"]})";
    auto response = onRPCRequestWrapper(request);
    BOOST_TEST(response.isMember("error"));
    BOOST_TEST(response["error"]["code"].asInt() == MethodNotFound);
    BOOST_TEST(response["error"]["message"].asString() == "Method not found");
}

BOOST_AUTO_TEST_CASE(executionStateMethodsReportAnUnknownHeightAsBlockNotFound)
{
    nodeService->setExecutorVersion(ledger::ETHEREUM_EXECUTOR_VERSION);
    constexpr auto address = R"("0x1234567890123456789012345678901234567890")";
    const std::array methods{std::pair{"eth_getBalance", std::string(address)},
        std::pair{"eth_getTransactionCount", std::string(address)},
        std::pair{"eth_getCode", std::string(address)},
        std::pair{"eth_getStorageAt", std::string(address) + R"(,"0x0")"},
        std::pair{"eth_getProof", std::string(address) + ",[]"},
        std::pair{"eth_call", std::string(R"({"to":)") + address + R"(,"gas":"0x100000"})"}};
    for (auto const& [method, params] : methods)
    {
        const auto prefix = std::string(R"({"jsonrpc":"2.0","id":1,"method":")") + method +
                            R"(","params":[)" + params + ',';
        const auto missing = onRPCRequestWrapper(prefix + R"("0x100"]})");
        const auto invalid = onRPCRequestWrapper(prefix + R"("invalid"]})");
        BOOST_TEST_CONTEXT(method)
        {
            BOOST_REQUIRE(missing.isMember("error"));
            BOOST_CHECK_EQUAL(missing["error"]["code"].asInt(), InvalidParams);
            BOOST_CHECK_EQUAL(missing["error"]["message"].asString(), "Block not found");
            BOOST_REQUIRE(invalid.isMember("error"));
            BOOST_CHECK_EQUAL(invalid["error"]["code"].asInt(), InvalidParams);
            BOOST_CHECK_EQUAL(
                invalid["error"]["message"].asString(), "Invalid Block Number: invalid");
        }
    }
}

BOOST_AUTO_TEST_CASE(handleEngineV2PayloadParsingAndSerializationTest)
{
    TestEngineService testEngineService;
    nodeService->engineService() =
        std::make_shared<bcos::engine::AnyEngineService>(testEngineService);

    // Create a separate Web3JsonRpcImpl with OP Engine enabled for engine API tests
    auto engineRpc =
        std::make_shared<Web3JsonRpcImpl>(groupId, 8, rpc->groupManager(), nullptr, false, true);

    auto engineRequest = [&](std::string_view req) -> Json::Value {
        std::promise<bcos::bytes> promise;
        engineRpc->onRPCRequest(req, [&promise](bcos::bytes resp, boost::beast::http::status) {
            promise.set_value(std::move(resp));
        });
        auto jsonBytes = promise.get_future().get();
        Json::Value val;
        Json::Reader reader;
        reader.parse(std::string(jsonBytes.begin(), jsonBytes.end()), val);
        return val;
    };

    auto tx = m_blockFactory->transactionFactory()->createTransaction(0,
        "0xabcdabcdabcdabcdabcdabcdabcdabcdabcdabcd", bytes{0x12, 0x34}, "nonce-1", 100, chainId,
        groupId, static_cast<int64_t>(utcTime()));
    bytes encodedTx;
    tx->encode(encodedTx);
    auto encodedTxHex = toHexStringWithPrefix(encodedTx);

    auto const largeQuantity = std::string("0x100000000000000000");
    auto const expectedLargeValue = fromBigQuantity(largeQuantity);
    auto const logsBloom = "0x" + std::string(BloomBytesSize * 2, '0');

    // Karst surface (B4): the wire dialect is newPayloadV4 (payload with withdrawalsRoot,
    // plus blob hashes / beacon root / executionRequests params) and getPayloadV5.
    std::string newPayloadRequest =
        R"({"jsonrpc":"2.0","id":8,"method":"engine_newPayloadV4","params":[{"parentHash":"0x1111111111111111111111111111111111111111111111111111111111111111","feeRecipient":"0x2222222222222222222222222222222222222222","stateRoot":"0x3333333333333333333333333333333333333333333333333333333333333333","receiptsRoot":"0x4444444444444444444444444444444444444444444444444444444444444444","logsBloom":")";
    newPayloadRequest += logsBloom;
    newPayloadRequest +=
        R"(","prevRandao":"0x5555555555555555555555555555555555555555555555555555555555555555","blockNumber":"0x1","gasLimit":"0x5208","gasUsed":"0x5208","timestamp":"0x1","extraData":"0x1234","baseFeePerGas":"0x1","blockHash":"0x6666666666666666666666666666666666666666666666666666666666666666","withdrawalsRoot":"0x9999999999999999999999999999999999999999999999999999999999999999","transactions":[")";
    newPayloadRequest += encodedTxHex;
    newPayloadRequest +=
        R"("],"withdrawals":[{"index":"0x1","validatorIndex":"0x2","address":"0x7777777777777777777777777777777777777777","amount":")";
    newPayloadRequest += largeQuantity;
    newPayloadRequest += R"("}],"blobGasUsed":")";
    newPayloadRequest += largeQuantity;
    newPayloadRequest += R"(","excessBlobGas":")";
    newPayloadRequest += largeQuantity;
    newPayloadRequest +=
        R"("},[],"0x169630f535b4a41330164c6e5c92b1224c0c407f582d407d0ac3d206cd32fd52",[]]})";

    auto newPayloadResponse = engineRequest(newPayloadRequest);
    validRespCheck(newPayloadResponse);
    BOOST_TEST(newPayloadResponse["result"]["status"].asString() == "VALID");
    BOOST_REQUIRE(testEngineService.m_state->capturedNewPayloadRequest.has_value());
    BOOST_REQUIRE(testEngineService.m_state->capturedNewPayloadVersion.has_value());
    BOOST_TEST(*testEngineService.m_state->capturedNewPayloadVersion == 4);
    BOOST_REQUIRE(testEngineService.m_state->capturedNewPayloadRequest->executionPayload
            .withdrawalsRoot.has_value());
    BOOST_REQUIRE(
        testEngineService.m_state->capturedNewPayloadRequest->executionRequests.has_value());
    BOOST_TEST(testEngineService.m_state->capturedNewPayloadRequest->executionRequests->empty());
    BOOST_TEST(testEngineService.m_state->capturedNewPayloadRequest->executionPayload.transactions
                   .size() == 1);
    BOOST_REQUIRE(testEngineService.m_state->capturedNewPayloadRequest->executionPayload.withdrawals
            .has_value());
    BOOST_TEST(
        testEngineService.m_state->capturedNewPayloadRequest->executionPayload.withdrawals->front()
            .amount == expectedLargeValue);
    BOOST_REQUIRE(testEngineService.m_state->capturedNewPayloadRequest->executionPayload.blobGasUsed
            .has_value());
    BOOST_REQUIRE(testEngineService.m_state->capturedNewPayloadRequest->executionPayload
            .excessBlobGas.has_value());
    BOOST_TEST(
        *testEngineService.m_state->capturedNewPayloadRequest->executionPayload.blobGasUsed ==
        expectedLargeValue);
    BOOST_TEST(
        *testEngineService.m_state->capturedNewPayloadRequest->executionPayload.excessBlobGas ==
        expectedLargeValue);

    // Raw-bytes carrier: newPayload preserves the wire bytes verbatim (no decoding).
    BOOST_TEST(toHexStringWithPrefix(testEngineService.m_state->capturedNewPayloadRequest
                       ->executionPayload.transactions.front()
                       .raw) == encodedTxHex);

    testEngineService.m_state->getPayloadResult->executionPayload =
        testEngineService.m_state->capturedNewPayloadRequest->executionPayload;
    testEngineService.m_state->getPayloadResult->blockValue = expectedLargeValue;

    const auto getPayloadRequest =
        R"({"jsonrpc":"2.0","id":9,"method":"engine_getPayloadV5","params":["payload-id-1"]})";
    auto getPayloadResponse = engineRequest(getPayloadRequest);
    validRespCheck(getPayloadResponse);
    BOOST_REQUIRE(testEngineService.m_state->capturedPayloadId.has_value());
    BOOST_REQUIRE(testEngineService.m_state->capturedGetPayloadVersion.has_value());
    BOOST_TEST(*testEngineService.m_state->capturedPayloadId == "payload-id-1");
    BOOST_TEST(*testEngineService.m_state->capturedGetPayloadVersion == 5);
    BOOST_TEST(getPayloadResponse["result"]["executionPayload"]["transactions"].size() == 1);
    BOOST_TEST(getPayloadResponse["result"]["executionPayload"]["transactions"][0].asString() ==
               encodedTxHex);
    BOOST_TEST(
        getPayloadResponse["result"]["executionPayload"]["withdrawals"][0]["amount"].asString() ==
        largeQuantity);
    BOOST_TEST(getPayloadResponse["result"]["executionPayload"]["withdrawalsRoot"].asString() ==
               "0x9999999999999999999999999999999999999999999999999999999999999999");
    BOOST_TEST(getPayloadResponse["result"]["blockValue"].asString() == largeQuantity);
    BOOST_TEST(getPayloadResponse["result"]["executionRequests"].isArray());
    BOOST_TEST(getPayloadResponse["result"]["executionRequests"].size() == 0U);

    // Adapting to Karst does not retire the older method versions: getPayloadV2 still
    // reaches the engine service over the same full RPC path, and answers in the V2 shape
    // (executionPayload + blockValue, no blobsBundle / executionRequests).
    const auto oldVersionRequest =
        R"({"jsonrpc":"2.0","id":10,"method":"engine_getPayloadV2","params":["payload-id-1"]})";
    auto oldVersionResponse = engineRequest(oldVersionRequest);
    validRespCheck(oldVersionResponse);
    BOOST_REQUIRE(testEngineService.m_state->capturedGetPayloadVersion.has_value());
    BOOST_TEST(*testEngineService.m_state->capturedGetPayloadVersion == 2);
    BOOST_TEST(oldVersionResponse["result"].isMember("executionPayload"));
    BOOST_TEST(oldVersionResponse["result"].isMember("blockValue"));
    BOOST_TEST(!oldVersionResponse["result"].isMember("blobsBundle"));
    BOOST_TEST(!oldVersionResponse["result"].isMember("executionRequests"));
}

BOOST_AUTO_TEST_CASE(logMatcherTest)
{
    // clang-format off
    h256 A(fromHexWithPrefix(std::string("0x7ac7a04970319ae8fc5b92fe177d000fee3c00c92f8e78aae13d6571f17c351f")));
    h256 B(fromHexWithPrefix(std::string("0x1fe46fe782fa5618721cdf61de2e50c0639f4b26f6568f9c67b128f5610ced68")));
    h256 C(fromHexWithPrefix(std::string("0x0c5ace674d8e621803f806d73d9d03a49b2694f13186b8d657c9df689fe4e478")));
    h256 D(fromHexWithPrefix(std::string("0xf0173383cebedea9e486292201bc460817279651f0b05c46c0ad1f5e094e62d9")));
    h256 E(fromHexWithPrefix(std::string("0x7b0682ce692786e3ad67f5ff45e7fe63c1dbed629f5f016c605b814d905b6447")));
    h256 F(fromHexWithPrefix(std::string("0xa0f422234f24bda551aee9753bb806b078efa605b128061af1be03e7ce54e64d")));
    h256 G(fromHexWithPrefix(std::string("0xba2b5bce04969801bc79406f18a929f465e83afbb138834d5ef55a0112018a8f")));
    h256 H(fromHexWithPrefix(std::string("0x8518c89a1be62e684eac2fcfad1682ea6fbccff0e436fb7c8ce19c64ad569f79")));
    bytes address1(fromHexWithPrefix(std::string("0x6849f21d1e455e9f0712b1e99fa4fcd23758e8f1")));
    bytes address2(fromHexWithPrefix(std::string("0xc75ebd24f8ae4f17be209b30dc8dea4fadcf67ce")));
    // clang-format on

    LogMatcher matcher;

    // 1.[] "anything"
    {
        // [A, B]
        protocol::LogEntry log1(address1, {A, B}, bytes());
        // [C, D]
        protocol::LogEntry log2(address1, {C, D}, bytes());
        auto params1 = std::make_shared<Web3FilterRequest>();
        auto params2 = std::make_shared<Web3FilterRequest>();
        params2->addAddress(toHexStringWithPrefix(address1));
        BOOST_TEST(matcher.matches(params1, log1));
        BOOST_TEST(matcher.matches(params1, log2));
        // The address predicate normalizes through logEntryAddressHex (round-8 N-H1): the
        // raw-byte log address and the hex-text filter entry refer to the SAME address, so
        // the filter matches. (This assertion previously pinned the pre-fix no-match
        // behaviour — the lane-form mismatch bug.)
        BOOST_TEST(matcher.matches(params2, log1));
        BOOST_TEST(matcher.matches(params2, log2));
    }
    // 2.[A] "A in first position (and anything after)"
    {
        auto params = std::make_shared<Web3FilterRequest>();
        params->resizeTopic(1);
        params->addTopic(0, toHexStringWithPrefix(A));
        protocol::LogEntry log;
        // [A]
        log = protocol::LogEntry(address1, {A}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [A, B]
        log = protocol::LogEntry(address1, {A, B}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [C]
        log = protocol::LogEntry(address1, {C}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [C, D]
        log = protocol::LogEntry(address1, {C}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
    }
    // 3.[null, B] "anything in first position AND B in second position (and anything after)"
    {
        auto params = std::make_shared<Web3FilterRequest>();
        params->resizeTopic(2);
        params->addTopic(1, toHexStringWithPrefix(B));
        protocol::LogEntry log;
        // matched
        // [A, B]
        log = protocol::LogEntry(address1, {A, B}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [C, B]
        log = protocol::LogEntry(address1, {C, B}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [A, B, F]
        log = protocol::LogEntry(address1, {A, B, F}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [A, B, E]
        log = protocol::LogEntry(address1, {A, B, E}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [C, B, F]
        log = protocol::LogEntry(address1, {C, B, F}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [C, B, E]
        log = protocol::LogEntry(address1, {C, B, E}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // mismatched
        // [A, G]
        log = protocol::LogEntry(address1, {A, G}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [C, G]
        log = protocol::LogEntry(address1, {C, G}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [A, G, F]
        log = protocol::LogEntry(address1, {A, G, F}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [A, G, E]
        log = protocol::LogEntry(address1, {A, G, E}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [C, G, F]
        log = protocol::LogEntry(address1, {C, G, F}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [C, G, E]
        log = protocol::LogEntry(address1, {C, G, E}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
    }
    // 4.[A, B] "A in first position AND B in second position (and anything after)"
    {
        auto params = std::make_shared<Web3FilterRequest>();
        params->resizeTopic(2);
        params->addTopic(0, toHexStringWithPrefix(A));
        params->addTopic(1, toHexStringWithPrefix(B));
        protocol::LogEntry log;

        // matched
        // [A, B]
        log = protocol::LogEntry(address1, {A, B}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [A, B, C]
        log = protocol::LogEntry(address1, {A, B, C}, bytes());
        BOOST_TEST(matcher.matches(params, log));
        // [A, B, E]
        log = protocol::LogEntry(address1, {A, B, E}, bytes());
        BOOST_TEST(matcher.matches(params, log));

        // mismatched
        // [A]
        log = protocol::LogEntry(address1, {A}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [A, C]
        log = protocol::LogEntry(address1, {A, C}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [A, C, F]
        log = protocol::LogEntry(address1, {A, C, F}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [B]
        log = protocol::LogEntry(address1, {B}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [B, C]
        log = protocol::LogEntry(address1, {B, C}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
        // [B, C, F]
        log = protocol::LogEntry(address1, {B, C, F}, bytes());
        BOOST_TEST(!matcher.matches(params, log));
    }
    // 5.[[A, B], [A, B]] "(A OR B) in first position AND (A OR B) in second position (and anything
    // after)"
    {
        auto params = std::make_shared<Web3FilterRequest>();
        params->resizeTopic(2);
        params->addTopic(0, toHexStringWithPrefix(A));
        params->addTopic(0, toHexStringWithPrefix(B));
        params->addTopic(1, toHexStringWithPrefix(C));
        params->addTopic(1, toHexStringWithPrefix(D));
        protocol::LogEntry log;

        // matched
        {
            // [A, C]
            log = protocol::LogEntry(address1, {A, C}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [A, D]
            log = protocol::LogEntry(address1, {A, D}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [B, C]
            log = protocol::LogEntry(address1, {B, C}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [B, D]
            log = protocol::LogEntry(address1, {B, D}, bytes());
            BOOST_TEST(matcher.matches(params, log));
        }
        {
            // [A, C, E]
            log = protocol::LogEntry(address1, {A, C, E}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [A, D, E]
            log = protocol::LogEntry(address1, {A, D, E}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [B, C, E]
            log = protocol::LogEntry(address1, {B, C, E}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [B, D, E]
            log = protocol::LogEntry(address1, {B, D, E}, bytes());
            BOOST_TEST(matcher.matches(params, log));
        }
        {
            // [A, C, F]
            log = protocol::LogEntry(address1, {A, C, F}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [A, D, F]
            log = protocol::LogEntry(address1, {A, D, F}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [B, C, F]
            log = protocol::LogEntry(address1, {B, C, F}, bytes());
            BOOST_TEST(matcher.matches(params, log));
            // [B, D, F]
            log = protocol::LogEntry(address1, {B, D, F}, bytes());
            BOOST_TEST(matcher.matches(params, log));
        }
        // mismatched
        {
            // [A]
            log = protocol::LogEntry(address1, {A}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [B]
            log = protocol::LogEntry(address1, {B}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
        }
        {
            // [E, C]
            log = protocol::LogEntry(address1, {E, C}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [E, D]
            log = protocol::LogEntry(address1, {E, D}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [F, C]
            log = protocol::LogEntry(address1, {F, C}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [F, D]
            log = protocol::LogEntry(address1, {F, D}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
        }
        {
            // [A, E]
            log = protocol::LogEntry(address1, {A, E}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [A, F]
            log = protocol::LogEntry(address1, {A, F}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [B, E]
            log = protocol::LogEntry(address1, {B, E}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [B, F]
            log = protocol::LogEntry(address1, {B, F}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
        }
        {
            // [E, C, G]
            log = protocol::LogEntry(address1, {E, C, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [E, D, G]
            log = protocol::LogEntry(address1, {E, D, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [F, C, G]
            log = protocol::LogEntry(address1, {F, C, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [F, D, G]
            log = protocol::LogEntry(address1, {F, D, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
        }
        {
            // [A, E, G]
            log = protocol::LogEntry(address1, {A, E, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [A, F, G]
            log = protocol::LogEntry(address1, {A, F, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [B, E, G]
            log = protocol::LogEntry(address1, {B, E, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
            // [B, F, G]
            log = protocol::LogEntry(address1, {B, F, G}, bytes());
            BOOST_TEST(!matcher.matches(params, log));
        }
    }
}
BOOST_AUTO_TEST_CASE(jwtHttpRequestAuthTest)
{
    // Build a JwtVerifier with a real secret file, then drive the JWT-protected
    // onRPCRequest(HttpRequest&, Sender) overload: no header / bad token -> 401,
    // valid token -> dispatched to the handler.
    auto secretHex = "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
    auto tempDir = std::filesystem::temp_directory_path();
    static std::atomic<uint64_t> counter{0};
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
                  .count();
    auto secretFile = tempDir / ("fisco-bcos-jwt-rpc-test-" + std::to_string(ns) + "-" +
                                    std::to_string(counter.fetch_add(1)) + ".hex");
    {
        std::ofstream ofs(secretFile);
        ofs << secretHex;
    }

    auto config = std::make_shared<JwtConfig>();
    config->setSecretFile(secretFile.string());
    config->setClockSkewSecs(60);
    config->setAllowedAlgorithms("HS256");

    auto engineRpc =
        std::make_shared<Web3JsonRpcImpl>(groupId, 8, rpc->groupManager(), nullptr, false, true);
    engineRpc->setJwtVerifier(std::make_shared<JwtVerifier>(config));

    auto secretBytes = fromHex(secretHex);
    std::string secret(reinterpret_cast<const char*>(secretBytes.data()), secretBytes.size());
    auto validJwt = ::jwt::create()
                        .set_algorithm("HS256")
                        .set_type("JWT")
                        .set_issued_at(std::chrono::system_clock::time_point{
                            std::chrono::seconds{static_cast<int64_t>(utcTime() / 1000)}})
                        .sign(::jwt::algorithm::hs256{std::move(secret)});

    // 1) No Authorization header -> HTTP 401 + JSON-RPC error body
    {
        std::promise<std::pair<bcos::bytes, boost::beast::http::status>> promise;
        bcos::boostssl::http::HttpRequest request;
        request.version(11);
        request.method(boost::beast::http::verb::post);
        request.target("/");
        request.body() = R"({"jsonrpc":"2.0","id":1,"method":"eth_chainId","params":[]})";
        request.prepare_payload();

        engineRpc->onRPCRequest(
            request, [&promise](bcos::bytes resp, boost::beast::http::status status) {
                promise.set_value({std::move(resp), status});
            });
        auto [resp, status] = promise.get_future().get();
        BOOST_CHECK_EQUAL(status, boost::beast::http::status::unauthorized);
        Json::Value val;
        Json::Reader reader;
        reader.parse(std::string(resp.begin(), resp.end()), val);
        BOOST_CHECK(val.isMember("error"));
        BOOST_CHECK_EQUAL(val["error"]["code"].asInt(), bcos::rpc::JwtUnauthorized);
    }

    // 2) Invalid Bearer token -> HTTP 401
    {
        std::promise<std::pair<bcos::bytes, boost::beast::http::status>> promise;
        bcos::boostssl::http::HttpRequest request;
        request.version(11);
        request.method(boost::beast::http::verb::post);
        request.target("/");
        request.set(boost::beast::http::field::authorization, "Bearer invalid.token.here");
        request.body() = R"({"jsonrpc":"2.0","id":2,"method":"eth_chainId","params":[]})";
        request.prepare_payload();

        engineRpc->onRPCRequest(
            request, [&promise](bcos::bytes resp, boost::beast::http::status status) {
                promise.set_value({std::move(resp), status});
            });
        auto [resp, status] = promise.get_future().get();
        BOOST_CHECK_EQUAL(status, boost::beast::http::status::unauthorized);
    }

    // 3) Valid Bearer token -> dispatched, HTTP 200 + JSON-RPC result
    {
        std::promise<std::pair<bcos::bytes, boost::beast::http::status>> promise;
        bcos::boostssl::http::HttpRequest request;
        request.version(11);
        request.method(boost::beast::http::verb::post);
        request.target("/");
        request.set(boost::beast::http::field::authorization, "Bearer " + validJwt);
        request.body() = R"({"jsonrpc":"2.0","id":3,"method":"eth_chainId","params":[]})";
        request.prepare_payload();

        engineRpc->onRPCRequest(
            request, [&promise](bcos::bytes resp, boost::beast::http::status status) {
                promise.set_value({std::move(resp), status});
            });
        auto [resp, status] = promise.get_future().get();
        BOOST_CHECK_EQUAL(status, boost::beast::http::status::ok);
        Json::Value val;
        Json::Reader reader;
        reader.parse(std::string(resp.begin(), resp.end()), val);
        BOOST_CHECK(val.isMember("result"));
    }

    std::filesystem::remove(secretFile);
}
BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
