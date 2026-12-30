#pragma once

#include "../TrivialObject.h"
#include "Hasher.h"
#include "OpenSSLEvpMd.h"
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <boost/exception/diagnostic_information.hpp>
#include <boost/throw_exception.hpp>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace bcos::crypto::hasher::openssl
{
enum class HasherType
{
    SM3,
    SHA3_256,
    SHA2_256,
    Keccak256,
    SHAKE256
};

namespace detail
{
struct EvpContextPool
{
    static constexpr size_t MAX_POOL_SIZE = 8;

    EvpContextPool() { m_contexts.reserve(4); }
    EvpContextPool(EvpContextPool const&) = delete;
    EvpContextPool& operator=(EvpContextPool const&) = delete;

    ~EvpContextPool()
    {
        for (auto* ctx : m_contexts)
        {
            EVP_MD_CTX_free(ctx);
        }
    }

    EVP_MD_CTX* acquire()
    {
        if (m_contexts.empty())
        {
            auto* ctx = EVP_MD_CTX_new();
            if (ctx == nullptr) [[unlikely]]
            {
                BOOST_THROW_EXCEPTION(std::runtime_error{"EVP_MD_CTX_new error!"});
            }
            return ctx;
        }
        auto* ctx = m_contexts.back();
        m_contexts.pop_back();
        return ctx;
    }

    void release(EVP_MD_CTX* ctx) noexcept
    {
        if (ctx == nullptr)
        {
            return;
        }
        if (m_contexts.size() >= MAX_POOL_SIZE) [[unlikely]]
        {
            EVP_MD_CTX_free(ctx);
            return;
        }
        try
        {
            m_contexts.push_back(ctx);
        }
        catch (...)
        {
            EVP_MD_CTX_free(ctx);
        }
    }

private:
    std::vector<EVP_MD_CTX*> m_contexts;
};

template <HasherType hasherType>
EvpContextPool& evpContextPool()
{
    thread_local EvpContextPool pool;
    return pool;
}
}  // namespace detail

template <HasherType hasherType>
class OpenSSLHasher
{
public:
    OpenSSLHasher() : m_mdCtx(detail::evpContextPool<hasherType>().acquire())
    {
        try
        {
            reset();
        }
        catch (...)
        {
            releaseContext();
            throw;
        }
    }

    OpenSSLHasher(const OpenSSLHasher&) = delete;
    OpenSSLHasher(OpenSSLHasher&& other) noexcept : m_mdCtx(std::exchange(other.m_mdCtx, nullptr))
    {}

    OpenSSLHasher& operator=(const OpenSSLHasher&) = delete;
    OpenSSLHasher& operator=(OpenSSLHasher&& other) noexcept
    {
        if (this != &other)
        {
            releaseContext();
            m_mdCtx = std::exchange(other.m_mdCtx, nullptr);
        }
        return *this;
    }

    ~OpenSSLHasher() { releaseContext(); }

    constexpr static size_t HASH_SIZE = 32;
    constexpr static size_t hashSize() { return HASH_SIZE; }

    /// Reset the digest state to an empty stream for the configured algorithm. A hasher must be
    /// reset() before starting a new hash round after final().
    void reset()
    {
        if (!EVP_DigestInit_ex(m_mdCtx, chooseMD(), nullptr)) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"EVP_DigestInit error!"});
        }
    }

    void update(bcos::crypto::trivial::Object auto const& in)
    {
        auto view = bcos::crypto::trivial::toView(std::forward<decltype(in)>(in));
        if (!EVP_DigestUpdate(m_mdCtx, view.data(), view.size())) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"EVP_DigestUpdate error!"});
        }
    }

    void update(std::span<std::byte const> in)
    {
        if (!EVP_DigestUpdate(
                m_mdCtx, reinterpret_cast<unsigned char const*>(in.data()), in.size())) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"EVP_DigestUpdate error!"});
        }
    }

    /// Finalize the current stream and write the digest to @p out. For SHAKE256 @p outlen
    /// selects the number of output bytes (default 32); fixed-size algorithms always write
    /// HASH_SIZE bytes. The stream state is finalized after this call: call reset() before
    /// reusing the hasher.
    void final(bcos::crypto::trivial::Object auto& out, size_t outlen = HASH_SIZE)
    {
        bcos::crypto::trivial::resizeTo(out, outlen);
        auto view = bcos::crypto::trivial::toView(std::forward<decltype(out)>(out));
        final(view, outlen);
    }

    void final(std::span<std::byte> out, size_t outlen = HASH_SIZE)
    {
        if (out.size() < outlen) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::invalid_argument{"Output size too short!"});
        }
        if (!digestFinal(m_mdCtx, out, outlen)) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"EVP_DigestFinal error!"});
        }
    }

    /// Non-destructive snapshot: writes the digest to @p out without finalizing the stream.
    /// For SHAKE256 @p outlen selects the number of output bytes (default 32); fixed-size
    /// algorithms always write HASH_SIZE bytes.
    void digest(bcos::crypto::trivial::Object auto& out, size_t outlen = HASH_SIZE)
    {
        bcos::crypto::trivial::resizeTo(out, outlen);
        auto view = bcos::crypto::trivial::toView(std::forward<decltype(out)>(out));
        digest(view, outlen);
    }

    void digest(std::span<std::byte> out, size_t outlen = HASH_SIZE)
    {
        if (out.size() < outlen) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::invalid_argument{"Output size too short!"});
        }
        auto& pool = detail::evpContextPool<hasherType>();
        auto* snapshot = pool.acquire();
        struct SnapshotGuard
        {
            detail::EvpContextPool& pool;
            EVP_MD_CTX* ctx;
            ~SnapshotGuard() { pool.release(ctx); }
        } guard{pool, snapshot};

        if (!EVP_MD_CTX_copy_ex(snapshot, m_mdCtx)) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"EVP_MD_CTX_copy_ex error!"});
        }
        if (!digestFinal(snapshot, out, outlen)) [[unlikely]]
        {
            BOOST_THROW_EXCEPTION(std::runtime_error{"EVP_DigestFinal error!"});
        }
    }

    const EVP_MD* chooseMD() const
    {
        if constexpr (hasherType == HasherType::SM3)
        {
            return bcos::crypto::hasher::sm3MD();
        }
        else if constexpr (hasherType == HasherType::SHA3_256)
        {
            return bcos::crypto::hasher::sha3_256MD();
        }
        else if constexpr (hasherType == HasherType::SHA2_256)
        {
            return bcos::crypto::hasher::sha256MD();
        }
        else if constexpr (hasherType == HasherType::Keccak256)
        {
            return bcos::crypto::hasher::keccak256MD();
        }
        else if constexpr (hasherType == HasherType::SHAKE256)
        {
            return bcos::crypto::hasher::shake256MD();
        }
        else
        {
            static_assert(!sizeof(*this), "Unknown EVP Type!");
        }
    }

    OpenSSLHasher clone() const { return {}; }

private:
    bool digestFinal(EVP_MD_CTX* ctx, std::span<std::byte> out, size_t outlen) const
    {
        if constexpr (hasherType == HasherType::SHAKE256)
        {
            return EVP_DigestFinalXOF(ctx, reinterpret_cast<unsigned char*>(out.data()), outlen) !=
                   0;
        }
        else
        {
            return EVP_DigestFinal_ex(ctx, reinterpret_cast<unsigned char*>(out.data()), nullptr) !=
                   0;
        }
    }

    void releaseContext() noexcept
    {
        if (m_mdCtx != nullptr)
        {
            detail::evpContextPool<hasherType>().release(m_mdCtx);
            m_mdCtx = nullptr;
        }
    }

    EVP_MD_CTX* m_mdCtx = nullptr;
};

using OpenSSL_SHA3_256_Hasher = OpenSSLHasher<HasherType::SHA3_256>;
using OpenSSL_SHA2_256_Hasher = OpenSSLHasher<HasherType::SHA2_256>;
using OpenSSL_SM3_Hasher = OpenSSLHasher<HasherType::SM3>;
using OpenSSL_Keccak256_Hasher = OpenSSLHasher<HasherType::Keccak256>;
using OpenSSL_SHAKE256_Hasher = OpenSSLHasher<HasherType::SHAKE256>;

static_assert(Hasher<OpenSSL_SHA3_256_Hasher>, "Assert OpenSSLHasher type");
static_assert(Hasher<OpenSSL_SHA2_256_Hasher>, "Assert OpenSSLHasher type");
static_assert(Hasher<OpenSSL_SM3_Hasher>, "Assert OpenSSLHasher type");
static_assert(Hasher<OpenSSL_Keccak256_Hasher>, "Assert OpenSSLHasher type");
static_assert(Hasher<OpenSSL_SHAKE256_Hasher>, "Assert OpenSSLHasher type");

}  // namespace bcos::crypto::hasher::openssl
