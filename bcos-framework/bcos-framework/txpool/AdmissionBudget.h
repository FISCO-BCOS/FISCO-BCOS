#pragma once

#include "bcos-framework/protocol/Transaction.h"
#include <optional>

namespace bcos::txpool
{
struct AdmissionBudget
{
    bool enabled = false;
    u512 balance = 0;
    protocol::CostBasis basis = protocol::CostBasis::MaxCost;
    u512 additionalCost = 0;
    std::optional<u256> senderNonce;
    std::optional<u256> fromNonce;
    std::optional<crypto::HashType> headHash;
};
}  // namespace bcos::txpool
