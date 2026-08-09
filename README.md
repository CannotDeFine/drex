# DReX

DReX 是一个使用 bRPC 构建的异构资源池化与调度系统。项目采用
Controller、Agent 和 Client 三层架构，并独立实现资源发现、准入、放置、
租约与资源核算。

当前仓库的生产代码只保留新架构的有效实现：

- `drex-controller` 提供版本化的 `drex.control.v1.ControllerService`；
- `drex-client` 通过 Controller 提交、查询、取消和等待远程任务；
- `drex-agent` 在每个设备节点采集本机资源，并向同一个 Controller 注册和发送心跳；
- `drex-agent` 在通告的节点端点提供版本化的
  `drex.agent.v1.AgentService` 状态接口；
- Controller 支持节点注册与健康状态、任务生命周期、资源放置和租约回收；
- 资源暂时不足时任务保留为 `PENDING`，节点上线或容量释放后自动继续调度；
- Controller 提供按设备节点隔离的长轮询指令队列，支持 launch/cancel
  至少一次投递和幂等确认；
- Agent 命令运行时通过独立线程拉取指令，在 Ack 失败时避免重复 launch，
  并通过可替换 Executor 边界隔离任务执行实现；
- Agent 的 bRPC Controller 客户端支持带 allocation 代次的任务状态上报；
- Agent 为运行中的任务自动续租，并使用本地单调时钟执行 Controller 返回的
  相对剩余租期，避免设备节点时钟偏差影响任务；
- 任务终态先写入可重启恢复的 Agent 本地 outbox；永久拒绝会隔离保存并关闭
  本地准入，避免阻塞后续结果；
- 任务使用不经过 shell 的参数数组、环境变量和绝对工作目录描述本地进程；
- 本地进程 Executor 在启动前复核 allocation 与租约，限制工作目录和可执行
  文件根目录，并负责进程组取消、子进程回收和租约到期终止；
- 资源模型覆盖 CPU、GPU、NPU、FPGA、DPU、ASIC 和自定义算力；
- 网络通道作为可核算资源参与放置；
- Agent Provider 层可以发现 Linux CPU 和 NVIDIA GPU；
- Agent 提供 DReX 自有的节点调度后端接口，并能为 CUDA 任务生成经过校验的
  XSched 透明调度启动配置；
- 标准、sanitizer、静态分析和仓库策略统一由 `scripts/check.sh` 执行。

进程凭据/设备隔离、Controller 持久化、高可用和网络带宽强制执行仍是后续功能。
`drex-agent` 已能通过显式开关组成 CPU 任务闭环；该模式尚未达到不可信多租户
生产隔离要求。
仓库不保留旧远程执行服务或迁移期客户端，以免形成第二套架构。

## 目录结构

- `controller/`：全局状态、资源核算、放置、租约和 bRPC 控制面。
- `agent/`：节点资源 Provider、原子库存采集、Controller 会话和节点服务。
- `client/`：面向用户的 Controller 客户端库和命令行工具。
- `common/`：Controller 与 Agent 共用的资源模型。
- `proto/drex/control/v1/`、`proto/drex/agent/v1/`：版本化公共 RPC 协议。
- `tests/`：确定性的单元测试、集成测试和硬件探测测试。
- `application/`：独立的 CPU、GPU 和 DPU 实验负载，不参与核心运行时构建。
- `cmake/`、`scripts/`：构建、依赖和统一检查逻辑。
- `docs/`：架构、接口、需求和开发规范。
- `3rdparty/`：固定版本的 bRPC 与 Protobuf 子模块，以及本地依赖构建目录。

## 构建

初始化并构建依赖：

```bash
git submodule update --init 3rdparty/protobuf 3rdparty/brpc
./scripts/build_deps.sh
```

构建并测试 DReX：

```bash
cmake --preset standard
cmake --build --preset standard
ctest --preset standard
```

如需使用自定义三方依赖安装前缀：

```bash
RPC_THIRD_PARTY_PREFIX=/path/to/install ./scripts/build_deps.sh
cmake --preset standard -DRPC_THIRD_PARTY_PREFIX=/path/to/install
```

该前缀必须是独立的绝对安装目录，不能指向仓库根目录、三方源码目录或三方
构建目录。

## 运行 Controller

```bash
./build/standard/controller/drex-controller \
  --listen_address=0.0.0.0:8070 \
  --heartbeat_timeout_ms=15000 \
  --maintenance_interval_ms=1000
```

Controller 提供节点注册、心跳、任务提交与查询、取消、租约续期、任务状态
上报，以及 Agent 使用的 `PollNodeCommands`/`AckNodeCommand`。节点失联检查和
租约过期由维护线程周期执行。状态目前保存在内存中，不要将当前进程暴露到
不可信网络。

## 运行多个设备 Agent

每个设备节点运行一个 Agent，并把不同的稳定 `node_id` 注册到同一个资源池
Controller。下面两条命令应分别在两个设备节点上执行；地址需要换成实际可达
地址：

```bash
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063

./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-b \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.12:8063
```

Agent 当前注册 Linux CPU/内存，并在 NVML 可用时注册 NVIDIA GPU。GPU Provider
是可选的，因此同一程序也能运行在 CPU-only 设备节点。Agent 会重试临时的
bRPC 失败；Controller 重启丢失内存状态后，Agent 会自动重新注册。通告端点
用于运维和监控系统查询 `GetStatus`；它不承担任务投递，Client 也不会连接该
端点。Controller 与 Agent 当前都没有认证，不应暴露到不可信网络。

如需在可信环境启用 CPU 任务闭环，必须同时配置本地策略目录和一个由服务管理器
预先委派的空 cgroup v2 子树：

```bash
./build/standard/agent/drex-agent \
  --controller_address=10.0.0.10:8070 \
  --node_id=device-node-a \
  --listen_address=0.0.0.0:8063 \
  --advertise_address=10.0.0.11:8063 \
  --enable_task_execution \
  --workspace_root=/srv/drex/workspaces \
  --executable_root=/srv/drex/bin \
  --state_directory=/var/lib/drex \
  --cgroup_root=/sys/fs/cgroup/drex-agent \
  --task_pids_limit=256
```

该 cgroup 根必须位于 cgroup v2，向 Agent 委派 `cpuset`、`memory` 和 `pids`
controller，并允许创建子 cgroup。Agent 启动时会实际创建、配置、附加和删除
探测 cgroup；任一步失败都会拒绝开启执行，而不是降级成只记账。每个任务必须
申请正数 CPU core 和内存，执行器使用 cpuset、`memory.max`、禁用 swap、
`pids.max` 和 group OOM policy 强制约束，并在终态前清理整个 cgroup。
运行中的任务由 Agent 自动向 Controller 续租；续租失败不会在本地推测性延长
租期，并会暂时关闭新任务准入，直到控制面恢复。

任务工作目录和可执行文件仍必须分别位于对应策略根目录内。当前组合没有配置
加速器调度后端，也没有网络通道强制执行，因此只向 Controller 广告 CPU 和
内存为可调度资源；执行器会防御性拒绝意外到达的 accelerator/network
allocation，不会在这条 CPU 闭环中启动 GPU 工作负载。未启用执行时节点以
`accepts_tasks=false` 注册，不会获得任务。cgroup 约束尚不等同于不可信多租户
沙箱；进程凭据、namespace、seccomp、认证和设备节点隔离仍未实现。

## 提交和管理任务

`drex-client` 只连接 Controller，不需要与设备 Agent 位于同一主机或网络节点。
下面的路径由最终被选中的 Agent 解释，因此必须位于该 Agent 配置的工作目录和
可执行文件根目录内：

```bash
./build/standard/client/drex-client submit \
  --controller_address=10.0.0.10:8070 \
  --task_id=example-001 \
  --working_directory=/srv/drex/workspaces/example-001 \
  --cpu_core_count=1 \
  --memory_bytes=1048576 \
  --lease_duration_ms=30000 \
  -- /srv/drex/bin/example --input data.bin
```

查询、取消或等待任务终态：

```bash
./build/standard/client/drex-client get --task_id=example-001
./build/standard/client/drex-client cancel --task_id=example-001
./build/standard/client/drex-client wait \
  --task_id=example-001 \
  --wait_timeout_ms=60000
```

命令将完整 `TaskRecord` 输出为 protobuf JSON。`wait` 仅在任务成功时返回 0；
失败、取消或过期返回 3。完整参数、退出码和安全边界见
[Client CLI](docs/client.md)。

## 开发与检查

提交前运行唯一的检查入口：

```bash
./scripts/check.sh
```

相关文档：

- [开发环境](docs/development.md)
- [系统架构](docs/architecture.md)
- [异构资源需求](docs/requirements.md)
- [Controller API](docs/controller-api.md)
- [Agent API](docs/agent-api.md)
- [资源 Provider](docs/resource-providers.md)
- [节点调度后端](docs/scheduling-backends.md)
- [本地进程执行器](docs/process-executor.md)
- [任务结果 outbox](docs/task-result-outbox.md)
- [Client CLI](docs/client.md)
- [多节点 CPU 验收](docs/multi-node-acceptance.md)
- [开发流程](docs/workflow.md)
- [Git 规范](docs/git-guidelines.md)

`application/` 中部分负载需要单独安装 CUDA、TensorRT、DOCA 或 XSched。
它们用于硬件实验，不构成 DReX 控制面或 Agent 的实现依赖。

## 许可证

见 [LICENSE](LICENSE)。
