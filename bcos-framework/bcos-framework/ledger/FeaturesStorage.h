#pragma once
#include "../ledger/LedgerTypeDef.h"
#include "../storage/Entry.h"
#include "../storage/Serialize.h"
#include "../storage2/Storage.h"
#include "../transaction-executor/StateKey.h"
#include "Features.h"
#include "bcos-task/Task.h"
#include <boost/lexical_cast.hpp>
#include <ranges>
#include <vector>

namespace bcos::ledger
{
inline task::Task<void> readFromStorage(Features& features, auto& storage, long blockNumber)
    requires requires { storage2::readSome(storage, std::vector<executor_v1::StateKeyView>{}); }
{
    auto const& flags = magic_enum::enum_values<Features::Flag>();
    std::vector<executor_v1::StateKeyView> keys;
    keys.reserve(flags.size());
    for (auto flag : flags)
    {
        keys.emplace_back(SYS_CONFIG, magic_enum::enum_name(flag));
    }
    auto entries = co_await storage2::readSome(storage, std::move(keys));
    for (auto&& [flag, entry] : std::ranges::views::zip(flags, entries))
    {
        if (entry)
        {
            auto [value, enableNumber] =
                storage::serialize::decode<ledger::SystemConfigEntry>(entry->get());
            if (blockNumber >= enableNumber)
            {
                features.set(flag);
                features.setActivationBlock(flag, enableNumber);
            }
        }
    }
}

inline task::Task<void> Features::readFromStorage(
    storage2::ReadableStorage<executor_v1::StateKeyView> auto& storage, long blockNumber)
{
    return ledger::readFromStorage(*this, storage, blockNumber);
}

inline task::Task<void> Features::writeToStorage(
    storage2::WritableStorage<executor_v1::StateKey, storage::Entry> auto& storage,
    long blockNumber, bool ignoreDuplicate) const
{
    for (auto [flag, name, value] : flags())
    {
        if (value && !(ignoreDuplicate && co_await storage2::existsOne(storage,
                                              executor_v1::StateKeyView(ledger::SYS_CONFIG, name))))
        {
            storage::Entry entry;
            entry.set(storage::serialize::encode(
                SystemConfigEntry{boost::lexical_cast<std::string>((int)value), blockNumber}));
            co_await storage2::writeOne(
                storage, executor_v1::StateKey(ledger::SYS_CONFIG, name), std::move(entry));
        }
    }
}

inline task::Task<void> writeToStorage(Features const& features,
    storage2::WritableStorage<executor_v1::StateKey, executor_v1::StateValue> auto& storage,
    long blockNumber)
{
    decltype(auto) flags = features.flags() | std::ranges::views::filter(
                                                  [](auto&& tuple) { return std::get<2>(tuple); });
    co_await storage2::writeSome(std::forward<decltype(storage)>(storage),
        std::ranges::views::transform(flags, [&](auto&& tuple) {
            storage::Entry entry;
            entry.set(storage::serialize::encode(SystemConfigEntry{
                boost::lexical_cast<std::string>((int)std::get<2>(tuple)), blockNumber}));
            return std::make_tuple(
                executor_v1::StateKey(ledger::SYS_CONFIG, std::get<1>(tuple)), std::move(entry));
        }));
}

}  // namespace bcos::ledger
