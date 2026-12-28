/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 */

#include "bcos-gateway/filter/ReadOnlyFilter.h"
#include "bcos-gateway/filter/Filter.h"
#include "bcos-utilities/Common.h"
#include <boost/test/unit_test.hpp>
#include <cstdint>
#include <string_view>

using namespace bcos;
using namespace bcos::gateway;

namespace bcos::test
{

BOOST_AUTO_TEST_SUITE(ReadOnlyFilterTest)

BOOST_AUTO_TEST_CASE(allowsBlockSyncMessage)
{
    ReadOnlyFilter readOnlyFilter;
    bytes payload{0x01, 0x02, 0x03};
    auto message = bytesConstRef(payload.data(), payload.size());

    BOOST_CHECK(bcos::gateway::filter(readOnlyFilter, std::string_view("group0"),
        static_cast<int>(protocol::BlockSync), message));
    BOOST_CHECK(bcos::gateway::filter(readOnlyFilter, std::string_view("group1"),
        static_cast<std::uint16_t>(protocol::BlockSync), bytesConstRef{}));
}

BOOST_AUTO_TEST_CASE(rejectsNonBlockSyncModules)
{
    ReadOnlyFilter readOnlyFilter;
    bytes payload{0x04, 0x05};
    auto message = bytesConstRef(payload.data(), payload.size());

    BOOST_CHECK(!bcos::gateway::filter(
        readOnlyFilter, std::string_view("group0"), static_cast<int>(protocol::PBFT), message));
    BOOST_CHECK(!bcos::gateway::filter(readOnlyFilter, std::string_view("group0"),
        static_cast<std::uint32_t>(protocol::TxsSync), message));
    BOOST_CHECK(!bcos::gateway::filter(readOnlyFilter, std::string_view("group0"),
        static_cast<std::uint16_t>(protocol::AMOP), {}));
    BOOST_CHECK(!bcos::gateway::filter(readOnlyFilter, std::string_view{}, 0, {}));
}

BOOST_AUTO_TEST_CASE(constInstanceThroughFilterCPO)
{
    const ReadOnlyFilter readOnlyFilter{};

    BOOST_CHECK(bcos::gateway::filter(
        readOnlyFilter, std::string_view("group0"), static_cast<int>(protocol::BlockSync), {}));
    BOOST_CHECK(!bcos::gateway::filter(
        readOnlyFilter, std::string_view("group0"), static_cast<int>(protocol::PBFT), {}));
}

BOOST_AUTO_TEST_SUITE_END()

}  // namespace bcos::test
