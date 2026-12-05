#!/usr/bin/env python3
# Copyright (c) FISCO-BCOS, Apache-2.0
#
# RPC integration test for the pure-Ethereum executor (executor_version=2).
#
# It cross-checks its parameters against an EEST (execution-spec-tests) fixture
# so the case is provably a real Ethereum test vector rather than invented:
#   * fixtures/state_tests/.../*.json embed a `transaction.secretKey` (the
#     sender's private key) plus `to`/`value`/`gasLimit`, and a `pre` balance
#     for the sender — exactly what a live node needs to run the tx.
#   * The genesis [alloc] pre-funds that sender (see ci_check_eth_executor.sh).
#   * Here we re-sign a fresh legacy value-transfer with the fixture secretKey
#     (chainId = the node's web3_chain_id), submit it via eth_sendRawTransaction,
#     wait for a receipt and assert the transfer landed.
#
# The tx values are passed via CLI (defaults = the fixture case). When the fixture
# is present (CI downloads it), load_fixture_params() verifies/uses the fixture's
# secretKey/to/sender; pass --require-fixture (as CI does) to fail loudly when the
# fixture is absent instead of silently falling back to the defaults.
import argparse
import json
import os
import sys
import time

import eth_utils
import requests
from eth_account import Account

DEFAULT_FIXTURE_REL = "state_tests/for_berlin/berlin/eip2930_access_list/acl/transaction_intrinsic_gas_cost.json"


def load_fixture_params(fixture_dir, secret, to, sender, require_fixture=False):
    """Cross-check the CLI params against the EEST fixture (proves reuse).

    When the fixture is absent and require_fixture is set, fail loudly: the
    "reuse an EEST fixture" claim is only load-bearing if a missing fixture is
    a test failure, not a silent fall back to the (identical) defaults.
    """
    path = os.path.join(fixture_dir, DEFAULT_FIXTURE_REL)
    if not os.path.exists(path):
        if require_fixture:
            raise RuntimeError(f"EEST fixture not found: {path} (--require-fixture set)")
        return secret, to, sender  # fixtures absent (local run) -> use defaults
    with open(path) as fh:
        data = json.load(fh)
    for key, test in data.items():
        tx = test.get("transaction", {})
        if not tx:
            continue
        fx_secret = tx.get("secretKey")
        fx_to = tx.get("to")
        fx_sender = tx.get("sender")
        if not fx_secret or not fx_to:
            continue
        if secret and fx_secret.lower() != secret.lower():
            continue
        print(f"[eth-executor] fixture reuse: {key[:60]}...")
        return fx_secret, fx_to, fx_sender
    raise RuntimeError("EEST fixture found but no matching transaction entry")


def rpc_call(url, method, params, timeout=15, *, expected_error=None):
    resp = requests.post(url, json={"jsonrpc": "2.0", "id": 1, "method": method, "params": params},
                         timeout=timeout)
    resp.raise_for_status()
    body = resp.json()
    if expected_error is not None:
        error = body.get("error", {})
        assert (error.get("code"), error.get("message")) == expected_error, (
            f"{method} expected {expected_error}, got {body}")
        return None
    if "error" in body:
        raise RuntimeError(f"{method} error: {body['error']}")
    return body.get("result")


def mine_transfer(url, tx, secret):
    raw_tx = Account.sign_transaction(tx, secret).raw_transaction.hex()
    tx_hash = rpc_call(url, "eth_sendRawTransaction", [raw_tx])
    for _ in range(90):
        time.sleep(1)
        receipt = rpc_call(url, "eth_getTransactionReceipt", [tx_hash])
        if receipt:
            assert receipt["status"] == "0x1", f"transaction failed: {receipt}"
            return receipt
    raise RuntimeError(f"receipt for {tx_hash} not found after 90s")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--rpc", default="http://127.0.0.1:8545")
    ap.add_argument("--fixture-dir", default="fixtures")
    ap.add_argument("--require-fixture", action="store_true",
                    help="fail if the EEST fixture is missing (CI: the fixtures step runs first)")
    ap.add_argument("--secret", default="0x1ad604b3d94e06ec50b27732ec677f3d857c4d588f082f0016317697dd3a2d92")
    ap.add_argument("--to", default="0x35904c2cd4457856fb508b8cd8d4ed43e5d2d3ba")
    ap.add_argument("--sender", default="0xf6c3a9edc1afa0ad5b720e4d42e1437c43d3b3ff")
    args = ap.parse_args()

    secret, to, sender = load_fixture_params(
        args.fixture_dir, args.secret, args.to, args.sender, args.require_fixture)

    derived = Account.from_key(secret).address
    assert derived.lower() == sender.lower(), f"sender mismatch: derived={derived} cfg={sender}"

    chain_id = int(rpc_call(args.rpc, "eth_chainId", []), 16)
    nonce = int(rpc_call(args.rpc, "eth_getTransactionCount", [sender, "latest"]), 16)
    balance = int(rpc_call(args.rpc, "eth_getBalance", [sender, "latest"]), 16)
    print(f"[eth-executor] chainId={chain_id} senderNonce={nonce} senderBalanceWei={balance}")
    if balance == 0:
        raise RuntimeError("sender balance is 0 — genesis alloc was not applied")

    # Simple legacy value transfer: 1 wei to the fixture recipient. The block's base fee
    # follows the EIP-1559 rule from the genesis header's 1 gwei; a price below it is never
    # sealed, so pay 2 gwei.
    gas_price = 2 * 10**9
    tx = {
        "chainId": chain_id,
        "nonce": nonce,
        "gasPrice": gas_price,
        "gas": 21000,
        "to": eth_utils.to_checksum_address(to),
        "value": 1,
        "data": b"",
    }
    receipt = mine_transfer(args.rpc, tx, secret)
    status = receipt.get("status")
    print(f"[eth-executor] receipt status={status} block={receipt.get('blockNumber')} "
          f"gasUsed={receipt.get('gasUsed')}")

    # Sender must have been debited (value + intrinsic gas).
    bal_after = int(rpc_call(args.rpc, "eth_getBalance", [sender, "latest"]), 16)
    assert bal_after == balance - 21000 * gas_price - 1, (
        f"sender balance not debited correctly: before={balance} after={bal_after}")
    print(f"[eth-executor] sender debited correctly: {balance} -> {bal_after}")

    # Recipient must have been credited with the value (the `to` hex-decoding
    # fix in BCOS2Evmone.cpp: before it, the recipient's balance stayed 0).
    recip_after = int(rpc_call(args.rpc, "eth_getBalance", [to, "latest"]), 16)
    print(f"[eth-executor] recipient balance wei: {recip_after}")
    assert recip_after >= 1, f"recipient was not credited (balance={recip_after})"

    # eth_call / eth_estimateGas coverage (regression for the dry-run validation
    # fix in EthereumExecutor.h): the standard MetaMask / ethers.js call shape —
    # no gas, no nonce, no gasPrice — from a sender whose nonce is no longer 0
    # (it is 1 after the transfer above) must NOT be rejected with
    # INTRINSIC_GAS_TOO_LOW / NONCE_TOO_LOW. Before the fix both calls errored.
    call_req = {
        "from": sender,
        "to": eth_utils.to_checksum_address(to),
        "value": hex(1),
        "data": "0x",
    }
    call_out = rpc_call(args.rpc, "eth_call", [call_req, "latest"])
    print(f"[eth-executor] eth_call result: {call_out}")
    assert call_out == "0x", f"eth_call without gas/nonce/gasPrice failed: {call_out}"

    est_gas = rpc_call(args.rpc, "eth_estimateGas", [call_req, "latest"])
    print(f"[eth-executor] eth_estimateGas: {est_gas}")
    assert int(est_gas, 16) >= 21000, f"eth_estimateGas too low: {est_gas}"

    # Commit a second block to ensure the pool has pruned the first nonce reservation.
    next_receipt = mine_transfer(args.rpc, {**tx, "nonce": nonce + 1}, secret)
    assert int(next_receipt["blockNumber"], 16) > int(receipt["blockNumber"], 16)

    # A distinct signed transaction with the used nonce must fail at admission.
    # A changed value gives it a different hash from the committed transaction.
    used_nonce_tx = Account.sign_transaction({**tx, "value": 2}, secret)
    rpc_call(args.rpc, "eth_sendRawTransaction", [used_nonce_tx.raw_transaction.hex()],
             expected_error=(-32000, "NonceCheckFail"))

    final_receipt = mine_transfer(args.rpc, {**tx, "nonce": nonce + 2}, secret)
    assert int(final_receipt["blockNumber"], 16) > int(next_receipt["blockNumber"], 16)

    print("[eth-executor] PASS: simple Ethereum value-transfer executed via RPC on "
          "executor_version=2")


if __name__ == "__main__":
    try:
        main()
    except Exception as exc:
        print(f"[eth-executor] FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
