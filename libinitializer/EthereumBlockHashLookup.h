/// @file EthereumBlockHashLookup.h
/// @brief Compatibility forwarding header: the BLOCKHASH provider moved to
///        ethereum-executor/EthereumBlockHashLookup.h so transaction-scheduler's
///        EthereumBlockVerifier and libinitializer share one implementation.
#pragma once

#include "ethereum-executor/EthereumBlockHashLookup.h"

namespace bcos::initializer
{
using executor_v1::eth::ethBlockHashLookupFromStorage;
}  // namespace bcos::initializer
