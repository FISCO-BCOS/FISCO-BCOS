/**
 *  Copyright (C) 2026 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "bcos-utilities/Exceptions.h"

namespace bcos::storage2
{
DERIVE_BCOS_EXCEPTION(UnknownStorageNodeError);
DERIVE_BCOS_EXCEPTION(StorageNodeConflictError);
DERIVE_BCOS_EXCEPTION(StaleStorageParentError);
DERIVE_BCOS_EXCEPTION(InvalidStorageFinalizationError);
DERIVE_BCOS_EXCEPTION(StorageTreeInitializedError);
}  // namespace bcos::storage2
