#include "ReceiptResponse.h"
#include "Log.h"
#include "bcos-crypto/ChecksumAddress.h"
#include "bcos-rlp-protocol/Web3Transaction.h"
#include "bcos-utilities/Common.h"
#include "bcos-utilities/DataConvertUtility.h"
#include <bcos-crypto/hash/Keccak256.h>
#include <bcos-rpc/web3jsonrpc/utils/FeeHistory.h>
#include <bcos-rpc/web3jsonrpc/utils/util.h>
#include <cstdint>

// The EIP-55 helpers live in utils/util.h (checksummedHexAddress /
// checksummedHexAddressFromHex) — one home for the idiom across the response producers.
// The shared helper deliberately does NOT run bcos::toAddress as a validator: tx.to() is
// transaction input and may be a FISCO-native form (BFS path, raw bytes), which must
// degrade to an unchecked string, not fail the whole eth_getTransactionReceipt call.

void bcos::rpc::combineReceiptResponse(Json::Value& result, protocol::TransactionReceipt& receipt,
    const bcos::protocol::Transaction& tx, const crypto::HashType& blockHash,
    bool recoverEthCreateAddress, std::optional<u256> const& ethBlockBaseFee)
{
    if (!result.isObject())
    {
        return;
    }
    uint8_t status = (receipt.status() == 0 ? 1 : 0);
    result["status"] = toQuantity(status);
    auto txHashHex = tx.hash().hexPrefixed();
    result["transactionHash"] = txHashHex;
    auto cumulativeGasUsed = safeCastToU256(receipt.cumulativeGasUsed());
    size_t logIndex = receipt.logIndex();
    auto transactionIndex = toQuantity(receipt.transactionIndex());
    result["transactionIndex"] = transactionIndex;
    auto blockHashHex = blockHash.hexPrefixed();
    result["blockHash"] = blockHashHex;
    auto blockNumber = receipt.blockNumber();
    result["blockNumber"] = toQuantity(blockNumber);
    auto const sender = tx.sender();
    result["from"] = "0x" + checksummedHexAddress(bcos::toHex(sender));
    if (tx.to().empty())
    {
        result["to"] = Json::nullValue;
    }
    else
    {
        result["to"] = "0x" + checksummedHexAddressFromHex(tx.to());
    }
    result["cumulativeGasUsed"] = toQuantity(cumulativeGasUsed);
    auto const storedGasPrice = receipt.effectiveGasPrice();
    if (!storedGasPrice.empty())
    {
        result["effectiveGasPrice"] = std::string(storedGasPrice);
    }
    else if (ethBlockBaseFee && tx.type() == bcos::protocol::TransactionType::Web3Transaction)
    {
        // This is the execution gas charge per unit. Blob gas has its own price and charge.
        result["effectiveGasPrice"] =
            toQuantity(u256{*ethBlockBaseFee + effectivePriorityFee(tx, *ethBlockBaseFee)});
    }
    else
    {
        result["effectiveGasPrice"] = "0x0";
    }
    result["gasUsed"] = toQuantity(receipt.gasUsed());
    if (receipt.contractAddress().empty())
    {
        result["contractAddress"] = Json::nullValue;
        if (recoverEthCreateAddress && tx.to().empty() && sender.size() == 20 &&
            tx.type() == bcos::protocol::TransactionType::Web3Transaction)
        {
            // Pre-upgrade Eth receipts omit this RPC field. Both successful and failed
            // top-level creations have a deterministic address from the signed nonce.
            if (auto nonce = bcos::safeFromQuantity(tx.nonce()))
            {
                const auto address = bcos::newLegacyEVMAddressString(
                    bcos::bytesConstRef(
                        reinterpret_cast<const bcos::byte*>(sender.data()), sender.size()),
                    bcos::u256(*nonce));
                result["contractAddress"] = "0x" + checksummedHexAddress(address);
            }
        }
    }
    else
    {
        result["contractAddress"] = "0x" + checksummedHexAddressFromHex(receipt.contractAddress());
    }
    result["logs"] = Json::arrayValue;
    auto* mutableReceipt = std::addressof(receipt);
    auto receiptLog = mutableReceipt->takeLogEntries();
    for (size_t i = 0; i < receiptLog.size(); i++)
    {
        Json::Value log;
        // LogEntry::address() is lane-dependent (raw bytes on the OP lane, ASCII hex text
        // on the FISCO/eth-mode lane) — normalize before checksumming, or one of the two
        // lanes emits hex-of-ASCII and ethers rejects the whole receipt.
        log["address"] = "0x" + checksummedHexAddress(logEntryAddressHex(receiptLog[i]));
        log["topics"] = Json::arrayValue;
        for (const auto& topic : receiptLog[i].topics())
        {
            log["topics"].append(topic.hexPrefixed());
        }
        log["data"] = toHexStringWithPrefix(receiptLog[i].data());
        log["logIndex"] = toQuantity(logIndex + i);
        log["blockNumber"] = toQuantity(blockNumber);
        log["blockHash"] = blockHashHex;
        log["transactionIndex"] = transactionIndex;
        log["transactionHash"] = txHashHex;
        log["removed"] = false;
        result["logs"].append(std::move(log));
    }
    result["logsBloom"] = toHexStringWithPrefix(receipt.logsBloom());
    // EIP-2718 tx type: for a Web3 tx the authoritative kind is the `web3TypedTxKind` tars slot,
    // populated by Web3Transaction::takeToTarsTransaction for EVERY Web3 kind (Legacy=0,
    // EIP-2930=1, EIP-1559=2, EIP-4844=3, Deposit=0x7e). Byte-sniffing extraTransactionBytes was
    // wrong for typed non-deposit txs: the write side stores encodeForSign() there (RLP WITHOUT
    // the type byte, first byte is a 0xC0+ list header), so the old `< BYTES_HEAD_BASE` sniff
    // collapsed EIP-2930/1559/4844 receipts into Legacy 0x0 — while eth_getTransactionByHash
    // correctly reported 0x01/0x02/0x03. For non-Web3 (BCOS) txs web3TypedTxKind() is 0 == Legacy,
    // matching the old empty-extraTransactionBytes path.
    auto type = TransactionType::Legacy;
    if (tx.type() == bcos::protocol::TransactionType::Web3Transaction)
    {
        // web3TypedTxKind is a display-grade mirror byte — value-domain check rather than a bare
        // static_cast so a forged/unknown kind renders as Legacy instead of a garbage number.
        type = magic_enum::enum_cast<TransactionType>(tx.web3TypedTxKind()).value_or(type);
    }
    result["type"] = toQuantity(static_cast<uint64_t>(type));
    // OP extension fields (aligned with op-geth MarshalReceipt). Empty opStackMeta → no output
    // (never zero/default values); each field is null-checked independently and never throws (D7).
    if (auto meta = receipt.opStackMeta())
    {
        if (meta->l1_gas_price)
            result["l1GasPrice"] = toQuantity(*meta->l1_gas_price);
        if (meta->l1_gas_used)
            result["l1GasUsed"] = toQuantity(*meta->l1_gas_used);
        if (meta->l1_fee)
            result["l1Fee"] = toQuantity(*meta->l1_fee);
        if (meta->l1_blob_base_fee)
            result["l1BlobBaseFee"] = toQuantity(*meta->l1_blob_base_fee);
        if (meta->l1_base_fee_scalar)
            result["l1BaseFeeScalar"] = toQuantity(*meta->l1_base_fee_scalar);
        if (meta->l1_blob_base_fee_scalar)
            result["l1BlobBaseFeeScalar"] = toQuantity(*meta->l1_blob_base_fee_scalar);
        if (meta->operator_fee_scalar)
            result["operatorFeeScalar"] = toQuantity(*meta->operator_fee_scalar);
        if (meta->operator_fee_constant)
            result["operatorFeeConstant"] = toQuantity(*meta->operator_fee_constant);
        if (meta->da_footprint_gas_scalar)
            result["daFootprintGasScalar"] = toQuantity(*meta->da_footprint_gas_scalar);
        if (meta->da_footprint)
            result["blobGasUsed"] = toQuantity(*meta->da_footprint);  // Jovian reuses da_footprint
        if (meta->deposit_nonce)
            result["depositNonce"] = toQuantity(*meta->deposit_nonce);
        if (meta->deposit_receipt_version)
            result["depositReceiptVersion"] = toQuantity(*meta->deposit_receipt_version);
        if (meta->operator_fee)
            result["operatorFee"] = toQuantity(*meta->operator_fee);  // FISCO extension
    }
}
