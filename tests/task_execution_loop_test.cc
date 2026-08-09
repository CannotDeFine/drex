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

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <unistd.h>

namespace {

namespace api = ::drex::control::v1;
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
using drex::controller::ControllerServiceImpl;
using drex::controller::ResourceController;
using drex::controller::TaskState;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

NodeDescriptor MakeCpuNode() {
    NodeDescriptor node;
    node.node_id = "loop-node";
    node.endpoint = "127.0.0.1:8063";
    node.accepts_tasks = true;
    node.cpu_core_count = 4;
    node.memory_bytes = 64ULL * 1'024ULL;
    return node;
}

api::SubmitTaskRequest MakeTask(const std::string &task_id,
                                const std::filesystem::path &executable,
                                const std::filesystem::path &workspace,
                                std::string child_mode) {
    api::SubmitTaskRequest request;
    request.set_lease_duration_ms(10'000);
    auto *task = request.mutable_task();
    task->set_task_id(task_id);
    task->mutable_resources()->set_cpu_core_count(1);
    task->mutable_resources()->set_memory_bytes(1'024);
    task->mutable_process()->add_argv(executable.string());
    task->mutable_process()->add_argv(std::move(child_mode));
    task->mutable_process()->set_working_directory(workspace.string());
    return request;
}

bool WaitForTaskState(ResourceController *controller, const std::string &task_id,
                      TaskState expected) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto task = controller->GetTask(task_id);
        if (task.has_value() && task->state == expected &&
            !task->allocation.has_value()) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

bool WaitForEmptyOutbox(DurableTaskResultOutbox *outbox) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (outbox->Snapshot().pending_results == 0) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return outbox->Snapshot().pending_results == 0;
}

bool Submit(api::ControllerService_Stub *stub,
            const api::SubmitTaskRequest &request) {
    api::SubmitTaskResponse response;
    brpc::Controller rpc;
    stub->SubmitTask(&rpc, &request, &response, nullptr);
    return !rpc.Failed() && response.task().state() == api::TASK_STATE_ALLOCATED;
}

bool Cancel(api::ControllerService_Stub *stub, const std::string &task_id) {
    api::CancelTaskRequest request;
    request.set_task_id(task_id);
    api::CancelTaskResponse response;
    brpc::Controller rpc;
    stub->CancelTask(&rpc, &request, &response, nullptr);
    return !rpc.Failed() && response.task().state() == api::TASK_STATE_CANCELING;
}

bool TestCpuTaskExecutionLoop(const std::filesystem::path &self) {
    char directory_template[] = "/tmp/drex-execution-loop.XXXXXX";
    char *created_directory = mkdtemp(directory_template);
    if (!Expect(created_directory != nullptr,
                "execution-loop workspace should be created")) {
        return false;
    }
    const std::filesystem::path workspace(created_directory);
    const std::filesystem::path state_directory = workspace / "agent-state";

    ResourceController controller;
    ControllerServiceImpl service(controller);
    brpc::Server server;
    bool ok = Expect(server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) ==
                         0,
                     "execution-loop Controller service should register");
    brpc::ServerOptions server_options;
    ok &= Expect(server.Start("127.0.0.1", brpc::PortRange(55'001, 60'000),
                              &server_options) == 0,
                 "execution-loop Controller should listen on loopback");
    if (!ok) {
        server.Stop(0);
        server.Join();
        std::error_code cleanup_error;
        std::filesystem::remove_all(workspace, cleanup_error);
        return false;
    }

    BrpcControllerClientOptions client_options;
    client_options.controller_address =
        "127.0.0.1:" + std::to_string(server.listen_address().port);
    client_options.timeout_ms = 2'000;
    BrpcControllerClient client(client_options);
    AgentSession session(MakeCpuNode(), "loop-agent", client);
    ok &= Expect(client.ready() &&
                     session.Step().kind == AgentStepKind::kRegistered,
                 "CPU Agent should register before executing tasks");

    brpc::ChannelOptions channel_options;
    channel_options.protocol = "baidu_std";
    channel_options.timeout_ms = 2'000;
    brpc::Channel channel;
    ok &= Expect(channel.Init(client_options.controller_address.c_str(), "",
                              &channel_options) == 0,
                 "execution-loop Client should connect to Controller");
    api::ControllerService_Stub stub(&channel);

    TaskResultOutboxOptions outbox_options;
    outbox_options.state_directory = state_directory;
    outbox_options.retry_interval = 10ms;
    DurableTaskResultOutbox outbox(client, std::move(outbox_options));
    drex::test::TestTaskIsolator task_isolator;
    ok &= Expect(outbox.Start(), "execution-loop result outbox should start");
    if (ok) {
        LocalProcessExecutorOptions executor_options;
        executor_options.workspace_root = workspace;
        executor_options.executable_roots.push_back(self.parent_path());
        executor_options.termination_grace = 100ms;
        executor_options.reap_interval = 5ms;
        executor_options.task_isolator = &task_isolator;
        executor_options.exit_observer =
            [&outbox](const drex::agent::ProcessExitEvent &event) {
                std::string error;
                const bool persisted = outbox.Enqueue(event, &error);
                if (!persisted) {
                    std::cerr << "outbox enqueue failed: " << error << '\n';
                }
                return persisted;
            };
        LocalProcessExecutor executor(MakeCpuNode(), std::move(executor_options));

        NodeCommandProcessorOptions processor_options;
        processor_options.node_id = "loop-node";
        processor_options.agent_instance_id = "loop-agent";
        processor_options.poll_wait_timeout_ms = 50;
        NodeCommandProcessor processor(std::move(processor_options), client,
                                       executor);

        ok &= Expect(Submit(&stub, MakeTask("loop-success", self, workspace,
                                            "--child-success")),
                     "remote CPU success task should allocate");
        const auto success_step = processor.Step();
        ok &= Expect(success_step.kind == NodeCommandStepKind::kProcessed &&
                         success_step.acknowledged_commands == 1,
                     "Agent should pull, launch, and acknowledge the CPU task");
        ok &= Expect(WaitForTaskState(&controller, "loop-success",
                                      TaskState::kSucceeded),
                     "CPU process exit should reach Controller and release allocation");

        ok &= Expect(Submit(&stub, MakeTask("loop-cancel", self, workspace,
                                            "--child-wait")),
                     "remote cancelable CPU task should allocate");
        ok &= Expect(processor.Step().kind == NodeCommandStepKind::kProcessed,
                     "Agent should launch the cancelable CPU task");
        ok &= Expect(Cancel(&stub, "loop-cancel"),
                     "remote Client should request CPU task cancellation");
        ok &= Expect(processor.Step().kind == NodeCommandStepKind::kProcessed,
                     "Agent should stop and acknowledge the canceled CPU task");
        ok &= Expect(WaitForTaskState(&controller, "loop-cancel",
                                      TaskState::kCanceled),
                     "canceled CPU process should close its Controller lifecycle");

        const auto node = controller.GetNode("loop-node");
        ok &= Expect(node.has_value() && node->used_cpu_core_count == 0 &&
                         node->used_memory_bytes == 0,
                     "closed task lifecycles should return all CPU capacity");
    }
    ok &= Expect(WaitForEmptyOutbox(&outbox),
                 "Controller should acknowledge every durable process result");
    ok &= Expect(task_isolator.requests.size() == 2,
                 "every remotely launched CPU task should cross the isolation boundary");
    outbox.Stop();

    server.Stop(0);
    server.Join();
    std::error_code cleanup_error;
    std::filesystem::remove_all(workspace, cleanup_error);
    ok &= Expect(!cleanup_error,
                 "execution-loop workspace should be removable");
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
    const std::filesystem::path self =
        std::filesystem::canonical("/proc/self/exe", error);
    if (Expect(!error, "execution-loop test executable should resolve") &&
        TestCpuTaskExecutionLoop(self)) {
        std::cout << "task_execution_loop_test: PASS\n";
        return 0;
    }
    return 1;
}
