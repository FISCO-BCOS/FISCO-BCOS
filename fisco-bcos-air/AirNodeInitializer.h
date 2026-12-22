/**
 *  Copyright (C) 2021 FISCO BCOS.
 *  SPDX-License-Identifier: Apache-2.0
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 * @brief Initializer for all the modules
 * @file LocalInitializer.h
 * @author: yujiechen
 * @date 2021-10-28
 */

#pragma once
#include "libinitializer/BlockImportSummary.h"
#include "libinitializer/CommandHelper.h"
#include "libinitializer/EthereumSyncInitializer.h"
#include "libinitializer/Initializer.h"
#include "libinitializer/OpStackSyncInitializer.h"
#include <bcos-framework/gateway/GatewayInterface.h>
#include <bcos-framework/rpc/RPCInterface.h>
#include <bcos-rpc/tarsRPC/RPCServer.h>
#include <utility>

namespace bcos::rpc
{
class NodeService;
}  // namespace bcos::rpc

namespace bcos::node
{
class AirNodeInitializer
{
public:
    AirNodeInitializer() = default;
    AirNodeInitializer(const AirNodeInitializer&) = delete;
    AirNodeInitializer(AirNodeInitializer&&) = delete;
    AirNodeInitializer& operator=(const AirNodeInitializer&) = delete;
    AirNodeInitializer& operator=(AirNodeInitializer&&) = delete;
    virtual ~AirNodeInitializer() { stop(); }

    virtual void init(std::string const& _configFilePath, std::string const& _genesisFile);
    virtual void init(bcos::initializer::Params const& _params);
    // Validate the command-line --bootnodes mirror against the loaded NodeConfig (config file
    // is the source of truth): it must agree with [ethereum].bootnodes_file. Throws on
    // conflict.
    virtual void validateEthereumELParams(
        bcos::initializer::Params const& _params, bcos::tool::NodeConfig const& _nodeConfig);
    virtual void start();
    virtual void stop();
    /// Offline RLP block import (`--import-blocks`, the hive simulator contract).
    /// Must be called AFTER init(Params) (full node init) and INSTEAD of start():
    /// imports the blocks through the EL-mode verifier lane, then returns — the
    /// caller exits 0 and the entrypoint starts the node normally, or exits 1
    /// when nothing could be imported on a fresh ledger (imported == 0,
    /// skipped > 0, head never advanced past genesis). Throws on hard
    /// errors (bad path, malformed RLP framing, executor.version != 2); per-block
    /// failures are logged and skipped. executor.version=2 (the L1 EL lane) only.
    virtual bcos::initializer::BlockImportSummary importEthereumBlocks(std::string const& _path);
    virtual bcos::initializer::Initializer::Ptr nodeInitializer() { return m_nodeInitializer; }

protected:
    virtual void initAirNode(std::string const& _configFilePath, std::string const& _genesisFile,
        bcos::gateway::GatewayInterface::Ptr _gateway)
    {
        m_nodeInitializer = std::make_shared<bcos::initializer::Initializer>();
        m_nodeInitializer->initAirNode(
            _configFilePath, _genesisFile, std::move(_gateway), m_logInitializer->logPath());
    }

private:
    void initCore(std::string const& _configFilePath, std::string const& _genesisFile,
        bcos::initializer::Params const* _params);

    BoostLogInitializer::Ptr m_logInitializer;
    bcos::initializer::Initializer::Ptr m_nodeInitializer;

    bcos::gateway::GatewayInterface::Ptr m_gateway;
    bcos::rpc::RPCInterface::Ptr m_rpc;

    std::optional<rpc::RPCApplication> m_tarsApplication;
    std::optional<std::string> m_tarsConfig;
    std::optional<std::thread> m_tarsThread;

    // Ethereum L1 EL-mode self-sync driver (only set in EL mode: executor.version=2
    // under the Engine driver).
    std::shared_ptr<bcos::initializer::EthereumSyncInitializer> m_ethereumSync;
    // The NodeService built in initCore, kept weak so the EL wiring in
    // init(params) — which runs AFTER that — can still hang the tx-gossip announce hook
    // on it. The RPC (m_rpc) owns the strong reference.
    std::weak_ptr<bcos::rpc::NodeService> m_nodeService;
    // OP-Stack devp2p follow driver (only set under [debug] follow_devp2p=true).
    std::shared_ptr<bcos::initializer::OpStackSyncInitializer> m_opStackSync;
};
}  // namespace bcos::node
