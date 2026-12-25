// FISCO BCOS
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <bcos-crypto/interfaces/crypto/CommonType.h>
#include <bcos-task/Wait.h>
#include <atomic>
#include <cstdint>
#include <optional>

namespace bcos::test
{
inline bcos::crypto::HashType nextTreeNodeId()
{
    static std::atomic<std::uint64_t> nextId{0x100000000ULL};
    return bcos::crypto::HashType(bcos::crypto::HashType::ArithType(nextId.fetch_add(1)));
}

template <typename Storage, typename View>
bcos::crypto::HashType attachTreeLayer(Storage& storage, View& view,
    std::optional<bcos::crypto::HashType> id = std::nullopt,
    std::optional<bcos::crypto::HashType> parent = std::nullopt)
{
    auto const nodeId = id.value_or(nextTreeNodeId());
    storage.attach(nodeId, parent.value_or(storage.finalizedTip()), {view.m_mutableStorage});
    return nodeId;
}

template <typename Storage, typename View>
bcos::crypto::HashType finalizeTreeLayer(Storage& storage, View& view,
    std::optional<bcos::crypto::HashType> id = std::nullopt,
    std::optional<bcos::crypto::HashType> parent = std::nullopt)
{
    auto const nodeId = attachTreeLayer(storage, view, id, parent);
    task::syncWait(storage.finalizeUpTo(nodeId));
    return nodeId;
}
}  // namespace bcos::test
