#include "bcos-crypto/hasher/AnyHasher.h"
#include "bcos-crypto/hasher/OpenSSLHasher.h"
#include <boost/test/unit_test.hpp>
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>

using namespace bcos::crypto::hasher;

namespace
{
// A SnapshotHasher with reset(): AnyHasher forwards reset().
struct ResettableTestHasher
{
    char value = 0;

    void reset() { value = 0; }
    void update(std::span<std::byte const> input)
    {
        if (!input.empty())
        {
            value = static_cast<char>(value + std::to_integer<int>(input.front()));
        }
    }
    void final(std::span<std::byte> output)
    {
        std::fill(output.begin(), output.end(),
            static_cast<std::byte>(static_cast<unsigned char>(value)));
    }
    void digest(std::span<std::byte> output) { final(output); }
    ResettableTestHasher clone() const { return {}; }
    size_t hashSize() const { return 32; }
};

// A SnapshotHasher without reset(): AnyHasher::reset() is a no-op and its own streaming semantics
// are preserved.
struct NonResettableTestHasher
{
    std::string data;

    void update(std::span<std::byte const> input)
    {
        data.append(reinterpret_cast<char const*>(input.data()), input.size());
    }
    void final(std::span<std::byte> output)
    {
        for (size_t i = 0; i < output.size(); ++i)
        {
            output[i] = data.empty() ? std::byte{0} : static_cast<std::byte>(data[i % data.size()]);
        }
    }
    void digest(std::span<std::byte> output) { final(output); }
    NonResettableTestHasher clone() const { return {}; }
    size_t hashSize() const { return 32; }
};
}  // namespace

struct TestAnyHasher2Fixture
{
};

BOOST_FIXTURE_TEST_SUITE(TestAnyHasher2, TestAnyHasher2Fixture)

BOOST_AUTO_TEST_CASE(testHash)
{
    AnyHasher anyHasher2(openssl::OpenSSL_SHA3_256_Hasher{});

    std::string a = "str123456789012345678901234567890";
    anyHasher2.update(a);
    std::string result1(32, 0);
    anyHasher2.final(result1);

    openssl::OpenSSL_SHA3_256_Hasher hasher;
    hasher.update(a);
    std::string result2(32, 0);
    hasher.final(result2);

    BOOST_CHECK_EQUAL(result1, result2);
}

BOOST_AUTO_TEST_CASE(testClone)
{
    AnyHasher hasher(openssl::OpenSSL_SHA3_256_Hasher{});
    std::string input = "str123456789012345678901234567890";
    hasher.update(input);
    auto clone = hasher.clone();

    std::string parentDigest;
    hasher.digest(parentDigest);
    std::string cloneDigest;
    clone.digest(cloneDigest);
    BOOST_CHECK_NE(parentDigest, cloneDigest);

    AnyHasher empty(openssl::OpenSSL_SHA3_256_Hasher{});
    std::string emptyDigest;
    empty.digest(emptyDigest);
    BOOST_CHECK_EQUAL(cloneDigest, emptyDigest);
    BOOST_CHECK_EQUAL(clone.hashSize(), cloneDigest.size());
}

BOOST_AUTO_TEST_CASE(testDigest)
{
    AnyHasher hasher(openssl::OpenSSL_Keccak256_Hasher{});
    std::string abc = "abc";
    hasher.update(abc);

    std::string firstDigest;
    hasher.digest(firstDigest);
    std::string repeatedDigest;
    hasher.digest(repeatedDigest);
    BOOST_CHECK_EQUAL(firstDigest, repeatedDigest);

    std::string def = "def";
    hasher.update(def);
    std::string continuedDigest;
    hasher.digest(continuedDigest);

    AnyHasher reference(openssl::OpenSSL_Keccak256_Hasher{});
    std::string abcdef = "abcdef";
    reference.update(abcdef);
    std::string expectedDigest;
    reference.final(expectedDigest);
    BOOST_CHECK_EQUAL(continuedDigest, expectedDigest);
}

BOOST_AUTO_TEST_CASE(testOutputValidation)
{
    AnyHasher hasher(openssl::OpenSSL_Keccak256_Hasher{});
    std::array<std::byte, 31> shortOutput{};
    BOOST_CHECK_THROW(
        hasher.digest(std::span<std::byte>{shortOutput}), boost::wrapexcept<std::invalid_argument>);
    BOOST_CHECK_THROW(
        hasher.final(std::span<std::byte>{shortOutput}), boost::wrapexcept<std::invalid_argument>);
    BOOST_CHECK_THROW(hasher.digest(shortOutput), boost::wrapexcept<std::runtime_error>);
    BOOST_CHECK_THROW(hasher.final(shortOutput), boost::wrapexcept<std::runtime_error>);

    std::array<std::uint32_t, 8> wideOutput{};
    BOOST_CHECK_THROW(hasher.digest(wideOutput), boost::wrapexcept<std::runtime_error>);
    BOOST_CHECK_THROW(hasher.final(wideOutput), boost::wrapexcept<std::runtime_error>);
}

BOOST_AUTO_TEST_CASE(testResetAndCopiedHandles)
{
    AnyHasher hasher(openssl::OpenSSL_Keccak256_Hasher{});
    std::string ab = "ab";
    hasher.update(ab);
    AnyHasher copy = hasher;  // shares the underlying stream
    std::string c = "c";
    copy.update(c);
    std::string shared;
    hasher.digest(shared);

    AnyHasher abcReference(openssl::OpenSSL_Keccak256_Hasher{});
    std::string abc = "abc";
    abcReference.update(abc);
    std::string abcDigest;
    abcReference.final(abcDigest);
    BOOST_CHECK_EQUAL(shared, abcDigest);

    // reset() through one handle resets the shared stream.
    AnyHasher copy2 = hasher;
    copy2.reset();
    std::string afterReset;
    hasher.digest(afterReset);
    AnyHasher emptyReference(openssl::OpenSSL_Keccak256_Hasher{});
    std::string emptyDigest;
    emptyReference.digest(emptyDigest);
    BOOST_CHECK_EQUAL(afterReset, emptyDigest);

    // One-shot hash resets before hashing.
    std::string a = "a";
    hasher.update(a);
    std::string oneShot;
    hasher.hash(abc, oneShot);
    BOOST_CHECK_EQUAL(oneShot, abcDigest);
}

BOOST_AUTO_TEST_CASE(testResetAdapters)
{
    // Resettable custom hasher: reset() clears the accumulated byte.
    AnyHasher resettable{ResettableTestHasher{}};
    std::string a = "a";
    resettable.update(a);
    std::string digestA;
    resettable.digest(digestA);
    BOOST_CHECK_EQUAL(digestA[0], 'a');
    std::string b = "b";
    resettable.hash(b, digestA);
    BOOST_CHECK_EQUAL(digestA[0], 'b');

    // Non-resettable custom hasher: reset() is a no-op and its streaming semantics are preserved.
    AnyHasher nonResettable{NonResettableTestHasher{}};
    nonResettable.update(a);
    nonResettable.reset();
    nonResettable.update(b);
    std::string streamed;
    nonResettable.digest(streamed);
    BOOST_CHECK_EQUAL(streamed[0], 'a');
    BOOST_CHECK_EQUAL(streamed[1], 'b');
}

BOOST_AUTO_TEST_SUITE_END()
