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
 * @file MPTNodeReadStorage.h
 * @brief MPTNodeReadStorage — the eth_getProof node reader (M8.3 wiring): a read-only
 *        (h256 -> raw RLP bytes) facade over the ordinary "/mpt/" state rows of a committed
 *        state storage, plus makeMPTNodeReader() producing the owning AnyStorage handle
 *        NodeService::setMPTNodeReader expects
 */
#pragma once

#include "NodeStorageCodec.h"
#include <bcos-framework/storage/Entry.h>
#include <bcos-framework/storage2/AnyStorage.h>
#include <bcos-framework/storage2/Storage.h>
#include <bcos-storage/KeyPrefixes.h>
#include <bcos-task/Task.h>
#include <bcos-utilities/Common.h>
#include <bcos-utilities/FixedBytes.h>
#include <boost/throw_exception.hpp>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <vector>

namespace bcos::storage2
{

/// The read-side sibling of the scheduler's ViewNodeStorage (MPTNodeStorage.h): where that
/// adapter rides a block's execute view so the builder sees pending layers, this one wraps a
/// COMMITTED storage — production wires it over GlobalStateStorage::latestBackend(), the
/// plane every committed block's node rows were merged into — because eth_getProof answers
/// for committed headers only and must never see an in-flight block's rows.
///
/// Reads translate h256 -> StateKey{"/mpt/", digest} (KeyPrefixes.h::mptNodeStateKey) and
/// unwrap the Entry value to its raw bytes; a missing row is std::nullopt, the miss shape
/// generateProof's proofWalk maps to its rootMissing / BlockNotCommitted handling.
///
/// AnyStorage's type-erasure model instantiates the FULL storage surface (its StorageModel
/// virtuals are not SFINAE-guarded), so the mutating and scanning entry points exist here
/// only to satisfy that instantiation — each throws std::logic_error: the proof path is
/// strictly read-only and nothing may write state through an RPC-held handle.
template <class Storage>
class MPTNodeReadStorage
{
public:
    using Key = bcos::h256;
    using Value = bcos::bytes;

    explicit MPTNodeReadStorage(Storage& storage) : m_storage(std::addressof(storage)) {}

    task::Task<std::optional<bcos::bytes>> readOne(bcos::h256 key)
    {
        auto entry = co_await storage2::readOne(*m_storage, storage2::mptNodeStateKey(key));
        if (!entry)
        {
            co_return std::nullopt;
        }
        auto raw = entry->get();
        co_return decodeStoredNode(raw).rlp;
    }

    task::Task<std::vector<std::optional<bcos::bytes>>> readSome(std::ranges::input_range auto keys)
    {
        // One batched read: a proof walk resolves whole node paths at a time.
        auto entries = co_await storage2::readSome(
            *m_storage, keys | std::ranges::views::transform(
                                   [](auto const& key) { return storage2::mptNodeStateKey(key); }));

        std::vector<std::optional<bcos::bytes>> values;
        values.reserve(entries.size());
        for (auto const& entry : entries)
        {
            if (!entry)
            {
                values.emplace_back(std::nullopt);
                continue;
            }
            auto raw = entry->get();
            values.emplace_back(decodeStoredNode(raw).rlp);
        }
        co_return values;
    }

    // --- read-only guard rail: everything below throws, see the class comment ---

    /// The iterator type range() nominally yields; never actually produced. The unreachable
    /// co_returns below keep each guard a coroutine, so the throw surfaces at co_await like
    /// every other storage error.
    struct NoIterator
    {
        task::Task<std::optional<std::pair<bcos::h256, StorageValueType<bcos::bytes>>>> next()
        {
            throwReadOnly();
            co_return std::nullopt;
        }
    };

    task::Task<void> writeOne(bcos::h256 /*key*/, bcos::bytes /*value*/)
    {
        throwReadOnly();
        co_return;
    }
    task::Task<void> writeSome(std::ranges::input_range auto /*keyValues*/)
    {
        throwReadOnly();
        co_return;
    }
    task::Task<void> removeOne(bcos::h256 /*key*/, auto&&... /*tags*/)
    {
        throwReadOnly();
        co_return;
    }
    task::Task<void> removeSome(std::ranges::input_range auto /*keys*/, auto&&... /*tags*/)
    {
        throwReadOnly();
        co_return;
    }
    task::Task<NoIterator> range(auto&&... /*args*/)
    {
        throwReadOnly();
        co_return NoIterator{};
    }

private:
    [[noreturn]] static void throwReadOnly()
    {
        BOOST_THROW_EXCEPTION(std::logic_error(
            "MPTNodeReadStorage is a read-only view over committed MPT node rows"));
    }

    Storage* m_storage;
};

/// Probe the first node row at startup. Existing databases are expected to use one node format,
/// so this detects the legacy layout without turning compatibility validation into a table scan.
template <class Storage>
task::Task<void> validateMPTNodeStorageFormat(Storage& storage)
{
    auto iterator = co_await storage2::range(storage, storage2::RANGE_SEEK,
        bcos::executor_v1::StateKey{storage2::kMPTTable, std::string_view{}});
    while (auto item = co_await iterator.next())
    {
        bcos::executor_v1::StateKeyView const key{std::get<0>(*item)};
        if (key.m_table != storage2::kMPTTable)
        {
            break;
        }
        if (key.m_key.size() != bcos::h256::SIZE)
        {
            continue;
        }
        auto const* entry = std::get_if<bcos::storage::Entry>(std::addressof(std::get<1>(*item)));
        if (!entry)
        {
            continue;
        }
        try
        {
            (void)decodeStoredNode(entry->get());
        }
        catch (MPTNodeStorageError const&)
        {
            BOOST_THROW_EXCEPTION(MPTNodeStorageError{} << bcos::errinfo_comment(
                                      "incompatible MPT node storage format: expected "
                                      "[refCount, deadline, rawNodeRlp], but found legacy raw-RLP "
                                      "or malformed data. Reinitialize or resynchronize the state "
                                      "database before starting this binary; older binaries "
                                      "cannot read the new format"));
        }
        co_return;
    }
}

/// Build an owning adapter. An lvalue storage is borrowed, while an rvalue view is moved
/// into the handle. Supply @p backendOwner if the underlying backend needs to be retained.
template <class Storage>
[[nodiscard]] std::shared_ptr<AnyStorage<bcos::h256, bcos::bytes>> makeMPTNodeReader(
    Storage&& storage, std::shared_ptr<const void> backendOwner = {})
{
    struct OwningReader
    {
        std::shared_ptr<const void> backendOwner;
        Storage storage;
        MPTNodeReadStorage<std::remove_reference_t<Storage>> adapter;
        std::optional<AnyStorage<bcos::h256, bcos::bytes>> erased;

        OwningReader(Storage&& s, std::shared_ptr<const void> backend)
          : backendOwner(std::move(backend)), storage(std::forward<Storage>(s)), adapter(storage)
        {
            erased.emplace(adapter);
        }
    };
    auto owner =
        std::make_shared<OwningReader>(std::forward<Storage>(storage), std::move(backendOwner));
    return {owner, std::addressof(*owner->erased)};
}

}  // namespace bcos::storage2
