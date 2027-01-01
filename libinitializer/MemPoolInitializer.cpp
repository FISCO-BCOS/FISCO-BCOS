#include "MemPoolInitializer.h"

bcos::initializer::MemPoolInitializer::Ptr bcos::initializer::MemPoolInitializer::build(
    bcos::txpool::MemPoolConfig config)
{
    auto initializer = std::make_shared<MemPoolInitializer>(config);
    initializer->memPool().startCleanup();
    return initializer;
}
