/*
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
 * @file LeanSphincsHash.h
 */

#pragma once

#include "LeanSphincsParams.h"
#include <bcos-crypto/hasher/Keccak256.h>
#include <openssl/evp.h>
#include <memory>
#include <stdexcept>
#include <vector>

namespace bcos::crypto::leansphincs
{
enum class HashAlgorithm
{
    Keccak256,
    Shake256,
};

namespace detail
{
inline EVP_MD const* shake256MD()
{
    static const std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)> md(
        EVP_MD_fetch(nullptr, "SHAKE256", nullptr), &EVP_MD_free);
    if (md) [[likely]]
    {
        return md.get();
    }
    return EVP_shake256();
}

struct EvpContextPool
{
    std::vector<EVP_MD_CTX*> contexts;

    EvpContextPool() { contexts.reserve(4); }
    EvpContextPool(EvpContextPool const&) = delete;
    EvpContextPool& operator=(EvpContextPool const&) = delete;

    ~EvpContextPool()
    {
        for (auto* ctx : contexts)
        {
            EVP_MD_CTX_free(ctx);
        }
    }

    EVP_MD_CTX* acquire()
    {
        if (contexts.empty())
        {
            auto* ctx = EVP_MD_CTX_new();
            if (ctx == nullptr) [[unlikely]]
            {
                throw std::runtime_error("leanSPHINCS: EVP_MD_CTX_new failed");
            }
            return ctx;
        }
        auto* ctx = contexts.back();
        contexts.pop_back();
        return ctx;
    }

    void release(EVP_MD_CTX* _ctx) noexcept
    {
        if (_ctx == nullptr)
        {
            return;
        }
        try
        {
            contexts.push_back(_ctx);
        }
        catch (...)
        {
            EVP_MD_CTX_free(_ctx);
        }
    }
};

inline EvpContextPool& evpContextPool()
{
    thread_local EvpContextPool pool;
    return pool;
}
}  // namespace detail

class LeanSphincsHasher
{
public:
    explicit LeanSphincsHasher(HashAlgorithm _algorithm) : m_algorithm(_algorithm)
    {
        EVP_MD const* md = (_algorithm == HashAlgorithm::Shake256) ?
                               detail::shake256MD() :
                               bcos::crypto::hasher::keccak256MD();
        auto* ctx = detail::evpContextPool().acquire();
        if (EVP_DigestInit_ex(ctx, md, nullptr) != 1)
        {
            detail::evpContextPool().release(ctx);
            throw std::runtime_error("leanSPHINCS: EVP_DigestInit_ex failed");
        }
        m_ctx = ctx;
    }

    ~LeanSphincsHasher()
    {
        detail::evpContextPool().release(m_ctx);
        m_ctx = nullptr;
    }

    LeanSphincsHasher(LeanSphincsHasher const&) = delete;
    LeanSphincsHasher& operator=(LeanSphincsHasher const&) = delete;
    LeanSphincsHasher(LeanSphincsHasher&&) = delete;
    LeanSphincsHasher& operator=(LeanSphincsHasher&&) = delete;

    void update(bytesConstRef _data) { update(_data.data(), _data.size()); }

    void update(bcos::byte const* _data, size_t _size)
    {
        if (_size == 0)
        {
            return;
        }
        if (EVP_DigestUpdate(m_ctx, _data, _size) != 1) [[unlikely]]
        {
            throw std::runtime_error("leanSPHINCS: EVP_DigestUpdate failed");
        }
    }

    // Keccak256 writes 32 bytes to _out; Shake256 writes _outLen bytes.
    void finalize(bcos::byte* _out, size_t _outLen)
    {
        if (m_algorithm == HashAlgorithm::Shake256)
        {
            if (EVP_DigestFinalXOF(m_ctx, _out, _outLen) != 1) [[unlikely]]
            {
                throw std::runtime_error("leanSPHINCS: EVP_DigestFinalXOF failed");
            }
            return;
        }
        unsigned int digestLen = 0;
        if (EVP_DigestFinal_ex(m_ctx, reinterpret_cast<unsigned char*>(_out), &digestLen) != 1)
            [[unlikely]]
        {
            throw std::runtime_error("leanSPHINCS: EVP_DigestFinal_ex failed");
        }
    }

private:
    EVP_MD_CTX* m_ctx = nullptr;
    HashAlgorithm m_algorithm;
};
}  // namespace bcos::crypto::leansphincs
