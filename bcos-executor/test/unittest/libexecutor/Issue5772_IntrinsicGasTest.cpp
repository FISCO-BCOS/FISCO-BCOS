/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *  http://www.apache.org/licenses/LICENSE-2.0
 */

#include "../fixture/TransactionFixture.h"
#include <boost/test/unit_test.hpp>
#include <future>

namespace bcos::test
{
namespace
{
struct IntrinsicGasV0Fixture : TransactionFixture
{
    using TransactionFixture::nextBlock;

    protocol::ExecutionMessage::UniquePtr deploy(int64_t contextID, int64_t budget)
    {
        auto message = std::make_unique<executor::NativeExecutionMessage>();
        message->setType(protocol::ExecutionMessage::MESSAGE);
        message->setContextID(contextID);
        message->setSeq(0);
        message->setCreate(true);
        const auto sender = keyPair->address(hashImpl).hex();
        message->setOrigin(sender);
        message->setFrom(sender);
        message->setTo(std::string(38, 'a') + std::to_string(contextID));
        message->setGasAvailable(budget);
        // Deploy one byte of runtime code. Initcode has 4 nonzero bytes and 1 zero byte.
        message->setData(fromHex("60016000f3"));

        std::promise<protocol::ExecutionMessage::UniquePtr> done;
        auto result = done.get_future();
        executor->dmcExecuteTransaction(std::move(message),
            [&done](Error::UniquePtr error, protocol::ExecutionMessage::UniquePtr output) {
                if (error)
                {
                    done.set_exception(std::make_exception_ptr(*error));
                    return;
                }
                done.set_value(std::move(output));
            });
        return result.get();
    }
};
}  // namespace

BOOST_AUTO_TEST_SUITE(Issue5772_IntrinsicGasV0Test)
BOOST_AUTO_TEST_CASE(deploymentChargesIntrinsicGasAndCodeDepositAfterUpgrade)
{
    using protocol::BlockVersion;
    IntrinsicGasV0Fixture legacy;
    legacy.setIsWasm(false, false, false, BlockVersion::V3_17_1_VERSION);
    legacy.nextBlock(2, BlockVersion::V3_17_1_VERSION);
    auto before = legacy.deploy(11, legacy.gas);
    BOOST_REQUIRE_EQUAL(before->status(), 0);

    IntrinsicGasV0Fixture upgraded;
    upgraded.setIsWasm(false, false, false, BlockVersion::V3_17_2_VERSION);
    upgraded.nextBlock(2, BlockVersion::V3_17_2_VERSION);
    auto after = upgraded.deploy(12, upgraded.gas);
    BOOST_REQUIRE_EQUAL(after->status(), 0);

    constexpr int64_t intrinsic = 21000 + 32000 + 4 * 16 + 4;
    BOOST_CHECK_EQUAL(before->gasAvailable() - after->gasAvailable(), intrinsic + 200 - 20);

    int64_t contextID = 13;
    for (const auto budget : {intrinsic - 1, intrinsic + 9 + 199})
    {
        auto rejected = upgraded.deploy(contextID++, budget);
        BOOST_CHECK_EQUAL(
            rejected->status(), static_cast<int32_t>(protocol::TransactionStatus::OutOfGas));
        BOOST_CHECK_EQUAL(rejected->gasAvailable(), 0);
        BOOST_CHECK(rejected->newEVMContractAddress().empty());
    }
}
BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
