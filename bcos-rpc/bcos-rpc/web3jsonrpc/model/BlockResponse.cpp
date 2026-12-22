#include "BlockResponse.h"
#include "Log.h"

#include <bcos-framework/protocol/Protocol.h>
#include <bcos-ledger/mpt/Constants.h>
#include <bcos-rlp-protocol/BlockHeaderHash.h>
#include <bcos-rlp-protocol/EthBlockHeader.h>
#include <bcos-rpc/web3jsonrpc/utils/util.h>
#include <bcos-utilities/Bloom.h>

#include <range/v3/view/enumerate.hpp>

namespace bcos::rpc
{
namespace
{
bcos::crypto::HashType formatHeader(
    Json::Value& result, const bcos::protocol::BlockHeader& header, bcos::bytesConstRef logsBloom)
{
    auto blockNumber = header.number();
    auto const ethVersion = header.ethBlockVersion();
    auto const isEth = ethVersion != bcos::protocol::EthBlockVersion::NON_ETH;
    auto const isOp = bcos::protocol::isOpEthereumBlock(header);
    auto const isEthLike = isEth || isOp;
    auto blockHash = bcos::protocol::canonicalBlockHash(header);

    result["number"] = toQuantity(blockNumber);
    result["hash"] = blockHash.hexPrefixed();
    // Genesis headers never carry parentInfo: BlockHeaderImpl::parentInfo() returns the
    // zero hash for an empty list, so reading it verbatim reproduces the historical
    // forced-zero behavior. This relies on every genesis build path leaving parentInfo
    // unset (Ledger.cpp documents this invariant); a future artifact that carries a
    // non-zero parent would surface here as a changed RPC value.
    result["parentHash"] = header.parentInfo().blockHash.hexPrefixed();

    if (isEthLike)
    {
        // Ethereum and OP carry these fields in the header.
        result["nonce"] = header.nonce().hexPrefixed();
        result["sha3Uncles"] = header.uncleHash().hexPrefixed();
        // EIP-55 checksummed address, matching geth's eth_getBlock* output.
        result["miner"] = "0x" + checksummedHexAddress(header.coinbase().hex());
        result["difficulty"] = toQuantity(header.difficulty());
        result["mixHash"] = header.prevRandao().hexPrefixed();
    }
    else
    {
        // FISCO-BCOS header: fixed Ethereum-compatible empty values, miner derived from
        // the sealer list (FISCO headers carry no coinbase).
        result["nonce"] = "0x0000000000000000";
        // empty uncle hash: keccak256(RLP([]))
        result["sha3Uncles"] = "0x1dcc4de8dec75d7aab85b567b6ccd41ad312451b948a7413f0a142fd40d49347";
        result["difficulty"] = "0x0";
        result["mixHash"] = crypto::HashType().hexPrefixed();
        if (blockNumber == 0)
        {
            result["miner"] = "0x0000000000000000000000000000000000000000";
        }
        else if (std::cmp_greater(header.sealerList().size(), header.sealer()))
        {
            auto pk = header.sealerList()[header.sealer()];
            auto hash = crypto::keccak256Hash(bcos::ref(pk));
            Address address = right160(hash);
            result["miner"] = "0x" + checksummedHexAddress(address.hex());
        }
    }

    result["logsBloom"] = toPaddingHexStringWithPrefix(BloomBytesSize, logsBloom);
    result["transactionsRoot"] = header.txsRoot().hexPrefixed();
    result["stateRoot"] = header.stateRoot().hexPrefixed();
    result["receiptsRoot"] = header.receiptsRoot().hexPrefixed();
    result["extraData"] = toHexStringWithPrefix(header.extraData());
    // Native FISCO-BCOS blocks never call setGasLimit, so the header field reads back as 0;
    // keep the historical fixed value for NON_ETH blocks (the Ethereum-compatible gas limit),
    // and the real header value for Eth blocks (where buildPayload always sets it).
    result["gasLimit"] = toQuantity(isEthLike ? header.gasLimit() : bcos::u256(30000000));
    result["gasUsed"] = toQuantity(static_cast<uint64_t>(header.gasUsed()));
    // BlockHeader stores the timestamp in milliseconds; the eth_* RPC emits seconds.
    result["timestamp"] = toQuantity(header.timestamp() / 1000);

    // Fork-gated Ethereum fields: only defined for the fork that introduced them. Eth blocks
    // read the values from the header; native NON_ETH blocks keep the historical fixed mock
    // values so their RPC shape is unchanged.
    auto versionAtLeast = [&](bcos::protocol::EthBlockVersion fork) {
        return static_cast<uint8_t>(ethVersion) >= static_cast<uint8_t>(fork);
    };
    if (isEth && versionAtLeast(bcos::protocol::EthBlockVersion::LONDON))
    {
        result["baseFeePerGas"] = toQuantity(header.baseFee().value_or(bcos::u256(0)));
    }
    if (isEth && versionAtLeast(bcos::protocol::EthBlockVersion::SHANGHAI))
    {
        // geth emits withdrawalsRoot unconditionally for Shanghai+ blocks. The engine
        // build path always sets it (finalizeEthBlockHeader uses the empty-trie root), so
        // the absent case only arises for non-engine producers — emit the canonical
        // empty-trie root to keep the response shape unconditional for the fork.
        result["withdrawalsRoot"] =
            header.withdrawalsRoot().value_or(bcos::ledger::mpt::emptyRootHash()).hexPrefixed();
    }
    if (isEth && versionAtLeast(bcos::protocol::EthBlockVersion::CANCUN))
    {
        if (auto blobGasUsed = header.blobGasUsed())
        {
            result["blobGasUsed"] = toQuantity(*blobGasUsed);
        }
        if (auto excessBlobGas = header.excessBlobGas())
        {
            result["excessBlobGas"] = toQuantity(*excessBlobGas);
        }
        if (auto beaconRoot = header.parentBeaconBlockRoot())
        {
            result["parentBeaconBlockRoot"] = beaconRoot->hexPrefixed();
        }
    }
    if (isEth && versionAtLeast(bcos::protocol::EthBlockVersion::PRAGUE))
    {
        if (auto requestsHash = header.requestsHash())
        {
            result["requestsHash"] = requestsHash->hexPrefixed();
        }
    }
    if (isOp)
    {
        // OP blocks are always post-Shanghai/Prague-shaped; emit fork fields from the header
        // (op-node PayloadByHash / derivation read these via eth_getBlockByHash).
        result["baseFeePerGas"] = toQuantity(header.baseFee().value_or(bcos::u256(0)));
        result["withdrawalsRoot"] =
            header.withdrawalsRoot().value_or(bcos::ledger::mpt::emptyRootHash()).hexPrefixed();
        if (auto blobGasUsed = header.blobGasUsed())
        {
            result["blobGasUsed"] = toQuantity(*blobGasUsed);
        }
        if (auto excessBlobGas = header.excessBlobGas())
        {
            result["excessBlobGas"] = toQuantity(*excessBlobGas);
        }
        if (auto beaconRoot = header.parentBeaconBlockRoot())
        {
            result["parentBeaconBlockRoot"] = beaconRoot->hexPrefixed();
        }
        if (auto requestsHash = header.requestsHash())
        {
            result["requestsHash"] = requestsHash->hexPrefixed();
        }
    }
    else if (!isEth)
    {
        // Native FISCO-BCOS blocks keep their pre-existing Ethereum-compatible mock shape.
        result["baseFeePerGas"] = "0x0";
        // empty withdrawals trie root hash
        result["withdrawalsRoot"] = crypto::HashType().hexPrefixed();
        result["blobGasUsed"] = "0x0";
        result["excessBlobGas"] = "0x0";
        result["parentBeaconBlockRoot"] = crypto::HashType().hexPrefixed();
    }
    return blockHash;
}
}  // namespace

void combineBlockHeaderResponse(Json::Value& result, const bcos::protocol::BlockHeader& header)
{
    formatHeader(result, header, header.logsBloom());
}

void combineBlockResponse(Json::Value& result, const bcos::protocol::Block& block, bool fullTxs)
{
    auto header = block.blockHeader();
    auto const ethVersion = header->ethBlockVersion();
    auto const isFisco = ethVersion == bcos::protocol::EthBlockVersion::NON_ETH &&
                         !bcos::protocol::isOpEthereumBlock(*header);
    // Native FISCO blocks store the bloom on the block rather than the header.
    auto const blockHash =
        formatHeader(result, *header, isFisco ? block.logsBloom() : header->logsBloom());
    result["totalDifficulty"] = "0x0";
    result["size"] = toQuantity(block.size());
    if (result.isMember("withdrawalsRoot"))
    {
        // The header carries only the withdrawals trie root.
        result["withdrawals"] = Json::Value(Json::arrayValue);
    }

    if (fullTxs)
    {
        auto const blockNumber = header->number();
        Json::Value txList = Json::arrayValue;
        for (auto [index, tx] : ::ranges::views::enumerate(block.transactions()))
        {
            Json::Value txJson = Json::objectValue;
            combineTxResponse(txJson, *tx, index, blockNumber, blockHash);
            txList.append(txJson);
        }
        result["transactions"] = std::move(txList);
    }
    else
    {
        Json::Value txHashesList = Json::arrayValue;
        for (auto hash : block.transactionHashes())
        {
            txHashesList.append(hash.hexPrefixed());
        }
        result["transactions"] = std::move(txHashesList);
    }
    result["uncles"] = Json::Value(Json::arrayValue);
}
}  // namespace bcos::rpc
