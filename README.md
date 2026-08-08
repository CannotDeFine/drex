# DReX

DReX 是一个使用 bRPC 构建的异构资源池化与调度系统。项目采用
Controller、Agent 和 Client 三层架构，并独立实现资源发现、准入、放置、
租约与资源核算。

当前仓库的生产代码只保留新架构的有效实现：

- `drex-controller` 提供版本化的 `drex.control.v1.ControllerService`；
- Controller 支持节点注册与健康状态、任务生命周期、资源放置和租约回收；
- 资源模型覆盖 CPU、GPU、NPU、FPGA、DPU、ASIC 和自定义算力；
- 网络通道作为可核算资源参与放置；
- Agent Provider 层可以发现 Linux CPU 和 NVIDIA GPU；
- 标准、sanitizer、静态分析和仓库策略统一由 `scripts/check.sh` 执行。

Agent 进程、Client、任务执行与隔离、持久化、高可用和网络带宽强制执行仍是
后续功能。仓库不保留旧远程执行服务或迁移期客户端，以免形成第二套架构。

## 目录结构

- `controller/`：全局状态、资源核算、放置、租约和 bRPC 控制面。
- `agent/`：节点资源 Provider 与原子库存采集。
- `common/`：Controller 与 Agent 共用的资源模型。
- `proto/drex/control/v1/`：版本化公共控制面协议。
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
cmake --preset standard -DRPC_THIRD_PARTY_PREFIX=/path/to/install
```

## 运行 Controller

```bash
./build/standard/controller/drex-controller \
  --listen_address=0.0.0.0:8070 \
  --heartbeat_timeout_ms=15000 \
  --maintenance_interval_ms=1000
```

Controller 提供节点注册、心跳、任务提交与查询、取消、租约续期和任务状态
上报。节点失联检查和租约过期由维护线程周期执行。状态目前保存在内存中，
不要将当前进程暴露到不可信网络。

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
- [资源 Provider](docs/resource-providers.md)
- [开发流程](docs/workflow.md)
- [Git 规范](docs/git-guidelines.md)

`application/` 中部分负载需要单独安装 CUDA、TensorRT、DOCA 或 XSched。
它们用于硬件实验，不构成 DReX 控制面或 Agent 的实现依赖。

## 许可证

见 [LICENSE](LICENSE)。
