# DReX

DReX 是一个基于 bRPC 的远程任务执行与异构资源调度系统。目前已经具备独立的版本化 Controller 控制面、异构资源模型、CPU/GPU 资源发现，以及正在迁移的节点远程执行链路。

`drex.control.v1.ControllerService` 是新控制面的公共接口。旧的资源申请与远程执行客户端暂时保留用于迁移验证，但新功能应当接入 Controller、Agent、Client 三层架构，不再扩展旧的客户端编排链路。

## 目录结构

- `client/`：客户端入口和共享上传、执行逻辑。
- `controller/`：异构资源状态、资源核算、放置和租约管理。
- `agent/`：节点资源发现、库存合并以及后续执行与资源约束。
- `common/`：Controller 与 Agent 共用的资源模型。
- `server/`：bRPC 服务端、任务执行器、工作区管理、配置管理和运行时控制。
- `proto/`：bRPC 服务协议定义。
- `config/`：服务端配置文件示例。
- `application/`：GPU、DPU 等测试负载示例。
- `tests/`：确定性的单元测试和集成测试。
- `scripts/`：三方依赖构建脚本。
- `3rdparty/`：三方依赖源码和本地安装目录。
- `workspace/`：默认服务端运行工作区和日志目录。

## 项目文档

- 贡献者环境和构建方式见 `docs/development.md`。
- 控制器与代理的目标架构见 `docs/architecture.md`。
- 异构算力与网络验收要求见 `docs/requirements.md`。
- CPU/GPU 资源发现与 Provider 规则见 `docs/resource-providers.md`。
- 版本化控制器接口及资源语义见 `docs/controller-api.md`。
- 标准开发流程和完成定义见 `docs/workflow.md`。
- 贡献和提交规则见 `CONTRIBUTING.md` 与 `docs/git-guidelines.md`。
- 实验负载说明见 `application/README.md`。

## 构建

先构建三方依赖：

```bash
./scripts/build_deps.sh
```

再使用标准 CMake preset 构建并测试 DReX：

```bash
cmake --preset standard
cmake --build --preset standard
ctest --preset standard
```

构建产物默认位于：

- `build/standard/controller/drex-controller`
- `build/standard/server/remote_server`
- `build/standard/client/remote_client`
- `build/standard/client/integrated_client`
- `build/standard/client/resource_client`

如需使用自定义三方依赖安装前缀，可在配置 preset 时设置
`RPC_THIRD_PARTY_PREFIX`：

```bash
cmake --preset standard -DRPC_THIRD_PARTY_PREFIX=/path/to/install
```

提交前统一运行 `./scripts/check.sh`。完整开发流程见
`docs/development.md`。

## Controller 控制面

启动版本化的 DReX Controller：

```bash
./build/standard/controller/drex-controller \
  --listen_address=0.0.0.0:8070 \
  --heartbeat_timeout_ms=15000 \
  --maintenance_interval_ms=1000
```

Controller 通过 bRPC 提供节点注册、心跳、任务提交与查询、取消、租约续期和任务状态上报。节点失联检查和租约过期由维护线程周期执行。当前状态仍保存在内存中，进程重启恢复与 Agent 执行分发属于后续工作。

## 服务端配置

服务端参数统一写在配置文件中，启动时只通过 `--config` 指定配置文件路径。配置文件示例见 `config/server.conf.example`：

```conf
address = 0.0.0.0
port = 8063
workspace_root = workspace
xsched_xcli =
```

`xsched_xcli` 为空时，服务端依次使用 `XSCHED_XCLI`、`XSCHED_ROOT`、
`XSCHED_BUILD_DIR` 和 `PATH` 查找 `xcli`；也可在配置文件中指定明确路径。

启动服务端：

```bash
./build/standard/server/remote_server --config=config/server.conf.example
```

服务端日志写入工作区下的 `server.log`。

## 远程执行客户端

上传本地目录并在服务端执行命令：

```bash
./build/standard/client/remote_client \
  --target=127.0.0.1:8063 \
  --src_dir=application/gpu_transparent_cuda \
  --workspace_subdir=gpu_transparent_cuda_task \
  --command='bash run.sh'
```

执行流程：

1. 客户端枚举并上传 `--src_dir` 下的普通文件。
2. 服务端在 `workspace_root/workspace_subdir` 下创建任务工作区。
3. 服务端后台执行 `--command`。
4. 客户端轮询服务端日志并实时打印终端输出。
5. 任务结束后客户端查询最终状态并返回成功或失败。

常用参数：

- `--target`：服务端地址，默认 `127.0.0.1:8063`。
- `--src_dir`：要上传的本地目录。
- `--workspace_subdir`：服务端工作区子目录，运行中任务需要唯一。
- `--command`：在远端工作区内执行的命令。
- `--pty`：使用 PTY 执行命令，交互式输出场景可启用；批处理任务建议关闭。
- `--utilization`：任务启动时设置 xsched 利用率，范围 `0-100`。

运行中调整任务利用率：

```bash
./build/standard/client/remote_client \
  --target=127.0.0.1:8063 \
  --workspace_subdir=gpu_transparent_cuda_task \
  --update_utilization \
  --utilization=50
```

客户端收到 `SIGINT` 或 `SIGTERM` 时会调用服务端 `cancel_task`；服务端会清理未启动的任务会话，或尝试终止运行中任务对应的进程组。

## 旧资源池集成客户端

`integrated_client` 是迁移期间保留的旧链路：先申请资源，再由客户端直接连接分配节点执行，最后释放资源。它不属于目标架构，不应继续增加新能力。

集成客户端统一使用 flag 形式：

```bash
./build/standard/client/integrated_client \
  --controller=127.0.0.1:9000 \
  --src_dir=application/gpu_transparent_cuda \
  --workspace_subdir=gpu_task_001 \
  --command='bash run.sh' \
  --type=gpu \
  --count=1 \
  --local_output_dir=.
```

运行中更新利用率：

```bash
./build/standard/client/integrated_client \
  --controller=127.0.0.1:9000 \
  --update_utilization \
  --task_id=<task_id> \
  --workspace_subdir=gpu_task_001 \
  --utilization=60
```

## bRPC 接口

新控制面定义在 `proto/drex/control/v1/controller.proto`，由
`drex-controller` 提供服务。应用错误通过稳定的
`drex.control.v1.ErrorCode` 返回。

远程执行服务定义在 `proto/remote_service.proto`，核心 RPC 包括：

- `prepare_task`：创建任务会话并准备工作区。
- `upload_file_chunk`：分块上传文件。
- `start_task`：启动后台任务。
- `fetch_task_logs`：按 offset 拉取增量终端输出。
- `query_task_status`：查询任务状态和最终结果。
- `update_utilization`：更新运行中任务的 xsched 利用率。
- `cancel_task`：取消运行中任务，或清理未启动的任务会话。

旧资源控制接口定义在 `proto/resource_control.proto`，仅供迁移期客户端使用，后续由版本化的 DReX Controller 和 Agent 接口取代。

## 注意事项

- 上传逻辑只传输文件内容，不保留可执行位；需要执行脚本时可在命令中显式 `chmod +x script.sh && ./script.sh`，或使用 `bash script.sh`。
- `workspace_subdir` 在任务运行期间必须唯一；任务结束后再次提交同名工作区会覆盖旧会话。
- 服务端会在任务结束后清理对应工作目录和输出目录，但会保留内存中的任务状态和日志，供客户端完成最后一次日志拉取和状态查询。
- 实时输出基于轮询，默认约 100 ms 级延迟。
- `update_utilization` 依赖服务端记录的任务进程组，只对正在运行的任务有效；`cancel_task` 可清理未启动任务，也可取消运行中任务。

## 许可证

见 `LICENSE`。
