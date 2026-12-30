/**
 *  Copyright (C) 2021 FISCO BCOS.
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
 * @brief test cases for hasher256
 * @file HasherTest.h
 * @date 2022.04.19
 */
#include <bcos-crypto/hasher/OpenSSLHasher.h>
#include <bcos-utilities/testutils/TestPromptFixture.h>
#include <boost/algorithm/hex.hpp>
#include <boost/test/unit_test.hpp>
#include <boost/test/unit_test_suite.hpp>
#include <algorithm>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace bcos::crypto::hasher;

namespace bcos::test
{

using HashType = std::array<std::byte, 32>;

// Static-storage hasher: constructed on the main thread and destroyed at process teardown, after
// the thread_local pool may already have been destroyed. Guards against teardown ordering bugs.
openssl::OpenSSL_Keccak256_Hasher g_staticStorageHasher;

BOOST_FIXTURE_TEST_SUITE(HasherTest, TestPromptFixture)

BOOST_AUTO_TEST_CASE(testSHA256)
{
    std::string a = "arg";

    openssl::OpenSSL_SHA3_256_Hasher hash1;
    hash1.update(a);
    hash1.update("abcdefg");
    hash1.update(100);

    std::array<std::byte, 32> h1;
    hash1.final(h1);

    openssl::OpenSSL_SHA3_256_Hasher hash2;
    hash2.update(a);
    char s[] = "abcdefg";
    hash2.update(s);
    auto b = 100;
    hash2.update(b);

    std::array<std::byte, 32> h2;
    hash2.final(h2);

    BOOST_CHECK_EQUAL(h1, h2);
}

BOOST_AUTO_TEST_CASE(opensslSHA3)
{
    std::string a = "str123456789012345678901234567890";
    std::string_view view = a;
    bcos::h256 h(100);
    std::span<byte const> hView(h.data(), h.SIZE);

    openssl::OpenSSL_SHA3_256_Hasher hasher1;
    hasher1.update(100);
    hasher1.update(a);
    hasher1.update(view);
    hasher1.update(hView);
    hasher1.update("bbbc");

    std::array<std::byte, 32> hash;
    hasher1.final(hash);

    decltype(hash) emptyHash;
    emptyHash.fill(std::byte('0'));
    BOOST_CHECK_NE(hash, emptyHash);

    std::string a1 = "str123456789012345678901234567890";
    view = a1;
    char by[] = "bbbc";
    int be = 100;

    openssl::OpenSSL_SHA3_256_Hasher hasher2;
    hasher2.update(be);
    hasher2.update(a1);
    hasher2.update(view);
    hasher2.update(std::span((const byte*)h.data(), h.SIZE));
    hasher2.update(by);

    std::array<std::byte, 32> hash2;
    hasher2.final(hash2);

    BOOST_CHECK_EQUAL(hash, hash2);
}

BOOST_AUTO_TEST_CASE(dynamicRange)
{
    bcos::h256 hash;

    int a = 10;
    openssl::OpenSSL_SHA3_256_Hasher hasher;
    hasher.update(a);
    BOOST_CHECK_NO_THROW(hasher.final(hash));

    std::vector<char> hashVec;
    hasher.reset();
    hasher.update(a);
    BOOST_CHECK_NO_THROW(hasher.final(hashVec));

    auto b = bcos::crypto::trivial::DynamicRange<std::vector<char>>;
}

BOOST_AUTO_TEST_CASE(digestPreservesState)
{
    openssl::OpenSSL_Keccak256_Hasher hasher;
    std::string abc = "abc";
    hasher.update(abc);

    std::array<std::byte, 32> firstDigest;
    hasher.digest(firstDigest);
    std::array<std::byte, 32> repeatedDigest;
    hasher.digest(repeatedDigest);
    BOOST_CHECK_EQUAL(firstDigest, repeatedDigest);

    std::string def = "def";
    hasher.update(def);
    bcos::bytes continuedDigest;
    hasher.digest(continuedDigest);

    openssl::OpenSSL_Keccak256_Hasher reference;
    std::string abcdef = "abcdef";
    reference.update(abcdef);
    bcos::bytes expectedDigest;
    reference.final(expectedDigest);
    BOOST_CHECK_EQUAL(continuedDigest, expectedDigest);

    openssl::OpenSSL_Keccak256_Hasher empty;
    bcos::bytes emptyDigest;
    empty.digest(emptyDigest);

    openssl::OpenSSL_Keccak256_Hasher emptyReference;
    bcos::bytes expectedEmptyDigest;
    emptyReference.final(expectedEmptyDigest);
    BOOST_CHECK_EQUAL(emptyDigest, expectedEmptyDigest);
}

BOOST_AUTO_TEST_CASE(spanOutputSizeValidation)
{
    openssl::OpenSSL_Keccak256_Hasher hasher;
    std::array<std::byte, 31> output{};
    BOOST_CHECK_THROW(
        hasher.digest(std::span<std::byte>{output}), boost::wrapexcept<std::invalid_argument>);
    BOOST_CHECK_THROW(
        hasher.final(std::span<std::byte>{output}), boost::wrapexcept<std::invalid_argument>);
}

BOOST_AUTO_TEST_CASE(finalFailurePreservesState)
{
    openssl::OpenSSL_Keccak256_Hasher hasher;
    std::string abc = "abc";
    hasher.update(abc);

    std::array<std::byte, 31> shortOutput{};
    BOOST_CHECK_THROW(hasher.final(shortOutput), boost::wrapexcept<std::runtime_error>);

    std::string def = "def";
    hasher.update(def);
    bcos::bytes continuedDigest;
    hasher.digest(continuedDigest);

    openssl::OpenSSL_Keccak256_Hasher reference;
    std::string abcdef = "abcdef";
    reference.update(abcdef);
    bcos::bytes expectedDigest;
    reference.final(expectedDigest);
    BOOST_CHECK_EQUAL(continuedDigest, expectedDigest);
}

BOOST_AUTO_TEST_CASE(reuseAfterFinalAndReset)
{
    openssl::OpenSSL_Keccak256_Hasher hasher;
    std::string abc = "abc";

    openssl::OpenSSL_Keccak256_Hasher reference;
    reference.update(abc);
    bcos::bytes expected;
    reference.final(expected);

    for (int i = 0; i < 3; ++i)
    {
        hasher.reset();
        hasher.update(abc);
        bcos::bytes digest;
        hasher.final(digest);
        BOOST_CHECK_EQUAL(digest, expected);
    }

    hasher.reset();
    hasher.update("partial");
    hasher.reset();
    hasher.update(abc);
    bcos::bytes afterReset;
    hasher.final(afterReset);
    BOOST_CHECK_EQUAL(afterReset, expected);

    hasher.reset();
    hasher.update(abc);
    bcos::bytes snapshot;
    hasher.digest(snapshot);
    BOOST_CHECK_EQUAL(snapshot, expected);
}

BOOST_AUTO_TEST_CASE(shake256Hash)
{
    openssl::OpenSSL_SHAKE256_Hasher hasher;
    std::string abc = "abc";
    hasher.update(abc);
    std::array<std::byte, 32> output;
    hasher.final(output);

    std::string actualHex;
    boost::algorithm::hex_lower(reinterpret_cast<char const*>(output.data()),
        reinterpret_cast<char const*>(output.data()) + output.size(),
        std::back_inserter(actualHex));
    BOOST_CHECK_EQUAL(
        actualHex, "483366601360a8771c6863080cc4114d8db44530f8f1e1ee4f94ea37e78b5739");
}

BOOST_AUTO_TEST_CASE(shake256VariableOutput)
{
    std::string abc = "abc";
    openssl::OpenSSL_SHAKE256_Hasher hasher;
    hasher.update(abc);
    std::array<std::byte, 64> output;
    hasher.final(output, 64);

    std::string actualHex;
    boost::algorithm::hex_lower(reinterpret_cast<char const*>(output.data()),
        reinterpret_cast<char const*>(output.data()) + output.size(),
        std::back_inserter(actualHex));
    BOOST_CHECK_EQUAL(actualHex,
        "483366601360a8771c6863080cc4114d8db44530f8f1e1ee4f94ea37e78b5739"
        "d5a15bef186a5386c75744c0527e1faa9f8726e462a12a4feb06bd8801e751e4");

    // The default 32-byte output is the prefix of the 64-byte XOF output.
    hasher.reset();
    hasher.update(abc);
    std::array<std::byte, 32> shortOutput;
    hasher.final(shortOutput);
    BOOST_CHECK(std::equal(shortOutput.begin(), shortOutput.end(), output.begin()));

    // A 16-byte XOF output is the prefix of the 32-byte output.
    hasher.reset();
    hasher.update(abc);
    std::array<std::byte, 16> output16;
    hasher.final(output16, 16);
    BOOST_CHECK(std::equal(output16.begin(), output16.end(), shortOutput.begin()));

    // Snapshot digest honours outlen too and preserves the stream.
    hasher.reset();
    hasher.update(abc);
    bcos::bytes snapshot;
    hasher.digest(snapshot, 64);
    BOOST_REQUIRE_EQUAL(snapshot.size(), 64);
    BOOST_CHECK(std::equal(
        snapshot.begin(), snapshot.end(), output.begin(), [](unsigned char lhs, std::byte rhs) {
            return std::to_integer<unsigned char>(rhs) == lhs;
        }));
}

BOOST_AUTO_TEST_CASE(fixedSizeOutputLengthIsIgnored)
{
    std::string abc = "abc";
    openssl::OpenSSL_Keccak256_Hasher reference;
    reference.update(abc);
    bcos::bytes expected;
    reference.final(expected);
    BOOST_REQUIRE_EQUAL(expected.size(), 32);

    // A short outlen does not shrink the required buffer: rejected before touching the stream.
    openssl::OpenSSL_Keccak256_Hasher hasher;
    hasher.update(abc);
    std::array<std::byte, 16> shortSpan{};
    BOOST_CHECK_THROW(hasher.final(std::span<std::byte>{shortSpan}, 16),
        boost::wrapexcept<std::invalid_argument>);
    BOOST_CHECK_THROW(hasher.digest(std::span<std::byte>{shortSpan}, 16),
        boost::wrapexcept<std::invalid_argument>);

    // Stream state is preserved after the rejected calls.
    std::string def = "def";
    hasher.update(def);
    bcos::bytes snapshot;
    hasher.digest(snapshot);
    openssl::OpenSSL_Keccak256_Hasher reference2;
    std::string abcdef = "abcdef";
    reference2.update(abcdef);
    bcos::bytes expected2;
    reference2.final(expected2);
    BOOST_CHECK_EQUAL(snapshot, expected2);

    // Object overload: fixed-size algorithms always produce HASH_SIZE bytes regardless of outlen.
    hasher.reset();
    hasher.update(abc);
    bcos::bytes shortOut;
    hasher.final(shortOut, 16);
    BOOST_CHECK_EQUAL(shortOut.size(), 32);
    BOOST_CHECK_EQUAL(shortOut, expected);

    hasher.reset();
    hasher.update(abc);
    bcos::bytes longOut;
    hasher.final(longOut, 64);
    BOOST_CHECK_EQUAL(longOut.size(), 32);
    BOOST_CHECK_EQUAL(longOut, expected);

    hasher.reset();
    hasher.update(abc);
    bcos::bytes digestOut;
    hasher.digest(digestOut, 64);
    BOOST_CHECK_EQUAL(digestOut.size(), 32);
    BOOST_CHECK_EQUAL(digestOut, expected);

    // A span that is large enough still works when a non-default outlen is passed.
    hasher.reset();
    hasher.update(abc);
    std::array<std::byte, 32> span32{};
    hasher.final(std::span<std::byte>{span32}, 16);
    BOOST_CHECK(std::equal(
        span32.begin(), span32.end(), expected.begin(), [](std::byte lhs, unsigned char rhs) {
            return std::to_integer<unsigned char>(lhs) == rhs;
        }));
}

BOOST_AUTO_TEST_CASE(poolReuseAndOverflow)
{
    std::string abc = "abc";
    openssl::OpenSSL_Keccak256_Hasher reference;
    reference.update(abc);
    bcos::bytes expected;
    reference.final(expected);

    // More live hashers than the per-thread pool cap must still all work.
    std::vector<std::unique_ptr<openssl::OpenSSL_Keccak256_Hasher>> hashers;
    hashers.reserve(16);
    for (int i = 0; i < 16; ++i)
    {
        hashers.push_back(std::make_unique<openssl::OpenSSL_Keccak256_Hasher>());
    }
    for (auto& hasher : hashers)
    {
        hasher->reset();
        hasher->update(abc);
        bcos::bytes out;
        hasher->final(out);
        BOOST_CHECK_EQUAL(out, expected);
    }
    hashers.clear();

    // Released contexts return to the pool and are reused correctly.
    for (int i = 0; i < 16; ++i)
    {
        openssl::OpenSSL_Keccak256_Hasher hasher;
        hasher.update(abc);
        bcos::bytes out;
        hasher.final(out);
        BOOST_CHECK_EQUAL(out, expected);
    }
}

BOOST_AUTO_TEST_CASE(staticStorageAndCrossThreadDestruction)
{
    std::string abc = "abc";
    openssl::OpenSSL_Keccak256_Hasher reference;
    reference.update(abc);
    bcos::bytes expected;
    reference.final(expected);

    // Exercise the static-storage hasher; it is destroyed during process teardown.
    g_staticStorageHasher.reset();
    g_staticStorageHasher.update(abc);
    bcos::bytes staticOut;
    g_staticStorageHasher.final(staticOut);
    BOOST_CHECK_EQUAL(staticOut, expected);

    // Move a hasher to a fresh thread that never used this algorithm and destroy it there.
    openssl::OpenSSL_Keccak256_Hasher toDestroy;
    toDestroy.update(abc);
    std::thread destroyer([hasher = std::move(toDestroy)]() {});
    destroyer.join();

    // Use a pooled hasher on another thread, then destroy it there.
    openssl::OpenSSL_Keccak256_Hasher toUse;
    toUse.update(abc);
    std::array<std::byte, 32> workerOut{};
    std::thread worker([hasher = std::move(toUse), &workerOut]() mutable {
        hasher.reset();
        hasher.update(std::string_view{"abc"});
        hasher.final(std::span<std::byte>{workerOut});
    });
    worker.join();
    std::array<std::byte, 32> expectedArray{};
    std::memcpy(expectedArray.data(), expected.data(), expectedArray.size());
    BOOST_CHECK_EQUAL(workerOut, expectedArray);
}

BOOST_AUTO_TEST_SUITE_END()
}  // namespace bcos::test

namespace std
{

template <size_t length>
::std::ostream& operator<<(::std::ostream& stream, const std::array<std::byte, length>& hash)
{
    std::string str;
    str.reserve(hash.size() * 2);
    std::span<char> view{(char*)hash.data(), hash.size()};

    boost::algorithm::hex_lower(view.begin(), view.end(), std::back_inserter(str));
    stream << str;
    return stream;
}
}  // namespace std
