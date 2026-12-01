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
 * @file NodeStorageCodecTest.cpp
 * @brief Round-trip and malformed-input coverage for the MPT node storage codec.
 */
#include <bcos-ledger/mpt/NodeDecoder.h>
#include <bcos-ledger/mpt/NodeEncoder.h>
#include <bcos-ledger/mpt/NodeStorageCodec.h>
#include <bcos-ledger/mpt/TrieNode.h>
#include <boost/test/unit_test.hpp>
#include <limits>

namespace bcos::ledger::mpt::test
{
BOOST_AUTO_TEST_SUITE(NodeStorageCodecSuite)

BOOST_AUTO_TEST_CASE(RoundTripPreservesRawNodeRlp)
{
    ExtensionNode extension;
    extension.sharedNibbles = {1, 2, 3};
    extension.child = {0xa0};
    extension.child.insert(extension.child.end(), 32, 0x44);
    auto const raw = encodeRaw(TrieNode{extension});
    for (auto const& [refCount, deadline] : {std::pair<uint64_t, uint64_t>{1, 0}, {2, 100},
             {std::numeric_limits<uint64_t>::max(), std::numeric_limits<uint64_t>::max()}})
    {
        auto stored = encodeStoredNode(bcos::ref(raw), refCount, deadline);
        auto decoded = decodeStoredNode(bcos::ref(stored));
        BOOST_CHECK_EQUAL(decoded.refCount, refCount);
        BOOST_CHECK_EQUAL(decoded.deadline, deadline);
        BOOST_CHECK(decoded.rlp == raw);
        BOOST_CHECK(
            std::get<ExtensionNode>(decodeNode(bcos::ref(decoded.rlp))).child == extension.child);
    }
}

BOOST_AUTO_TEST_CASE(RejectsRawNodeAndMalformedValues)
{
    LeafNode leaf;
    leaf.keyNibbles = {1};
    leaf.value = {0x42};
    auto const raw = encodeRaw(TrieNode{leaf});
    BOOST_CHECK_THROW(decodeStoredNode(bcos::ref(raw)), bcos::storage2::MPTNodeStorageError);
    BOOST_CHECK_THROW(decodeStoredNode(bcos::bytesConstRef{}), bcos::storage2::MPTNodeStorageError);
    auto stored = encodeStoredNode(bcos::ref(raw), 1);
    stored.push_back(0x00);
    BOOST_CHECK_THROW(decodeStoredNode(bcos::ref(stored)), bcos::storage2::MPTNodeStorageError);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::ledger::mpt::test
