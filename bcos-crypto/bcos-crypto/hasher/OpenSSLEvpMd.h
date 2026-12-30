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
 * @file OpenSSLEvpMd.h
 * @brief Process-wide cached EVP_MD objects for the hashing algorithms.
 */
#pragma once

#include <openssl/evp.h>
#include <memory>
#include <stdexcept>

namespace bcos::crypto::hasher
{
inline const EVP_MD* sm3MD()
{
    static const std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)> md(
        EVP_MD_fetch(nullptr, "SM3", nullptr), &EVP_MD_free);
    if (md) [[likely]]
    {
        return md.get();
    }
    if (auto* legacy = EVP_sm3())
    {
        return legacy;
    }
    throw std::runtime_error("EVP_MD_fetch SM3 error!");
}

inline const EVP_MD* sha3_256MD()
{
    static const std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)> md(
        EVP_MD_fetch(nullptr, "SHA3-256", nullptr), &EVP_MD_free);
    if (md) [[likely]]
    {
        return md.get();
    }
    if (auto* legacy = EVP_sha3_256())
    {
        return legacy;
    }
    throw std::runtime_error("EVP_MD_fetch SHA3-256 error!");
}

inline const EVP_MD* sha256MD()
{
    static const std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)> md(
        EVP_MD_fetch(nullptr, "SHA2-256", nullptr), &EVP_MD_free);
    if (md) [[likely]]
    {
        return md.get();
    }
    if (auto* legacy = EVP_sha256())
    {
        return legacy;
    }
    throw std::runtime_error("EVP_MD_fetch SHA2-256 error!");
}

inline const EVP_MD* keccak256MD()
{
    static const std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)> md(
        EVP_MD_fetch(nullptr, "KECCAK-256", nullptr), &EVP_MD_free);
    if (!md) [[unlikely]]
    {
        throw std::runtime_error("EVP_MD_fetch KECCAK-256 error!");
    }
    return md.get();
}

inline const EVP_MD* shake256MD()
{
    static const std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)> md(
        EVP_MD_fetch(nullptr, "SHAKE256", nullptr), &EVP_MD_free);
    if (md) [[likely]]
    {
        return md.get();
    }
    if (auto* legacy = EVP_shake256())
    {
        return legacy;
    }
    throw std::runtime_error("EVP_MD_fetch SHAKE256 error!");
}
}  // namespace bcos::crypto::hasher
