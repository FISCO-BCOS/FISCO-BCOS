
### v3.18.0

**bcos-rpc/bcos-gateway/bcos-framework 破坏性变更**：

* `RpcFactory::buildRpc` 和两个 `GatewayFactory::buildGateway` 重载删除 `LeaderEntryPointInterface::Ptr` 参数，`RpcFactory::buildGroupManager` 同步删除该参数；下游调用方及派生类需移除对应实参或形参，`RpcFactory::buildGroupManager` 固定返回 `TarsGroupManager`（AIR 本地 RPC 仍使用 `AirGroupManager`），Pro Gateway 固定使用 `ProGatewayNodeManager`
* 公共头目录 `bcos-framework/election/` 自 bcos-framework 安装内容中移除，不再随安装包分发，仅在源码树中归档于 `legacy/bcos-framework/election/`；源码树内如仍需引用归档接口，可改为 `<legacy/bcos-framework/election/...>`，基于 etcd leader election 的 RPC/Gateway 故障转移不再可用
* 公共头 `bcos-framework/storage/Entry.h` 的 `storage::encode` CPO 与 `Encodable` 概念改为要求值类型提供返回 `void` 的成员函数 `encode(Sink)`（接收 `bytesConstRef` sink），不再通过 `tag_invoke(encode_t, ...)` 定制；自定义 typed entry 值类型的下游需将原 `tag_invoke` 函数体改为同名成员函数
* `bcos-gateway` 的 `bcos::gateway::filter` CPO 改为调用过滤对象的成员函数 `filter(groupID, moduleID, message)`，不再通过 `tag_invoke` 定制；`ReadOnlyFilter` 已提供该成员函数，下游自定义过滤类型需改为实现同名成员函数

**Lightnode 破坏性变更**：

* Lightnode 已废弃并归档，不再提供 `WITH_LIGHTNODE` 构建选项，不再构建或发布 `fisco-bcos-lightnode`；节点侧 Lightnode 初始化和 `light_node` 限流配置支持同步移除

**bcos-utilities 日志破坏性变更**：

* 日志管线替换为整行异步 fast path；`log.format` 自定义格式恢复支持——配置串在 initLog 时编译为整行布局、由生产者线程直接渲染（支持字面量、`%%` 转义及 `%Severity%`、`%TimeStamp(format="...")%`、`%ThreadName%`、`%ThreadID%`、`%LineID%`、`%ProcessID%`、`%Message%`，TimeStamp 支持 date_time 标志 `%Y %y %m %d %H %M %S %f %%`），不支持的语法回退内置布局并在 stderr 与日志中输出 ERROR；格式串缺少 `%Message%` 占位符时日志内容不被渲染，布局仍然生效，但同样在 stderr 与日志中输出告警；`log.flush` 默认值由 `true` 改为 `false`（改为队列排空时刷盘，持续洪泛下兜底上界为 100ms + 至多 63 行的写盘延迟，逐行刷盘可显式配置 `flush=true` 恢复）
* 持续洪泛超过 sink 槽位池（32768 行）时新日志行会被丢弃（基线 boost 异步管线以内存增长换取不丢行）；积压排空后会输出一条 `[log] dropped N log line(s)` 标记行，累计丢弃计数可通过 `admin_getLogLevel` 响应的 `droppedLines` 字段轮询告警
* 删除 stat 日志通道及以下导出符号：`FileLoggerHandler`、`StatFileLogger`、`StatFileLoggerHandler`、`c_statLogLevel`、`setStatLogLevel`，下游如有链接引用需移除；同时删除已安装公共头 `BoostLogThreadNameAttribute.h`（含 `bcos::log::thread_name`、`bcos::log::thread_name_impl`），下游如有 `#include` 引用需移除
* 已安装公共头 `BoostLogInitializer.h` 删除以下公共 API：`sink_t`/`console_sink_t` typedef、两个 `initStatLog` 重载、`initLogSink`/`initHourLogSink`/`initConsoleLogSink`、`setLogFormatter`；下游如 `#include` 该头驱动自建 sink 需迁移
* 合入 upstream release-3.18.0 的 per-module 日志级别（`BCOS_MODULE_LOG`/`setModuleLogLevel`，实现移植到整行 fast path，不经过 boost::log core）、`log.enable_block_stat` BlockStat 开关及共识路径命名事件日志；测试工具 `LogCapture` 改为注册 whole-line sink 捕获日志

**bcos-boostssl/bcos-cpp-sdk 破坏性变更**：删除 MessageFace 及工厂、WsMessage 改 move-only、回调改按值传 WsMessage、WsSession/WsService 去虚、发送路径签名改 const WsMessage&（迁移详见 PR #5464）

**bcos-crypto 破坏性变更**：`SignatureCrypto` 的 `sign` 改为返回 `bytes`，`recover` 改为返回 `KeyImpl`，公钥、私钥和哈希参数改用引用或 `bytesConstRef`；三参数 `recoverAddress` 直接返回 `bytes` 并以异常报告失败；原始字节公钥的 `verify` 对过短公钥抛出 `InvalidKey`，secp256k1、SM2、Ed25519 同时拒绝超长公钥，HSM-SM2 保留既有的最小长度兼容行为，`const Public&` 形式将 `InvalidKey` 归一化为返回 `false`；`createKeyPair` 的 `SecretPtr` 按值重载保持签名并在内部移动所有权，另新增非虚 `const Secret&` 借用重载，下游实现无需为该重载添加 override。SWIG Java/Python 绑定同步调整；下游 `SignatureCrypto` 实现及调用方需同步迁移（PR #5763）

**bcos-ledger 破坏性变更**：

* 已安装公共头 `bcos-framework/ledger/LedgerInterface.h` 将 `void asyncPrewriteBlock(StorageInterface::Ptr, ConstTransactionsPtr, Block::ConstPtr, std::function<void(std::string, Error::Ptr&&)>, bool, std::optional<Features>, std::optional<HashType>, bool)` 替换为 `task::Task<std::string> prewriteBlock(StorageInterface::Ptr, ConstTransactionsPtr, Block::ConstPtr, bool, std::optional<HashType>, bool)`，同时删除回调和未使用的 `features` 参数；下游派生实现需改为协程 override，普通预写返回 hash-to-number 行的 primary key，系统合约部署分支只写 `SYS_KEY_CURRENT_NUMBER` 并返回空字符串，错误通过协程异常传播
* 同一公共头的区块、交易/回执、系统配置、nonce、共识节点与状态查询接口由 callback 风格的 `async*` 纯虚函数迁移为原生 `task::Task` 协程；下游 `LedgerInterface` 实现和 mock 需同步更名及修改签名，调用方改用 `co_await` 获取结果，读错误通过协程异常传播。新增 `MerkleProofMapPtr`、`BatchTransactionsResult`、`TransactionReceiptResult`、`TransactionCountResult`、`NonceListResult` 等公共结果类型；其中 `TransactionReceiptResult` 仅允许真实回执与证明错误共存，回执读失败通过异常抛出
* 已安装公共头 `bcos-framework/ledger/Ledger.h` 将 CPO `bcos::ledger::prewriteBlock` 更名为 `bcos::ledger::prewriteBlockRows`，避免与 `LedgerInterface::prewriteBlock` 成员函数混淆；下游 CPO 调用点需同步更名；原 `prewriteBlock` 的自定义 `tag_invoke` 重载不会被更名后的 CPO 调用，请勿仅同步更名该重载，应移除该重载并将自定义预写行为迁移到受支持的 ledger 实现（见下一条）
* 已安装公共头 `bcos-framework/ledger/Ledger.h` 的 ledger CPO 改为直接调用 `LedgerInterface` 成员函数或内部命名实现，不再经 `tag_invoke` 分发；仅 storage 侧 `getLedgerConfig(view, ...)` 保留原 `tag_invoke` 扩展与 `ledger::tag_t`。仅调用这些 CPO 的下游代码无需修改；为其他 ledger CPO 自定义过 `tag_invoke` 重载的下游需改为 `LedgerInterface` 对应方法（或调整调用点）

**后续跟进**：`WsStreamDelegate::setVerifyCallback` fail-closed（raw 流上请求证书校验时抛错）将在独立 PR 落地

**执行模式（lane）由 genesis `[executor] version` 唯一决定**：

* `version=0/1` 为 FISCO 联盟链模式（PBFT/rPBFT 出块），`version=2` 为 Ethereum L1 执行层（由共识客户端经 Engine API 驱动），`version>=3` 为 OP Stack L2 执行层（由 op-node 经 Engine API 驱动）。一个二进制同时装入三条 lane，没有编译开关；推导函数为 `bcos-tool/bcos-tool/ChainLaneConfig.h` `laneForExecutorVersion()`，出块驱动矩阵为 `NodeConfig::blockDriver()`
* genesis 没写 `[executor] version` 的链按 `version=0` 运行（BcosBuilder 模板 `tools/BcosBuilder/src/tpl/config.genesis` 与早期 build_chain.sh 建的 AIR 链都是）。3.18.0 修复了 v0 lane 启动即崩（`SchedulerFactory`/`LedgerInitializer` 不传 IOServicePool，`Initializer::initSysContract` 解空指针）与 v0 lane 落块死锁（`Ledger::storeTransactionsAndReceipts` 把回执写入 post 到共享 IOServicePool 再同步等待，`thread_pool.io_thread_count=1` 时唯一 worker 等待自己队列里的任务；现改为 dispatch，调用方已在池内 worker 时就地执行）；**不含这两处修复的 3.18.0 构建不能用于 v0 链**，v1 链不受影响
* `[engine_rpc]`（默认 `listen_ip=127.0.0.1`、`listen_port=8551`、`jwt_secret_file=conf/engine/jwt.hex`）只在 `version=2/3` 且未启用 `[debug]` 驱动时监听；v0/v1 不开该端口，`[engine_rpc] enable` 键已删除（见下）
* `[debug] enable=true` 只允许 `version=1/2`：v0 与 OP lane 上设置该键拒绝启动；`[debug] follow_devp2p` 只允许 OP lane，且与 `[debug] enable` 互斥

**FISCO lane（`version=0/1`）gas 计费变更：`bugfix_tx_intrinsic_gas`（#5772）**：

* 此前 v0 lane 把交易的全部 gas 预算原样交给 EVM，只有带金额的顶层转账收 21000；v1 lane 只对顶层 CALL 收 21000；两条 lane 的代码存储费都是 20 gas/字节。结果是合约部署比转账便宜（实测一笔部署 7589 gas），calldata 不计费
* 开关开启后，交易在顶层帧执行前先扣以太坊 intrinsic gas（`bcos-framework/protocol/TxGasModel.h` `compute_tx_upfront_cost()`）：基础 21000、创建 32000、calldata 零字节 4/非零字节 16、Shanghai 起 init code 每 32 字节 2、v1 lane 的 access list 每地址 2400/每 key 1900；Prague 起取它与 EIP-7623 下限（21000 + 10 × token）的较大值。代码存储费改为 200 gas/字节。v1 lane 原有的 21000 与 Prague calldata 扣费并入其中，不重复收
* gas 预算低于 intrinsic gas 的交易不执行 EVM，回执状态为 `OutOfGas`，`gasUsed` 等于预算
* v0 lane 上代码存储费付不起或代码超出 `maxEvmCodeSize` 的创建帧烧掉该帧的全部 gas，此前只收实际消耗；存储费付不起的结果与 v1 lane 一致，v1 lane 没有代码大小上限。嵌套创建只烧转发给子帧的 gas，父帧拿到地址 0 继续执行
* v1 lane 上 Web3 交易在 `bugfix_gas_payment_balance_precheck` 开启且 gas price 大于 0 时，余额不足以预扣 gas 的罚金由固定 21000 gas 改为该交易的 `compute_tx_upfront_cost()`，不超过其 gas 预算
* 同一开关下，DAG 路径退回（SEND_BACK）的交易由调度器从 seq 0 重新派发（`DmcExecutor::handleCreateMessage`）。此前这类交易的顶层帧以 seq 1 进入执行器，而执行器按 seq 0 识别顶层帧，结果是不收 intrinsic gas、不收顶层转账的 21000、不做 EIP-2929 预热；带 DAG 标记的部署交易其合约地址也由 seq 1 推导，开关开启后改为 seq 0，与不带 DAG 标记的部署一致
* 该开关登记在 3.18.0 的升级列表中：`compatibility_version` 升到 3.18.0 即生效，3.18.0 新链的 genesis 自带。它改变 `gasUsed`、回执根和账户余额，属于硬分叉；以太坊 lane（`version>=2`）不受影响

**FISCO lane（`version=0`）Prague 下 CALL 改写调用方合约代码**：

* evmone 0.21 从 Prague 起对每条 CALL/CALLCODE/DELEGATECALL/STATICCALL 探测目标是否为 EIP-7702 委托：用未初始化的 23 字节栈缓冲区调用宿主 `copy_code`（evmone `lib/evmone/delegation.cpp` `get_delegate_address()`）。`bugfix_evm_create2_delegatecall_staticcall_codecopy` 未开启时，宿主 `copyCode`（`bcos-executor/src/vm/EVMHostInterface.cpp`）走旧逻辑，把该缓冲区写成调用方合约的代码：合约第一次调用之后即不可用，缓冲区内容未定义，各节点写入不同内容时状态根分叉。genesis 为 3.0.x–3.2.3（`compatibility_version` 未升过 3.2.4）或 3.3–3.5（未升过 3.6）、又开启了 `feature_evm_prague` 的链受影响
* 修复后 EVM 版本为 Prague 或更高时，`copyCode` 一律只读目标代码，EXTCODECOPY 在该开关未开启时同样改为只读；Prague 之前的版本仍走旧逻辑，旧区块重放结果不变。`feature_evm_prague` 与 evmone 0.21 均自 3.18.0 引入，正式版本中不存在受影响的链；用 3.18.0 预发布构建在上述链上开启过 Prague 的测试链需要重建
* `feature_evm_prague` 的治理依赖增加 `bugfix_evm_create2_delegatecall_staticcall_codecopy`（`Features::getFeatureDependencies()`）：该开关修复 v0 lane 的 CREATE2、STATICCALL 与 DELEGATECALL 语义，未开启它的链须先开启它，才能开启 Prague。3.18.0 新链的 genesis 自带该开关。运维工具 `bcos-ops` 的 feature 启用顺序改为直接读取同一张依赖表

**配置项变更：`enable_single_node_consensus` 由 `[debug]` 段替代**：

* config.ini `[consensus] enable_single_node_consensus=true` 改写为 `[debug] enable=true`；原 `[consensus]` 下的 `block_interval`、`produce_empty_blocks`、`fee_recipient`、`prev_randao`、`fixed_timestamp` 搬到 `[debug]`，只在 `[debug] enable=true` 时读取（`[debug] enable` 未开时这些键按死键告警）

**配置项变更：死键只告警不拒启**（`NodeConfig.cpp` `c_deadConfigKeys` 等表，用例 `NodeConfigDeadKeysTest`）。下列键已无效，节点启动时对每个键输出一条 `WARNING this key has no effect` 并给出替代写法，不拒绝启动；建议升级时从配置中删除：

| 文件 | 死键 | 替代写法 |
|---|---|---|
| config.ini | `[web3_rpc] http_body_size_limit` | `[web3_rpc] request_body_size_limit` |
| config.ini | `[executor] baseline_scheduler` | 无 |
| config.ini | `[storage] pd_ssl_*`（`pd_ssl_ca_path`/`pd_ssl_cert_path`/`pd_ssl_key_path`） | 无 |
| config.ini | `[redis]` 整段 | 无 |
| config.ini | `[flow_control] enable_distributed_ratelimit`、`enable_distributed_ratelimit_cache`、`distributed_ratelimit_cache_percent` | 无 |
| config.ini | `[security] hsm_public_key_file_path` | 无 |
| config.ini | `[experimental] check_parallel_conflict` | 无 |
| config.ini | `[consensus] enable_single_node_consensus` | `[debug] enable` |
| config.ini | `[consensus] block_interval`/`produce_empty_blocks`/`fee_recipient`/`prev_randao`/`fixed_timestamp` | `[debug]` 同名键 |
| config.ini | `[op_engine_rpc]` 整段 | `[engine_rpc]`（`enable_debug_api`、`enable_miner_api`、`listen_ip/port`、`jwt_secret_file` 等同名搬过去；`enable` 与 `unsafe_allow_v1_executor` 删除） |
| config.ini | `[engine_rpc] enable` | 无：出块驱动为 Engine（v2/v3 且无 `[debug]` 驱动）时监听自动开启 |
| config.ini | `[ethereum] mode` | genesis `[executor] version`（lane 由它决定）；原 `mode=opstack-el` 的节点改为 config.ini `[debug] follow_devp2p=true`，只删键会落到 Engine 驱动等 op-node |
| config.ini | `[chain]` 整段 | config.genesis `[chain]`（compatibility_version 3.1 起由 genesis 携带） |
| config.ini | `[web3]` 整段 | config.genesis `[web3]`（v0/v1）/ `[chain] chain_id`（v2/v3） |
| config.genesis | `[consensus] consensus_timeout` | config.ini `[consensus] checkpoint_timeout` |
| config.genesis（v0/v1） | `[executor] evm_revision`、`evm_revision_forks` | 无：v0/v1 跟随 `[version]` 与 `[features]` |
| config.genesis（v2/v3） | `[ethereum] mode`、`[executor] evm_revision`/`evm_revision_forks`、`[op_fork_schedule]`、`[web3]`、`[version]`、`[features]` | `[fork_timestamps]`（v2）/ `[op_fork_timestamps]`（v3）；chain_id 写 `[chain] chain_id`；v2/v3 运行在固定兼容版本上，不读 `[version]`/`[features]` |

**build_chain.sh / BcosBuilder 默认兼容版本**：不带 `-v` 建链现在写 `compatibility_version=3.18.0`（此前为 `v3.16.0`，导致新链不激活 3.17.0 与 3.18.0 注册的 bugfix flag）；BcosBuilder 配置缺省 `compatibility_version` 时由 `3.1.0` 改为 `3.18.0`；两处与 `docs/README_EN.md` 的版本行一并纳入 `tools/version_sync.sh --check`

**修复**

* 修复 Web3 交易 nonce 准入对没有余额记录的账户的判断（`Ledger::getStorageState` 不再因账户缺少 balance 行而按账户不存在返回）

**升级描述**

* v1 EVM 链（build_chain.sh 建的 AIR 链默认）：直接替换二进制，不需要改配置；genesis 字节不变（`NodeConfigV1GenesisPinGoldenTest` 钉住 3.0.0/3.1.0/3.6.0/3.17.0/3.18.0 × pbft/rpbft 的黄金值）
* v0 EVM 链（genesis 无 `[executor] version`，含 BcosBuilder 建的 Pro 链）：同样直接替换二进制，但必须使用含 v0 lane IOServicePool 修复的构建
* **WASM 链（genesis `[executor] is_wasm=true`）不能按上述方式升级**：3.18.0 已移除 WASM 执行器，`NodeConfig::loadExecutorConfig()` 读到 `executor.is_wasm=true` 即拒绝启动（`executor.is_wasm=true is not supported: WASM support was removed in FISCO-BCOS 3.18`），没有把 WASM 链迁到 EVM 的路径；这类链请留在 3.17.x
* **把 `compatibility_version` 升到 3.18.0 之前先核对 gas 上限**：`bugfix_tx_intrinsic_gas` 生效后，交易在顶层帧运行前先付 intrinsic gas（基础 21000；部署再加 32000；calldata 零字节 4、非零字节 16；Shanghai 起部署再加 init code 每 32 字节 2；v1 lane 的 access list 每地址 2400、每 storage key 1900，v0 lane 不收；Prague 起取它与 21000 + 10 × calldata token 的较大值），部署的代码存储费由 20 改为 200 gas/字节（24KB 合约的存储费约 490 万，比旧规则多约 442 万）。相对旧规则的增量因 lane 而异。v0 lane：调用和部署多付上述 intrinsic gas；带 value 的顶层转账原本已付 21000，不重复收。v1 lane，Prague 之前：调用和转账原本已付 21000，只多 calldata 与 access list 费用，部署多付全部 intrinsic gas。v1 lane，Prague 起：原本已预扣 21000（仅调用）与 calldata 下限，部署与 access list 的增量会被下限吸收一部分，以上面的较大值为准。gas 预算低于新费用的交易会以 `OutOfGas` 失败：v0 lane 的预算是链的 `tx_gas_limit`（交易自带的 gasLimit 不参与）；v1 lane 在 `bugfix_gas_payment_balance_precheck` 开启且交易带 gasLimit 时取它与 `tx_gas_limit` 的较小值，否则同样是 `tx_gas_limit`。`eth_call`/`eth_estimateGas` 走同一条路径，估算值包含 intrinsic gas。只替换二进制、不升 `compatibility_version` 的链共识行为不变；可见差异只有一处：`feature_evm_*` 下一块才生效的那个高度上，`eth_call`/`eth_estimateGas` 的 schedule 与 EVM revision 按下一块取
* 上表中的死键不改也能启动，只多几行 WARNING；`enable_single_node_consensus` 的单节点开发链若要继续自出块，须改写为 `[debug] enable=true`

---

### v3.16.2

(2025-10)

**修复**

* 修复 CallRequest 解码错误（改进 `decodeCallRequest` 的健壮性，不抛异常地忽略非法十六进制输入）

**修改/工程**

* 版本号/默认兼容版本提升至 3.16.2；同步配置模板、协议版本常量等

**升级描述**

* 升级节点可执行程序（3.14.0+ 建议直接替换二进制）；如使用配置模板，更新兼容版本为 3.16.2

---

### v3.16.1

(2025-09-29)

**新增/修改**

* 回执新增字段；更新 `sealTxs` 接口
* `blockHeader()` const 返回类型调整为 `AnyBlockHeader`；`blockHeaderConst` 重命名为 `blockHeader`
* 废弃“按索引取区块”相关接口；移除区块对象上已废弃的 `receipt()`、`metaData()`、`transactions()` 等访问器
* 更新 `archive-reader`

**性能/稳定性**

* 优化正则性能，引入 `throwWithTrace`
* P2P 写入路径改为将异步任务投递到 TBB 任务组；拆分 `fastSendMessage`
* 拆分/补充多处单元测试；修复缺失交易检查

**升级描述**

* 直接替换可执行程序可获得上述修复/改进；如依赖废弃接口，请按新接口进行代码迁移

---

### v3.16.0

(2025-09-03)

**Web3/RPC**

* 支持 WebSocket 协议与 CORS；增强区块响应（含 receipts、logs bloom 计算）
* 兼容旧交易编码（无 chainId）；`estimateGas()` 增强；新增同步交易行为配置

**交易池（txpool）**

* 重构为 “sealed/unseal” 队列；移除未使用接口与冗余逻辑，统一/精简命名
* 移除旧 `asyncSendBroadcastMessage`；合并 `submitTransactionWithHook` 至 `submitTransaction`
* 修复 pending nonce、过滤等问题；补充交易验证器

**执行/调度与性能**

* 引入 `AnyHolder` 优化 `BlockImpl`；修复 `delegatecall` value；改进 `writeOne` 实现；多处异常捕获与容错

**工程/CI**

* 更新 vcpkg 基线与 CI；HTTP Server、tars-protocol client 实现迁移；广播序列修复；回调 Sealer 等待时间策略

**升级描述**

* 二进制可直接替换；如对 txpool/RPC 的废弃接口有依赖，需要按新版接口适配

---

### v3.15.5

(2025-08-19)

**修复**

* 修复 KMS 与交易池协同下的异常
* RPC 增加获取区块头时间戳的调用

---

### v3.15.4

(2025-07-14)

**概念与接口**

* 将 `tag_invoke`、`EVMAccount` 重构为成员自定义点；补充 Storage/Account 概念；新增 `enforceSubmitTransaction` 标志

**交易池/执行**

* 修复 web3 pending nonce、max nonce 等问题；KMS 在 CentOS + AWS SDK 下的内存分配问题

**工程**

* 增强 Web3 CI；为 GitHub macOS 添加 vcpkg 缓存
* 调整 Sealer 执行等待时间（1ms → 1s），并修复 pending 相关问题

---

### v3.15.3

(2025-05-20)

**修改**

* 引入 RocksDB cache；`merge` 方法支持多参数

**修复**

* 修复 web3 待处理交易计数

---

### v3.15.2

(2025-04-24)

**存储与一致性**

* `memstorage` 的 `readOne` 支持升级为 writer；改进 `readSome/exists`；将 `blockhash/number` 写入存储以支持 `getBlockHash()`

**调度/共识**

* `scheduler v1` 支持空块；`viewChange` 时重置 `lowWaterMark`；每块获取 `LedgerConfig`；移除 `marktx` 锁

**测试/其他**

* 新增 `single_point_consensus` 与 `force_sender` 测试开关

**修复**

* 修复预编译 EVM 状态、方法权限校验 sender、`m_result` 计算等

---

### v3.15.1

(2025-04-15)

**执行与回滚**

* `executeTransaction` 新增 `call` 标志；消费余额移动到执行阶段；不返回空块
* 调整更新 nonce 顺序与保存点；`LedgerNonceChecker::batchInsert` 解锁；`BucketMap::clear()` 去除回调
* 支持在多层存储查询不存在项

**稳定性**

* 规避潜在内存错误；为通知任务增加隔离；修复扩容模板（`build_chain`）问题

---

### v3.15.0 

(2025-03-26)

**执行器版本治理**

* 新增 `executor_version` 配置（含创世）；修复版本同步；重命名 `transaction-executor/scheduler` 为 v1；v1 引入新的 nonce 逻辑；初始化 `evmc_tx_context`

**Web3/RPC 与其他**

* 修复 `to` 为空时交易编码；静态调用场景下更新 nonce；`StateKey` 与 `StateKeyView` 比较函数一致性修复；余额问题修复

**工程**

* 移除 `checkRequirements`；简化 baseline

---

### v3.14.0

(2025-02-28)

**Web3/RPC/WS 与 SDK**

* 修复 WS 消息解码；限制 SM 模式下 TLS 低版本；优化日志关键字；修复多项 SDK 崩溃

**执行/调度**

* 修复回滚场景 nonce 不增长、合约初始化 nonce；将更新 EOA nonce 的逻辑移动至 scheduler；修复 `notifySealer` 引发的死锁

**P2P/网络**

* 修复向已关闭 socket 写入导致的崩溃；定时器异常修复；当 `p2p.enable_ssl=false` 时不校验证书；修复链 ID 一致性问题

**存储与权限**

* `memory storage` 的 `range()` 加锁；并发容器替换为互斥；新增 `transfer` 权限项

---

### v3.13.0

(2025-02-25)

**性能/重构**

* 内存/结构优化：`MemoryStorage` 支持异构查找与 `Equal`，多处容器/结构（如使用 `array` 替代 `unordered_map`、`std::string_view` 用作 nonce）与隐藏友元（hidden friend）风格重构
* 任务/执行器：引入 `pmr` 分配器以降低分配开销；执行器拆分为三段协程以提升并发；为基线执行器实现基础余额逻辑与 `BalancePrecompiled`
* 网络/网关：减少 handle 拷贝与无用 `shared_ptr`；新增协程化的 `broadcastMessage` 接口并在 `PBFT`/网络中落地；去除阻塞的 `notifyUnSealTxs`

**功能/接口**

* 交易新增 `conflictKeys` 字段；新增交易签名检查开关；区块对象接口完善；定时器支持借用 `io_service`

**修复/工程**

* 多处基准/单测与工具链改进（sanitize CI、BucketMap 遍历、前置消息类型/路由图更新等）；执行器/事务若干缺陷修复；性能基准用例完善

---

### v3.12.4

(2025-01-21)

**修复/工程**

* 修复 build_chain.py 的 CDN 问题
* 修复 RPC 过滤器在 ranges 下的边界问题
* 版本提升与发布流程脚本更新

---

### v3.12.3

(2024-12-27)

**修复**

* 执行器新地址生成问题
* P2P 端对交易签名长度检查与 sender 字段处理
* 修复 Web3 RPC 交易返回结构

---

### v3.12.2

(2024-12-20)

**修复/工程**

* CI：补充 Ubuntu 上传并尝试修复 Windows cppsdk 构建
* RPC：区块响应编码修复；执行器 nonce 兼容性修复
* 同步与版本提升

---

### v3.12.1

(2024-11-25)

**网关/安全**

* 新增网关 SSL server/client 验证模式配置；当使用 `verify_none` 时生成随机 p2p 节点 ID，并修复握手异常

**修复/工程**

* 修复 p2p 消息长度校验导致的 coredump；在 Web3 JSON-RPC 区块响应中增加更多信息
* 修复 Docker CI 构建失败与发布 actions

---

### v3.12.0

(2024-10-25)

**新增**

* Web3 兼容增强：配置项 `feature_evm_address`（Web3 合约地址计算逻辑）、对 EOA 的 nonce 递增检查
* 时间戳单位适配：配置项 `feature_evm_timestamp`（Solidity 交易内合约时间戳改为秒）
* rPBFT：新增“轮换选举权重”，可按权重选出共识节点
* 配置：新增 `rpc.enable_ssl`（覆盖旧的 `rpc.disable_ssl`）

**修复**

* rPBFT 在流水线共识场景的轮换失败：VRF 输入从 prev block hash 改为 block number（`bugfix_rpbft_vrf_blocknumber_input`）
* 修复游离节点可将交易广播到共识节点、观察节点切为 leader 后已落盘交易被拒的问题
* 修复部分 Web3 JSON-RPC 接口错误 HEX 输入导致的 coredump；修复落盘加密不可用

**兼容性**

* 3.4.x ~ 3.11.x 数据完全兼容；3.0.x ~ 3.3.x 可灰度替换二进制，如需新特性需升级 `compatibility_version`（参考文档）

---

### v3.11.0

(2024-08-27)

**新增**

* 自动清理过期 Nonce；新增 `[log].rotate_time_point`（日志滚动时间）
* 快照生成/导入；通过 p2p 同步归档区块的交易与收据
* 支持“区块与状态”分离存储

**工程/性能**

* 多模块统一/合并编译（unity build）、代码结构与接口清理，快照/归档工具链完善

**兼容性**

* 3.4.x ~ 3.10.x 数据完全兼容；更旧版本参考升级说明

---

### v3.10.3

(2024-09-20)

**修复**

* 修复 Web3 RPC `eth_estimateGas` 返回问题；版本小幅提升

---

### v3.10.2

(2024-09-13)

**修复/改进**

* 依赖版本修正；PBFT 提案重推缓存缺陷修复
* 预编译余额转账开关；回滚日志修正；构建/头文件与方法补充

---

### v3.10.0

(2024-08-06)

**新增**

* EVM 升级至 CANCUN：新增 TLOAD/TSTORE/MCOPY/BLOBHASH/BLOBBASEFEE 等操作码；支持 Solidity 0.8.26
* 新增开关 `feature_evm_cancun` 控制升级；搭链脚本支持开启 debug 日志

**修复/性能**

* baseline 模式下“合约不存在/回滚”行为与内存泄漏修复；限制缓存执行实例数量，降低内存
* 修复部分 Web3 JSON-RPC 接口缺失 Block Tag 导致的退出

**兼容性**

* 3.4.x ~ 3.9.x 数据完全兼容；更旧版本参考升级说明

---

### v3.9.0

(2024-07-03)

**新增**

* Web3 JSON-RPC 接口：支持 Hardhat、OpenZeppelin 等 Web3 工具联调
* 交易类型：支持 RLP 编码交易（EIP-2930/EIP-1559/EIP-4844）的解析与执行
* 事件与过滤器：新增事件拉取与过滤接口（newFilter/newBlockFilter/getFilterChanges/getFilterLogs 等）
* 账本查询：新增 `eth_getStorageAt`；区块响应增强（含 logs bloom）
* 配置项：新增 `web3_chain_id`（系统配置）与 `[web3_rpc]` 段（默认端口 8545）

**修复**

* 修复 Solidity 静态调用 staticcall 异常返回、receive 函数处理、EOA code 返回、view 场景取区块高/时间戳错误等问题
* 修复多项 Web3 JSON-RPC 兼容性问题（syncing/transaction 响应、estimateGas 等）
* 交易池：修复同一交易在池内导致的提案 nonce 校验失败；修复新交易同步、EIP1559 签名校验等

**兼容性/升级**

* 3.4.x ~ 3.8.x 数据完全兼容，直接替换二进制即可；3.0.x ~ 3.3.x 可灰度替换，如需新特性需升级 `compatibility_version` 至 3.9.0（参考文档）

---

### v3.8.0

(2024-05-15)

**新增**

* 流水线执行（实验特性）：提供并发流水线模式，显著提升吞吐
* Storage2：为 RocksDB/MemoryStorage 提供异步 `range()`/遍历能力
* 基线工具：支持 getCode/listABI 查询；新增预编译错误输出编码
* 执行器：为不存在地址的 STATIC_CALL 返回 success（与以太坊对齐）；添加特性开关检查

**修复/改进**

* 修复 EOA 账户 `getCode` 返回、DMC 部署 gas、EVM 异常 gas 统计、并行回滚缺失 entry、`create2`/`delegatecall` 语义、冻结账户等问题
* 为 KeyPage/StateStorage 写入未变更时计算 DBHash；多处日志、编译与 CI 稳定性修复

**升级描述**

* 替换全部节点二进制可获得修复；如需使用新特性，完成二进制替换后将 `compatibility_version` 升级为 3.8.0

---

### v3.7.3

(2024-06-21)

**修复/改进**

* 判断 EOA/合约 codeEntry 的兼容修复；修复 TARS 推送交易回调异常
* 修复 staticcall 无地址返回、DMC 部署 gasUsed、set_row 脏标等问题
* 交易池/同步：修复提案 nonce 校验、同步日志级别与 TLS 版本限制（国密模式）

---

### v3.7.2

(2024-05-21)

**修改**

* 回退日志级别变更以避免兼容性问题（仅影响日志，不影响业务）

---

### v3.7.1

(2024-04-12)

**新增/改进**

* 新增“只读模式”与 `allow_free_node` 配置；更新版本与 License
* 网络/运维：忽略未知 AMOP 报文；修复 Boost.Asio 定时器 bug；新增上传产物 CI

---

### v3.7.0

(2024-03-25)

**新增**

* 交易结构新增 `memo` 字段（业务标识，不影响 txHash）

**修复**

* 依赖与平台：更新 tikv_client/bcos-wasm/wedprcrypto/rust 工具链；更新 TASSL 修复 macOS 编译
* 功能修复：空 ABI 的 getABI、开启部署权限后资产转移受限、搭链脚本安装 python 失败等

**升级/兼容**

* 二进制直接替换；如需新特性，完成替换后升级链数据版本至 3.7.0；组件兼容矩阵参考官方文档

---

### v3.6.1

(2024-03-04)

**修复/改进**

* 修复 DagTransfer 兼容性；开启网络层限流；修复 keyPage 哈希不一致；`internalCreate` 复用部署逻辑

**升级/兼容**

* 建议直接替换二进制；如需新特性与行为变更，请按 3.6.0 的升级步骤处理 `compatibility_version`

---

### v3.6.0

(2024-02-08)

**新增**

* SDK：新增交易流程编解码接口
* 搭链：`build_chain.sh` 支持直接搭建 pro/max 区块链
* 日志：新增归档与压缩配置项

**修复**

* 与以太坊对齐 opcode 行为；修复 DMC 仅回滚部分状态；支持配置网络 hostname
* 修复交易池 MarkTxs 失败；修复 feature 升级时 bugfix 启用问题；修复轻节点创世校验导致无法同步

**升级/兼容**

* 二进制替换即可获得稳定性提升；如需新特性，完成替换后将 `compatibility_version` 升级为 3.6.0

---

### v3.5.0

(2023-11-20)

**新增**

* rPBFT 共识算法；交易/区块树状广播；按时间顺序打包交易
* 同态加密 Paillier 预编译；支持使用 TARS RPC 发送交易

**修改**

* 日志打印与关键路径优化

**修复**

* 共识 Proposal 验证/CheckPoint 计时与交易回退处理；DAG 执行自锁；EVM 缓存失效；网关损坏包；归档重导入字段处理等

**升级/特性开关**

* 稳定版可灰度替换；最新版需全量同时升级
* 新增多项实验特性开关（如 `feature_sharding`、`feature_paillier`、`feature_rpbft`、`bugfix_*`），开启后不可回退；建议确认所有节点版本一致后再开启

---

### v3.4.0

(2023-06-14)

**新增**

* [RPC支持带签名的Call接口](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3611)
* [P2P动态加载黑白名单](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3621)

**修改**

* [升级TBB版本到2021.8.0](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3656)
* [优化同步场景读写锁的互斥范围](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3650)

**修复**

* [修复在极端场景下偶现的同步失效的bug](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3674)
* [修复交易回滚时只回滚部分合约的bug](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3629)
* [修复viewchange时标记交易操作中返回值处理的bug](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3654)
* [修复pro架构下断连场景中偶现的proxy为空的bug](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3684)
* [修复AMOP回调析构的bug](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3673)
* [修复BucketMap极端情况下的线程安全问题](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3666)
* [修复Session中反复创建多个task_group的问题](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3662)
* [修复轻节点发送交易因为编码问题导致Response为空的bug](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3670)
* [修复KeyPage在删空表中数据后可能触发的fatal](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3686)

**升级描述**

* 升级节点可执行程序

  效果：修复bug，并带来稳定性、性能的提升

  操作：停止节点服务，升级节点可执行程序为当前版本，重启节点服务

  注意事项：推荐逐步替换可执行程序进行灰度升级

  支持升级的版本：v3.0.0+

* 升级链数据版本

  效果：可使用当前版本的最新特性

  操作：先完成升级所有节点可执行程序，再参考[文档](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/introduction/change_log/upgrade.html#id1)发送交易升级链数据版本至 v3.4.0

  注意事项：务必备份原节点的所有账本数据，若操作失误造成升级失败，可通过原数据回滚到升级前的状态
  支持升级的版本：v3.0.0+

**组件兼容性**

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| WeBASE     | 3.0.2      | 3.0.2                   |                                    |
| WeIdentity | v3.0.0-rc.1| v3.0.0-rc.1             |                                    |
| Console    | 3.4.0     | 3.0.0                    |                                    |
| Java SDK   | 3.4.0     | 3.0.0                    |                                    |
| CPP SDK    | 3.4.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |

### 3.3.0

(2023-04-14)

**新增**

* [块内分片](https://fisco-bcos-doc.readthedocs.io/zh_CN/release-3.3.0/docs/design/parallel/sharding.html)：将合约分组，不同组的交易调度到不同执行器执行，片内DAG调度，片间DMC调度

* [权限动态可配]()：可在运行时动态关闭/开启权限功能
* [SDK支持硬件加密机](https://fisco-bcos-doc.readthedocs.io/zh_CN/release-3.3.0/docs/design/hsm.html)：SDK支持通过加密机运行密码学算法
* 网关入限速：通过配置文件 (config.ini) 控制入流量大小
* [Merkle树缓存](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3430)：提升取交易证明的性能
* 网关模块支持多CA：不同的链可共用同一个网关模块转发消息

**修改**

* 优化各种细节，提升节点性能
* rpc的交易接口返回input字段：可在配置文件中控制是否需要返回

**修复**

* 修复使用`3.2.0`版本二进制将链版本号从`3.0.0`到`3.1.0`及以上的版本触发的BFS不可用、链执行不一致的问题
* 修复`P2P`消息解析异常，导致网络断连的问题
* 修复`StateStorage`读操作时提交，导致迭代器失效的问题
* 修复`Pro`版本扩容操作没有生成节点私钥文件`node.pem`，扩容失败的问题
* 修复交易回执返回时，回执hash偶现不正确的问题

**兼容性**

* 历史版本升级

  需要升级的链的“数据兼容版本号（[compatibility_version](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_2_0.html#id5)）”为如下版本时：

  * 3.3.x：数据完全兼容，直接替换二进制即可完成升级
  * 3.2.x、3.1.x、3.0.x：支持通过替换二进制进行灰度升级，若需使用当前版本的新特性，需升级数据兼容版本号，操作见[文档](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_2_0.html#id5)
  * 3.0-rc x：数据不兼容，无法升级，可考虑逐步将业务迁移至3.x正式版
  * 2.x：数据不兼容，2.x版本仍持续维护，可考虑升级为2.x的最新版本

* 组件兼容性

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| Console    | 3.3.0     | 3.0.0                    |                                    |
| Java SDK   | 3.3.0     | 3.0.0                    |                                    |
| CPP SDK    | 3.3.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |

### 3.2.1

(2023-03-17)
**修复**

* 修复在使用`3.2.0`版本二进制将链版本号从3.0.0到3.1.0及以上的版本触发的BFS不可用、链执行不一致的问题
* 修复`P2P`消息解析异常，导致网络断连的问题
* 修复`StateStorage`读操作时提交，导致迭代器失效的问题
* 修复`Pro`版本扩容操作没有生成节点私钥文件`node.pem`，扩容失败的问题

**兼容性**

* 历史版本升级

  需要升级的链的“数据兼容版本号（[compatibility_version](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_2_0.html#id5)）”为如下版本时：

  * 3.2.0：数据完全兼容当前版本，直接替换二进制即可完成升级
  * 3.1.x/3.0.x：支持通过替换二进制进行灰度升级，若需使用当前版本的新特性，需升级数据兼容版本号，操作见[文档](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_2_0.html#id5)
  * 3.0-rc x：数据不兼容，无法升级，可考虑逐步将业务迁移至3.x正式版
  * 2.x：数据不兼容，2.x版本仍持续维护，可考虑升级为2.x的最新版本

* 组件兼容性

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| Console    | 3.2.0     | 3.0.0                    |                                    |
| Java SDK   | 3.2.0     | 3.0.0                    |                                    |
| CPP SDK    | 3.2.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |


### 3.2.0

(2023-01-17)

**新增**

* CRUD 新增更多接口
* 网关内白名单
* 适配硬件加密机
* 适配麒麟操作系统
* 新增EVM的analysis缓存，降低大合约的执行开销
* 出块时间可配置上限
* 数据归档工具
* tikv 读写工具
* max支持手动部署

**更改**

* 配置文件中重要字段去除默认值，必须在配置文件中进行配置
* INFO 日志优化日志大小

**修复**

* 超过3级跳转的消息路由问题
* rpc sendTransaction接口的交易哈希校验问题

**兼容性**

* 历史版本升级

  需要升级的链的“数据兼容版本号（[compatibility_version](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_2_0.html#id5)）”为如下版本时：

  * 3.2.0：数据完全兼容当前版本，直接替换二进制即可完成升级
  * 3.1.x/3.0.x：支持通过替换二进制进行灰度升级，若需使用当前版本的新特性，需升级数据兼容版本号，操作见[文档](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_2_0.html#id5)
  * 3.0-rc x：数据不兼容，无法升级，可考虑逐步将业务迁移至3.x正式版
  * 2.x：数据不兼容，2.x版本仍持续维护，可考虑升级为2.x的最新版本

* 组件兼容性

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| Console    | 3.2.0     | 3.0.0                    |                                    |
| Java SDK   | 3.2.0     | 3.0.0                    |                                    |
| CPP SDK    | 3.2.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |

### 3.1.2

(2022-01-03)

**新增**

* 交易结构新增extraData字段，以方便业务对交易进行标识，该字段不纳入交易hash的计算

**兼容性**

* 历史版本升级

  需要升级的链的“数据兼容版本号（[compatibility_version](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_1_2.html#id5)）”为如下版本时：

  * 3.1.0：数据完全兼容当前版本，直接替换二进制即可完成升级
  * 3.0.x：支持通过替换二进制进行灰度升级，若需使用当前版本的新特性，需升级数据兼容版本号，操作见[文档](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_1_2.html#id5)
  * 3.0-rc x：数据不兼容，无法升级，可考虑逐步将业务迁移至3.x正式版
  * 2.x：数据不兼容，2.x版本仍持续维护，可考虑升级为2.x的最新版本

* 组件兼容性

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| Console    | 3.1.2     | 3.0.0                    |                                    |
| Java SDK   | 3.1.2     | 3.0.0                    |                                    |
| CPP SDK    | 3.1.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |

### 3.1.1

(2022-12-07)

**新增**

* 支持在MacOS上通过搭链脚本（[`build_chain.sh`](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/tutorial/air/build_chain.html)）直接下载二进制搭链，无需手动编译节点二进制（[#3179](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3179)）

**修复**

* 共识模块快速视图切换的问题（[#3168](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3168)）
* 测试合约初始化逻辑修复（[#3182](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3182)）
* gateway回包问题修复（[#3197](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3197)）
* DMC执行时消息包类型错误修复（[#3198](https://github.com/FISCO-BCOS/FISCO-BCOS/pull/3198)）

**兼容性**

* 历史版本升级

  需要升级的链的“数据兼容版本号（[compatibility_version](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_1_1.html#id5)）”为如下版本时：

  * 3.1.0：数据完全兼容当前版本，直接替换二进制即可完成升级
  * 3.0.x：支持通过替换二进制进行灰度升级，若需使用当前版本的新特性，需升级数据兼容版本号，操作见[文档](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/change_log/3_1_1.html#id5)
  * 3.0-rc x：数据不兼容，无法升级，可考虑逐步将业务迁移至3.x正式版
  * 2.x：数据不兼容，2.x版本仍持续维护，可考虑升级为2.x的最新版本

* 组件兼容性

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| Console    | 3.1.0     | 3.0.0                    |                                    |
| Java SDK   | 3.1.1     | 3.0.0                    |                                    |
| CPP SDK    | 3.0.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |

### 3.1.0

(2022-11-22)

**新增**

* 账户冻结、解冻、废止功能
* 网关分布式限流功能
* 网络压缩功能
* 共识对时功能
* 合约二进制与ABI存储优化
* 适配EVM的delegatecall，extcodeHash，blockHash等接口
* BFS新增查询分页功能

**更改**

* DBHash 计算逻辑更新，提升校验稳定性
* chain配置项从config.ini中挪出，修改为在config.genesis创世块中配置
* BFS 目录表结构性能优化

**修复**

* 虚拟机接口功能问题： [#2598](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2598), [#3118](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/3118)
* tikv client 问题：[#2600](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2598)
* 依赖库使用：[#2625](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2625)
* CRUD接口问题：[#2910](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2910)
* docker 镜像：[#3051](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/3051)

**兼容性**

* 历史链数据

  当前链已有数据为如下版本时，是否可替换节点二进制完成升级

  * 3.0.x：支持通过替换二进制进行灰度升级，若需使用当前版本的新特性，需在所有节点二进制替换完成后用[控制台将链版本升级为当前版本](https://fisco-bcos-doc.readthedocs.io/zh_CN/latest/docs/develop/console/console_commands.html#setsystemconfigbykey)
  * 3.0-rc x：数据不兼容，无法升级，可考虑逐步将业务迁移至3.x正式版
  * 2.x：数据不兼容，2.x版本仍持续维护，可考虑升级为2.x的最新版本

* 组件兼容性

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| Console    | 3.1.0     | 3.0.0                    |                                    |
| Java SDK   | 3.1.0     | 3.0.0                    |                                    |
| CPP SDK    | 3.0.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |

### 3.0.1

(2022-09-23)

**修复**

* 修复RPC 模块的内存增长问题
* 修复优雅退出问题
* 修复max版本稳定性文档

#### 兼容性

3.0.1 版本与3.0.0 版本数据完全兼容，Solidity合约源码兼容，但与2.0及3.0 rc版本不兼容。如果要从2.0版本升级到3.0版本，需要做数据迁移。

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| Console    | 3.0.1     | 3.0.0                    |                                    |
| Java SDK   | 3.0.1     | 3.0.0                    |                                    |
| CPP SDK    | 3.0.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |

### 3.0.0

（2022-08-24）

#### 新架构

**Air / Pro / Max** ：满足不同的部署场景

- **Air**：传统的区块链架构，所有功能在一个区块链节点中（all-in-one），满足开发者和简单场景的部署需求
- **Pro**：网关 + RPC + 区块链节点，满足机构内外部环境隔离部署需求
- **Max**：网关 + RPC + 区块链节点（主备） + 多个交易执行器，满足追求高可用和极致的性能的需求

#### 新机制

**流程：流水线共识**

以流水线的方式生成区块，提升性能

- 将区块生成过程拆分为四个阶段：打包，共识，执行，落盘
- 连续的区块在执行时以流水线的方式走过四个阶段（103在打包，102在共识，101在执行，100在落盘)
- 连续出块时，性能趋近于流水线中执行时间最长阶段的性能

**执行：确定性多合约并行**

实现合约间交易的并行执行与调度的机制

- 高效：不同合约的交易可并行执行，提高交易处理效率
- 易用：对开发者透明，自动进行交易并行执行与冲突处理
- 通用：支持EVM、WASM、Precompiled 或其它合约

**存储：KeyPage**

参考内存页的缓存机制实现高效的区块链存储

* 将key-value组织成页的方式存储
* 提升访存局部性，降低存储空间占用

**继承与升级**

* DAG并行执行：不再依赖基于并行编程框架，可根据solidity代码自动生成冲突参数，实现合约内交易的并行执行
* PBFT共识算法：立即一致的共识算法，实现交易秒级确认
* 更多请参考在线文档

#### 新功能

**区块链文件系统**

用命令行管理区块链资源，如合约，表等

- 命令：pwd, cd, ls, tree, mkdir, ln
- 功能：将合约地址与路径绑定，即可用路径调用合约

**权限治理**

开启后，对区块链的设置需进行多方投票允许

* 角色：治理者、管理员、用户
* 被控制的操作：部署合约、合约接口调用、系统参数设置等

**WBC-Liquid：WeBankBlockchain-Liquid(简称WBC-Liquid)**

不仅支持Soldity写合约，也支持用Rust写合约

- Liquid是基于Rust语言的智能合约编程语言
- 集成WASM运行环境，支持WBC-Liquid智能合约。
- WBC-Liquid智能合约支持智能分析冲突字段，自动开启DAG。

**继承与升级**

* Solidity：目前已支持至0.8.11版本
* CRUD：采用表结构存储数据，对业务开发更友好，3.0中封装了更易用的接口
* AMOP：链上信使协议，借助区块链的P2P网络实现信息传输，实现接入区块链的应用间的数据通信
* 落盘加密：区块链节点的私钥和数据加密存储于物理硬盘中，物理硬件丢失也无法解密
* 密码算法：内置群环签名等密码算法，可实现各种安全多方计算场景
* 更多请参考在线文档

#### 兼容性

3.0版本与以往各版本数据和协议不兼容，Solidity合约源码兼容。如果要从2.0版本升级到3.0版本，需要做数据迁移。

|            | 推荐版本  | 最低版本                 | 说明                               |
| ---------- | --------- | ------------------------ | ---------------------------------- |
| 控制台     | 3.0.0     | 3.0.0                    |                                    |
| Java SDK   | 3.0.0     | 3.0.0                    |                                    |
| CPP SDK    | 3.0.0     | 3.0.0                    |                                    |
| Console    | 3.0.0     | 3.0.0                    |                                    |
| Solidity   | 0.8.11    | 最低 0.4.25，最高 0.8.11 | 需根据合约版本下载编译器（控制台） |
| WBC-Liquid | 1.0.0-rc3 | 1.0.0-rc3                |                                    |



### 3.0.0-rc4

(2022-06-30)

**新增**

- 实现`Max`版本FISCO-BCOS, 存储采用分布式存储TiKV，执行模块独立成服务，存储和执行均可横向扩展，且支持自动化主备恢复，可支撑海量交易上链场景
- 从数据到协议层全面设计并实现兼容性框架，可保证协议和数据的安全升级
- 支持CRUD合约接口，简化区块链应用开发门槛
- 支持群环签名合约接口，丰富链上隐私计算能力
- 支持合约生命周期管理功能，包括合约冻结、解冻
- 支持数据落盘加密
- 基于`mtail` + `prometheus` + `grafana` + `ansiable`实现区块链系统监控


**更改**

- 引入KeyPage，优化读存储性能
- 基于Rip协议原理，实现网络转发功能，提升网络鲁棒性
- 支持linux aarch64平台
- 更新权限治理合约，将节点角色管理、系统配置修改、合约生命周期管理等功能纳入到治理框架
- 重构权限治理合约，计算逻辑可升级
- 优化DMC执行框架的性能
- 优化RPC和P2P的网络性能
- 优化`Pro`版FISCO-BCOS建链脚本，支持以机构维度配置RPC、Gateway、BcosNodeService等服务

**修复**

- 修复[#issue 2448](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2448)


**兼容性**

3.0.0-rc4版本与3.0.0-rc3版本数据和协议不兼容，Solidity/WBC-Liquid合约源码兼容。如果要从3.0.0-rc3版本升级到3.0.0-rc4版本，需要做数据迁移。

|            | 推荐版本                | 最低版本  | 说明                   |
| ---------- | ----------------------- | --------- | ---------------------- |
| 控制台     | 3.0.0-rc4                  | 3.0.0-rc4    |                        |
| Java SDK        | 3.0.0-rc4           | 3.0.0-rc4     |     |
| CPP SDK        | 3.0.0-rc4           | 3.0.0-rc4     |     |
| WeBASE     | 暂时不支持(预计lab-rc4版本支持)         | 暂时不支持(预计lab-rc4版本支持) | |
| Solidity   | 最高支持 solidity 0.8.11.0 | 0.6.10    |                        |
| Liquid     | 1.0.0-rc3               | 1.0.0-rc2  |                      |


### 3.0.0-rc3
(2022-03-31)

**新增**

- 支持Solidity合约并行冲突字段分析
- 将密码学、交易编解码等相关逻辑整合到bcos-cpp-sdk中，并封装成通用的C接口
- WASM虚拟机支持合约调用合约
- 新增bcos-wasm替代Hera
- `BFS`支持软链接功能
- 支持通过`setSystemConfig`系统合约的`tx_gas_limit`关键字动态修改交易执行的gas限制
- 部署合约存储合约ABI


**更改**

- 升级EVM虚拟机到最新，支持Solidity 0.8
- 机构层面优化网络广播，减少机构间外网带宽占用
- 支持国密加速库，国密签名和验签性能提升5-10倍
- EVM节点支持`BFS`，使用`BFS`替代`CNS`
- DAG框架统一支持Solidity和WBC-Liquid

**修复**

- 修复[#issue 2312](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2312)
- 修复[#issue 2307](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2307)
- 修复[#issue 2254](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2254)
- 修复[#issue 2211](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2211)
- 修复[#issue 2195](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2195)

**兼容性**

3.0.0-rc3版本与3.0.0-rc2版本数据和协议不兼容，Solidity/WBC-Liquid合约源码兼容。如果要从3.0.0-rc2版本升级到3.0.0-rc3版本，需要做数据迁移。

|            | 推荐版本                | 最低版本  | 说明                   |
| ---------- | ----------------------- | --------- | ---------------------- |
| 控制台     | 3.0.0-rc3                  | 3.0.0-rc3    |                        |
| Java SDK        | 3.0.0-rc3           | 3.0.0-rc3     |     |
| CPP SDK        | 3.0.0-rc3           | 3.0.0-rc3     |     |
| WeBASE     | 暂时不支持(预计lab-rc3版本支持)         | 暂时不支持(预计lab-rc2版本支持) | |
| Solidity   | 最高支持 solidity 0.8.11.0 | 0.6.10    |                        |
| Liquid     | 1.0.0-rc3               | 1.0.0-rc2  |                      |


### 3.0.0-rc2
(2022-02-23)

**更改**

- 优化代码仓库管理复杂度，将多个子仓库集中到FISCO BCOS统一管理
- 交易由`Base64`编码修改为十六进制编码
- 升级`bcos-boostssl`和`bcos-utilities`依赖到最新版本
- 修改`bytesN`类型数据的Scale编解码
- 优化交易处理流程，避免交易多次重复验签导致的性能损耗
- 优化事件推送模块的块高获取方法


**修复**

- 修复scheduler调度交易过程中导致的内存泄露
- 修复DMC+DAG调度过程中执行不一致的问题
- 修复[Issue 2132](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2132)
- 修复[Issue 2124](https://github.com/FISCO-BCOS/FISCO-BCOS/issues/2124)
- 修复部分场景新节点入网没有触发快速视图切换，导致节点数满足`(2*f+1)`却共识异常的问题
- 修复部分变量访问线程不安全导致节点崩溃的问题
- 修复AMOP订阅多个topics失败的问题

**兼容性**

3.0.0-rc2版本与3.0.0-rc1版本数据和协议不兼容，Solidity/WBC-Liquid合约源码兼容。如果要从3.0.0-rc1版本升级到3.0.0-rc2版本，需要做数据迁移。

|            | 推荐版本                | 最低版本  | 说明                   |
| ---------- | ----------------------- | --------- | ---------------------- |
| 控制台     | 3.0.0-rc2                  | 3.0.0-rc2     |                        |
| Java SDK        | 3.0.0-rc2           | 3.0.0-rc2     |     |
| CPP SDK        | 3.0.0-rc2           | 3.0.0-rc2     |     |
| WeBASE     | 暂时不支持(预计lab-rc2版本支持)         | 暂时不支持(预计lab-rc2版本支持) | |
| Solidity   | 最高支持 solidity 0.6.10 | 0.6.10    |                        |
| Liquid     | 1.0.0-rc2               | 1.0.0-rc2  |                      |

### 3.0.0-rc1
(2021-12-09)

**新增**

## 微服务架构
- 提供通用的区块链接入规范。
- 提供管理平台，用户可以一键部署、扩容、获得接口粒度的监控信息。

## 确定性多合约并行
- 易用：区块链底层自动并行，无需使用者预先提供冲突字段。
- 高效：区块内的交易不重复执行，没有预执行或预分析的流程。
- 通用：无论 EVM、WASM、Precompiled 或其它合约，都能使用此方案。

## 区块链文件系统
- 引入文件系统概念来组织链上资源，用户可以像浏览文件一样浏览链上资源。
- 基于区块链文件系统实现管理功能，如分区、权限等，更直观。

## 流水线PBFT共识
- 交易排序与交易执行相互独立，实现流水线架构，提升资源利用率。
- 支持批量共识，对区间内区块并行共识处理，提升性能。
- 支持单个共识Leader连续出块，提升性能。

## WBC-Liquid
- 集成WASM运行环境，支持Liquid智能合约。
- Liquid智能合约支持智能分析冲突字段，自动开启DAG。

**修复**

**兼容性**

3.0版本与2.0版本数据和协议不兼容，Solidity合约源码兼容。如果要从2.0版本升级到3.0版本，需要做数据迁移。

|            | 推荐版本                | 最低版本  | 说明                   |
| ---------- | ----------------------- | --------- | ---------------------- |
| 控制台     | 3.0.0-rc1                  | 3.0.0-rc1     |                        |
| Java SDK        | 3.0.0-rc1           | 3.0.0-rc1     |     |
| CPP SDK        | 3.0.0-rc1           | 3.0.0-rc1     |     |
| WeBASE     | lab-rc1                   | lab-rc1 |                        |
| Solidity   | 最高支持 solidity 0.6.10 | 0.6.10    |                        |
| Liquid     | 1.0.0-rc2               | 1.0.0-rc2  |                      |
