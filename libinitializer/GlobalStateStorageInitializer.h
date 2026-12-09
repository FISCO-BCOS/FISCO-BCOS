#pragma once

#include "bcos-framework/storage2/AnyStorage.h"
#include "bcos-framework/storage2/MemoryStorage.h"
#include "bcos-framework/storage2/MultiLayerStorage.h"
#include "bcos-storage/CheckpointRocksDBStorage.h"
#include "bcos-storage/StateKVResolver.h"
#include <bcos-framework/transaction-executor/StateKey.h>
#include <memory>
#include <optional>
#include <string>

namespace bcos::initializer
{
using GlobalStateMutableStorage =
    bcos::storage2::memory_storage::MemoryStorage<bcos::executor_v1::StateKey,
        bcos::executor_v1::StateValue,
        bcos::storage2::memory_storage::ORDERED | bcos::storage2::memory_storage::LOGICAL_DELETION>;

using GlobalStateCacheStorage =
    bcos::storage2::memory_storage::MemoryStorage<bcos::executor_v1::StateKey,
        bcos::executor_v1::StateValue,
        bcos::storage2::memory_storage::CONCURRENT | bcos::storage2::memory_storage::LRU>;

using GlobalStateCheckpointStorage =
    bcos::storage2::rocksdb::CheckpointRocksDBStorage<bcos::executor_v1::StateKey,
        bcos::executor_v1::StateValue, bcos::storage2::rocksdb::StateKeyResolver,
        bcos::storage2::rocksdb::StateValueResolver>;

using GlobalStateStorage = bcos::storage2::MultiLayerStorage<GlobalStateMutableStorage,
    GlobalStateCacheStorage, GlobalStateCheckpointStorage>;

class GlobalStateStorageInitializer
{
public:
    using Ptr = std::shared_ptr<GlobalStateStorageInitializer>;

    explicit GlobalStateStorageInitializer(std::string const& storageRootPath,
        bcos::storage2::rocksdb::RocksDBCheckpointOption const& rocksDBOption = {});

    static Ptr build(std::string const& storageRootPath,
        bcos::storage2::rocksdb::RocksDBCheckpointOption const& rocksDBOption = {});

    GlobalStateStorage& storage() { return m_storage; }
    GlobalStateStorage const& storage() const { return m_storage; }

    ::rocksdb::DB& rocksDB() { return m_storage.latestBackend().rocksDB(); }

private:
    GlobalStateCacheStorage m_cacheStorage;
    GlobalStateCheckpointStorage m_checkpointStorage;
    GlobalStateStorage m_storage;
};

/// Type-erase a state view into an AnyStorage handle that OWNS it: the erased reference
/// points into the view, so the view must outlive the handle — the aliasing shared_ptr ties
/// both to the same owner. eth_getStorageAt's latest-state path uses this to get a consistent
/// point-in-time snapshot per request.
template <class ViewType>
std::shared_ptr<bcos::storage2::AnyStorage<executor_v1::StateKey, executor_v1::StateValue>>
forkLatestStateView(ViewType view)
{
    return bcos::storage2::makeOwningAnyStorage<executor_v1::StateKey, executor_v1::StateValue>(
        std::move(view));
}

/// Return a finalized snapshot as an owning AnyStorage handle. A state read tagged
/// "latest" must not observe unfinalized block state, and must agree with the finalized
/// plane the ledger / scheduler serve.
template <class Storage>
std::shared_ptr<bcos::storage2::AnyStorage<executor_v1::StateKey, executor_v1::StateValue>>
finalizedStateView(Storage& storage)
{
    return forkLatestStateView(storage.finalizedView());
}
}  // namespace bcos::initializer
