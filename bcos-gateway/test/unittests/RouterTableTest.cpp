/*
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 */

#include <bcos-gateway/libp2p/router/RouterTableImpl.h>
#include <boost/test/unit_test.hpp>
#include <limits>
#include <memory>

using namespace bcos::gateway;

namespace bcos::test
{
namespace
{
RouterTableEntryInterface::Ptr makeEntry(
    const std::string& dst, const std::string& nextHop, int32_t distance)
{
    auto entry = std::make_shared<RouterTableEntry>();
    entry->setDstNode(dst);
    entry->setNextHop(nextHop);
    entry->setDistance(distance);
    return entry;
}
}  // namespace

BOOST_AUTO_TEST_SUITE(RouterTableTest)

BOOST_AUTO_TEST_CASE(entrySettersRoundTrip)
{
    RouterTableEntry entry;
    entry.setDstNode("dst");
    entry.setNextHop("hop");
    entry.setDistance(3);
    BOOST_CHECK_EQUAL(entry.dstNode(), "dst");
    BOOST_CHECK_EQUAL(entry.nextHop(), "hop");
    BOOST_CHECK_EQUAL(entry.distance(), 3);

    entry.incDistance(2);
    BOOST_CHECK_EQUAL(entry.distance(), 5);

    entry.clearNextHop();
    BOOST_CHECK(entry.nextHop().empty());
}

BOOST_AUTO_TEST_CASE(tableNodeIdAndEntries)
{
    RouterTable table;
    table.setNodeID("self");
    BOOST_CHECK_EQUAL(table.nodeID(), "self");

    table.updateDstNodeEntry("self", makeEntry("nodeA", "nodeA", 1));
    table.updateDstNodeEntry("self", makeEntry("nodeB", "nodeA", 2));

    BOOST_CHECK_EQUAL(table.routerEntries().size(), 2U);
    BOOST_CHECK_EQUAL(table.getNextHop("nodeA"), "nodeA");

    auto reachable = table.getAllReachableNode();
    BOOST_CHECK(reachable.find("nodeA") != reachable.end());
    BOOST_CHECK(reachable.find("nodeB") != reachable.end());
}

BOOST_AUTO_TEST_CASE(encodeDecodeRoundTrip)
{
    RouterTable table;
    table.setNodeID("self");
    table.updateDstNodeEntry("self", makeEntry("nodeA", "nodeA", 1));

    bcos::bytes encoded;
    table.encode(encoded);
    BOOST_REQUIRE(!encoded.empty());

    // encode/decode serializes the routing entries (the local nodeID is set
    // by the receiver, not carried in the table payload).
    RouterTable decoded(bcos::ref(encoded));
    BOOST_CHECK_EQUAL(decoded.routerEntries().size(), 1U);
    BOOST_CHECK(decoded.routerEntries().find("nodeA") != decoded.routerEntries().end());
}

BOOST_AUTO_TEST_CASE(eraseRemovesEntry)
{
    RouterTable table;
    table.setNodeID("self");
    table.updateDstNodeEntry("self", makeEntry("nodeA", "nodeA", 1));

    std::set<std::string> unreachable;
    table.erase(unreachable, "nodeA");
    auto reachable = table.getAllReachableNode();
    BOOST_CHECK(reachable.find("nodeA") == reachable.end());
}

BOOST_AUTO_TEST_CASE(factoryBuildsFromEncoded)
{
    RouterTable table;
    table.setNodeID("self");
    table.updateDstNodeEntry("self", makeEntry("nodeA", "nodeA", 1));
    bcos::bytes encoded;
    table.encode(encoded);

    RouterTableFactoryImpl factory;
    auto built = factory.createRouterTable(bcos::ref(encoded));
    BOOST_REQUIRE(built);
    BOOST_CHECK_EQUAL(built->routerEntries().size(), 1U);
}

BOOST_AUTO_TEST_CASE(rejectNegativeAndSpoofedRemoteDistances)
{
    RouterTable table;
    table.setNodeID("self");
    table.setUnreachableDistance(10);

    std::set<std::string> unreachable;
    // Establish a legitimate 2-hop route to nodeTarget via peerGood.
    BOOST_CHECK(table.update(unreachable, "peerGood", makeEntry("nodeTarget", "peerGood", 1)));
    BOOST_CHECK_EQUAL(table.getNextHop("nodeTarget"), "peerGood");

    // Negative distance (including INT32_MIN) must be rejected and must not hijack routing.
    BOOST_CHECK(!table.update(unreachable, "peerEvil", makeEntry("nodeTarget", "peerEvil", -1)));
    BOOST_CHECK(!table.update(unreachable, "peerEvil",
        makeEntry("nodeTarget", "peerEvil", std::numeric_limits<int32_t>::min())));
    BOOST_CHECK_EQUAL(table.getNextHop("nodeTarget"), "peerGood");

    // Remote peer advertising distance == 0 must be rejected (cannot forge direct link).
    BOOST_CHECK(!table.update(unreachable, "peerEvil", makeEntry("nodeTarget", "peerEvil", 0)));
    BOOST_CHECK_EQUAL(table.getNextHop("nodeTarget"), "peerGood");

    // Local direct link (_generatedFrom == m_nodeID) with distance == 0 remains valid.
    BOOST_CHECK(table.update(unreachable, "self", makeEntry("peerDirect", "", 0)));
    BOOST_CHECK(table.getNextHop("peerDirect").empty());
    BOOST_CHECK(table.getAllReachableNode().contains("peerDirect"));

    // INT32_MAX distance saturates cleanly to unreachableDistance without signed overflow.
    BOOST_CHECK(table.update(unreachable, "peerGood",
        makeEntry("nodeFar", "peerGood", std::numeric_limits<int32_t>::max())));
    BOOST_CHECK(!table.getAllReachableNode().contains("nodeFar"));
    BOOST_CHECK(table.getNextHop("nodeFar").empty());
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test
