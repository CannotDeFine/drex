#include "agent/agent_runtime.h"
#include "agent/controller_client.h"
#include "agent/local_process_executor.h"
#include "agent/node_command_runtime.h"
#include "agent/task_result_outbox.h"
#include "controller/controller_service.h"
#include "tests/test_task_isolator.h"

#include "drex/control/v1/controller.pb.h"

#include <brpc/channel.h>
#include <brpc/controller.h>
#include <brpc/server.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <unistd.h>

namespace {

namespace api = ::drex::control::v1;
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using drex::agent::AgentSession;
using drex::agent::AgentStepKind;
using drex::agent::BrpcControllerClient;
using drex::agent::BrpcControllerClientOptions;
using drex::agent::DurableTaskResultOutbox;
using drex::agent::LocalProcessExecutor;
using drex::agent::LocalProcessExecutorOptions;
using drex::agent::NodeCommandProcessor;
using drex::agent::NodeCommandProcessorOptions;
using drex::agent::NodeCommandStepKind;
using drex::agent::TaskResultOutboxOptions;
using drex::controller::ControllerServiceClock;
using drex::controller::ControllerServiceImpl;
using drex::controller::NodeHealth;
using drex::controller::ResourceController;
using drex::controller::TaskState;
using drex::controller::TimePoint;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        char directory_template[] = "/tmp/drex-multi-node.XXXXXX";
        char *created = mkdtemp(directory_template);
        if (created != nullptr) {
            path_ = created;
        }
    }

    ~TemporaryDirectory() {
        if (path_.empty()) {
            return;
        }
        std::error_code error;
        fs::remove_all(path_, error);
    }

    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;

    [[nodiscard]] bool valid() const { return !path_.empty(); }
    [[nodiscard]] const fs::path &path() const { return path_; }

  private:
    fs::path path_;
};

NodeDescriptor MakeCpuNode(std::string node_id, std::string endpoint,
                           std::uint32_t cpu_id) {
    NodeDescriptor node;
    node.node_id = std::move(node_id);
    node.endpoint = std::move(endpoint);
    node.accepts_tasks = true;
    node.cpu_core_count = 1;
    node.cpu_core_ids = {cpu_id};
    node.memory_bytes = 4'096;
    return node;
}

BrpcControllerClientOptions MakeControllerClientOptions(
    const std::string &controller_address) {
    BrpcControllerClientOptions options;
    options.controller_address = controller_address;
    options.timeout_ms = 2'000;
    return options;
}

bool WaitForTaskState(ResourceController *controller, const std::string &task_id,
                      TaskState expected) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto task = controller->GetTask(task_id);
        if (task.has_value() && task->state == expected) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    const auto task = controller->GetTask(task_id);
    return task.has_value() && task->state == expected;
}

struct CpuAgentHarnessOptions {
    NodeDescriptor node;
    std::string agent_instance_id;
    std::string controller_address;
    fs::path workspace;
    fs::path executable;
    fs::path state_directory;
    std::atomic<std::int64_t> *unix_now_ms{nullptr};
};

class CpuAgentHarness {
  public:
    explicit CpuAgentHarness(CpuAgentHarnessOptions options)
        : node_(std::move(options.node)),
          agent_instance_id_(std::move(options.agent_instance_id)),
          workspace_(std::move(options.workspace)),
          executable_(std::move(options.executable)),
          state_directory_(std::move(options.state_directory)),
          unix_now_ms_(options.unix_now_ms),
          controller_client_(
              MakeControllerClientOptions(options.controller_address)),
          session_(node_, agent_instance_id_, controller_client_) {}

    ~CpuAgentHarness() { (void)Stop(); }

    CpuAgentHarness(const CpuAgentHarness &) = delete;
    CpuAgentHarness &operator=(const CpuAgentHarness &) = delete;

    [[nodiscard]] bool Start() {
        if (started_ || unix_now_ms_ == nullptr || !controller_client_.ready()) {
            return false;
        }

        TaskResultOutboxOptions outbox_options;
        outbox_options.state_directory = state_directory_;
        outbox_options.retry_interval = 10ms;
        outbox_ = std::make_unique<DurableTaskResultOutbox>(
            controller_client_, std::move(outbox_options));
        if (!outbox_->Start()) {
            outbox_.reset();
            return false;
        }

        LocalProcessExecutorOptions executor_options;
        executor_options.workspace_root = workspace_;
        executor_options.executable_roots.push_back(executable_.parent_path());
        executor_options.termination_grace = 100ms;
        executor_options.reap_interval = 5ms;
        executor_options.task_isolator = &task_isolator_;
        executor_options.unix_now_ms =
            [unix_now_ms = unix_now_ms_]() { return unix_now_ms->load(); };
        executor_options.exit_observer =
            [this](const drex::agent::ProcessExitEvent &event) {
                std::string error;
                const bool persisted = outbox_->Enqueue(event, &error);
                if (!persisted) {
                    std::cerr << "outbox enqueue failed for " << node_.node_id
                              << ": " << error << '\n';
                }
                return persisted;
            };
        executor_ = std::make_unique<LocalProcessExecutor>(
            node_, std::move(executor_options));

        NodeCommandProcessorOptions processor_options;
        processor_options.node_id = node_.node_id;
        processor_options.agent_instance_id = agent_instance_id_;
        processor_options.poll_wait_timeout_ms = 20;
        processor_ = std::make_unique<NodeCommandProcessor>(
            std::move(processor_options), controller_client_, *executor_);
        if (session_.Step().kind != AgentStepKind::kRegistered) {
            processor_.reset();
            executor_.reset();
            outbox_->Stop();
            outbox_.reset();
            return false;
        }
        started_ = true;
        return true;
    }

    [[nodiscard]] bool Stop() {
        if (!started_) {
            return true;
        }
        processor_.reset();
        executor_.reset();
        const bool drained = WaitForEmptyOutbox();
        outbox_->Stop();
        outbox_.reset();
        started_ = false;
        return drained;
    }

    [[nodiscard]] bool ProcessOneBatch() {
        if (!started_) {
            return false;
        }
        const auto result = processor_->Step();
        return result.kind == NodeCommandStepKind::kProcessed &&
               result.acknowledged_commands != 0;
    }

    [[nodiscard]] bool Heartbeat() {
        return session_.Step().kind == AgentStepKind::kHeartbeatSent;
    }

    [[nodiscard]] bool WaitForEmptyOutbox() const {
        if (outbox_ == nullptr) {
            return true;
        }
        const auto deadline = std::chrono::steady_clock::now() + 3s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (outbox_->Snapshot().pending_results == 0) {
                return true;
            }
            std::this_thread::sleep_for(5ms);
        }
        return outbox_->Snapshot().pending_results == 0;
    }

    [[nodiscard]] std::size_t isolation_request_count() const {
        return task_isolator_.requests.size();
    }

  private:
    NodeDescriptor node_;
    std::string agent_instance_id_;
    fs::path workspace_;
    fs::path executable_;
    fs::path state_directory_;
    std::atomic<std::int64_t> *unix_now_ms_{nullptr};
    BrpcControllerClient controller_client_;
    AgentSession session_;
    drex::test::TestTaskIsolator task_isolator_;
    std::unique_ptr<DurableTaskResultOutbox> outbox_;
    std::unique_ptr<LocalProcessExecutor> executor_;
    std::unique_ptr<NodeCommandProcessor> processor_;
    bool started_{false};
};

api::SubmitTaskRequest MakeTask(const std::string &task_id,
                                const fs::path &executable,
                                const fs::path &workspace,
                                std::string child_mode,
                                std::int64_t lease_duration_ms) {
    api::SubmitTaskRequest request;
    request.set_lease_duration_ms(lease_duration_ms);
    auto *task = request.mutable_task();
    task->set_task_id(task_id);
    task->mutable_resources()->set_cpu_core_count(1);
    task->mutable_resources()->set_memory_bytes(1'024);
    task->mutable_process()->add_argv(executable.string());
    task->mutable_process()->add_argv(std::move(child_mode));
    task->mutable_process()->set_working_directory(workspace.string());
    return request;
}

bool Submit(api::ControllerService_Stub *stub,
            const api::SubmitTaskRequest &request,
            api::TaskRecord *task_record) {
    api::SubmitTaskResponse response;
    brpc::Controller rpc;
    stub->SubmitTask(&rpc, &request, &response, nullptr);
    if (rpc.Failed() || response.task().state() != api::TASK_STATE_ALLOCATED) {
        return false;
    }
    *task_record = std::move(*response.mutable_task());
    return true;
}

bool Cancel(api::ControllerService_Stub *stub, const std::string &task_id) {
    api::CancelTaskRequest request;
    request.set_task_id(task_id);
    api::CancelTaskResponse response;
    brpc::Controller rpc;
    stub->CancelTask(&rpc, &request, &response, nullptr);
    return !rpc.Failed() &&
           response.task().state() == api::TASK_STATE_CANCELING;
}

ControllerServiceClock MakeClock(
    const std::atomic<std::int64_t> *monotonic_now_ms,
    const std::atomic<std::int64_t> *unix_now_ms) {
    ControllerServiceClock clock;
    clock.monotonic_now = [monotonic_now_ms]() {
        return TimePoint{} +
               std::chrono::milliseconds(monotonic_now_ms->load());
    };
    clock.unix_now_ms =
        [unix_now_ms]() { return unix_now_ms->load(); };
    return clock;
}

bool TestMultiNodeCpuExecution(const fs::path &self) {
    TemporaryDirectory temporary;
    if (!Expect(temporary.valid(),
                "multi-node acceptance workspace should be created")) {
        return false;
    }

    constexpr std::int64_t kInitialUnixTime = 1'700'000'000'000;
    std::atomic<std::int64_t> monotonic_now_ms{0};
    std::atomic<std::int64_t> unix_now_ms{kInitialUnixTime};
    ResourceController controller;
    ControllerServiceImpl service(
        controller, MakeClock(&monotonic_now_ms, &unix_now_ms));
    brpc::Server server;
    bool ok = Expect(server.AddService(&service,
                                       brpc::SERVER_DOESNT_OWN_SERVICE) == 0,
                     "multi-node Controller service should register");
    brpc::ServerOptions server_options;
    ok &= Expect(server.Start("127.0.0.1", brpc::PortRange(60'001, 64'000),
                              &server_options) == 0,
                 "multi-node Controller should listen on loopback");
    if (!ok) {
        return false;
    }

    const std::string controller_address =
        "127.0.0.1:" + std::to_string(server.listen_address().port);
    brpc::ChannelOptions channel_options;
    channel_options.protocol = "baidu_std";
    channel_options.timeout_ms = 2'000;
    brpc::Channel channel;
    ok &= Expect(channel.Init(controller_address.c_str(), "",
                              &channel_options) == 0,
                 "remote Client should connect to the central Controller");
    api::ControllerService_Stub stub(&channel);

    const NodeDescriptor node_a =
        MakeCpuNode("cpu-node-a", "10.0.0.11:8063", 2);
    const NodeDescriptor node_b =
        MakeCpuNode("cpu-node-b", "10.0.0.12:8063", 8);
    CpuAgentHarnessOptions agent_a_options;
    agent_a_options.node = node_a;
    agent_a_options.agent_instance_id = "cpu-agent-a";
    agent_a_options.controller_address = controller_address;
    agent_a_options.workspace = temporary.path();
    agent_a_options.executable = self;
    agent_a_options.state_directory = temporary.path() / "state-a";
    agent_a_options.unix_now_ms = &unix_now_ms;
    CpuAgentHarness agent_a(std::move(agent_a_options));

    CpuAgentHarnessOptions agent_b_options;
    agent_b_options.node = node_b;
    agent_b_options.agent_instance_id = "cpu-agent-b";
    agent_b_options.controller_address = controller_address;
    agent_b_options.workspace = temporary.path();
    agent_b_options.executable = self;
    agent_b_options.state_directory = temporary.path() / "state-b";
    agent_b_options.unix_now_ms = &unix_now_ms;
    CpuAgentHarness agent_b(std::move(agent_b_options));
    ok &= Expect(agent_a.Start() && agent_b.Start(),
                 "two independent CPU Agents should register and initialize");

    api::TaskRecord task_a;
    api::TaskRecord task_b;
    if (ok) {
        ok &= Expect(Submit(&stub,
                            MakeTask("multi-hold-a", self, temporary.path(),
                                     "--child-wait", 500),
                            &task_a),
                     "first remote CPU task should allocate");
        ok &= Expect(Submit(&stub,
                            MakeTask("multi-hold-b", self, temporary.path(),
                                     "--child-wait", 500),
                            &task_b),
                     "second remote CPU task should allocate");
        ok &= Expect(task_a.allocation().node_id() == "cpu-node-a" &&
                         task_a.allocation().cpu_core_ids_size() == 1 &&
                         task_a.allocation().cpu_core_ids(0) == 2 &&
                         task_b.allocation().node_id() == "cpu-node-b" &&
                         task_b.allocation().cpu_core_ids_size() == 1 &&
                         task_b.allocation().cpu_core_ids(0) == 8,
                     "Controller capacity should distribute concurrent work across both nodes");
        ok &= Expect(agent_a.ProcessOneBatch() && agent_b.ProcessOneBatch(),
                     "each Agent should pull only its own launch command");
        ok &= Expect(WaitForTaskState(&controller, "multi-hold-a",
                                      TaskState::kRunning) &&
                         WaitForTaskState(&controller, "multi-hold-b",
                                          TaskState::kRunning),
                     "both device-node processes should run concurrently");
    }

    if (ok) {
        ok &= Expect(Cancel(&stub, "multi-hold-a") &&
                         agent_a.ProcessOneBatch(),
                     "remote cancellation should route to the owning Agent");
        ok &= Expect(WaitForTaskState(&controller, "multi-hold-a",
                                      TaskState::kCanceled),
                     "the first node should close its canceled task");

        monotonic_now_ms.store(600);
        ok &= Expect(agent_a.Heartbeat(),
                     "the surviving Agent should refresh its own liveness");
        const TimePoint advanced_now = TimePoint{} + 600ms;
        ok &= Expect(controller.MarkStaleNodes(advanced_now, 100ms) == 1,
                     "only the silent Agent should become stale");
        ok &= Expect(controller.ExpireLeases(advanced_now) == 1,
                     "the silent node's expired lease should release capacity");
        unix_now_ms.store(kInitialUnixTime + 600);
        ok &= Expect(WaitForTaskState(&controller, "multi-hold-b",
                                      TaskState::kExpired) &&
                         agent_b.WaitForEmptyOutbox(),
                     "the old Agent should stop local work and reconcile the expired result");
        const auto healthy_a = controller.GetNode("cpu-node-a");
        const auto stale_b = controller.GetNode("cpu-node-b");
        ok &= Expect(healthy_a.has_value() &&
                         healthy_a->health == NodeHealth::kHealthy &&
                         stale_b.has_value() &&
                         stale_b->health == NodeHealth::kStale &&
                         stale_b->used_cpu_core_count == 0 &&
                         stale_b->used_memory_bytes == 0,
                     "stale-node recovery should preserve health and accounting boundaries");
    }

    std::unique_ptr<CpuAgentHarness> replacement_b;
    if (ok) {
        CpuAgentHarnessOptions replacement_options;
        replacement_options.node = node_b;
        replacement_options.agent_instance_id = "cpu-agent-b-restarted";
        replacement_options.controller_address = controller_address;
        replacement_options.workspace = temporary.path();
        replacement_options.executable = self;
        replacement_options.state_directory =
            temporary.path() / "state-b-restarted";
        replacement_options.unix_now_ms = &unix_now_ms;
        replacement_b = std::make_unique<CpuAgentHarness>(
            std::move(replacement_options));
        ok &= Expect(replacement_b->Start(),
                     "a new Agent instance should take over the stale idle node");
        const auto recovered = controller.GetNode("cpu-node-b");
        ok &= Expect(recovered.has_value() &&
                         recovered->health == NodeHealth::kHealthy &&
                         recovered->agent_instance_id ==
                             "cpu-agent-b-restarted",
                     "Controller should fence the old instance and record the replacement");
    }

    if (ok) {
        api::TaskRecord recovery_a;
        api::TaskRecord recovery_b;
        ok &= Expect(Submit(&stub,
                            MakeTask("recovery-hold-a", self,
                                     temporary.path(), "--child-wait", 5'000),
                            &recovery_a) &&
                         recovery_a.allocation().node_id() == "cpu-node-a" &&
                         agent_a.ProcessOneBatch(),
                     "healthy first node should accept post-failure work");
        ok &= Expect(Submit(&stub,
                            MakeTask("recovery-success-b", self,
                                     temporary.path(), "--child-success",
                                     5'000),
                            &recovery_b) &&
                         recovery_b.allocation().node_id() == "cpu-node-b" &&
                         replacement_b->ProcessOneBatch(),
                     "replacement Agent should execute newly allocated work");
        ok &= Expect(WaitForTaskState(&controller, "recovery-success-b",
                                      TaskState::kSucceeded),
                     "replacement-node task should complete through the full result loop");
        ok &= Expect(Cancel(&stub, "recovery-hold-a") &&
                         agent_a.ProcessOneBatch() &&
                         WaitForTaskState(&controller, "recovery-hold-a",
                                          TaskState::kCanceled),
                     "post-recovery cleanup should release the surviving node");
    }

    if (replacement_b != nullptr) {
        ok &= Expect(replacement_b->Stop(),
                     "replacement Agent result outbox should drain");
    }
    ok &= Expect(agent_b.Stop(), "old Agent result outbox should drain");
    ok &= Expect(agent_a.Stop(), "surviving Agent result outbox should drain");
    ok &= Expect(agent_a.isolation_request_count() == 2 &&
                     agent_b.isolation_request_count() == 1 &&
                     replacement_b != nullptr &&
                     replacement_b->isolation_request_count() == 1,
                 "every task launched on every Agent instance should cross isolation");

    const auto final_a = controller.GetNode("cpu-node-a");
    const auto final_b = controller.GetNode("cpu-node-b");
    ok &= Expect(final_a.has_value() && final_b.has_value() &&
                     final_a->used_cpu_core_count == 0 &&
                     final_a->used_memory_bytes == 0 &&
                     final_b->used_cpu_core_count == 0 &&
                     final_b->used_memory_bytes == 0,
                 "multi-node acceptance should finish with all capacity released");

    server.Stop(0);
    server.Join();
    return ok;
}

int RunChild(std::string_view mode) {
    if (mode == "--child-success") {
        return 0;
    }
    if (mode == "--child-wait") {
        while (true) {
            pause();
        }
    }
    return 20;
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 2) {
        return RunChild(argv[1]);
    }
    std::error_code error;
    const fs::path self = fs::canonical("/proc/self/exe", error);
    if (Expect(!error, "multi-node test executable should resolve") &&
        TestMultiNodeCpuExecution(self)) {
        std::cout << "multi_node_execution_test: PASS\n";
        return 0;
    }
    return 1;
}
