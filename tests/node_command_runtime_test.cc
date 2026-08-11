#include "agent/agent_runtime.h"
#include "agent/controller_client.h"
#include "agent/node_command_runtime.h"
#include "controller/controller_service.h"

#include "common/control_limits.h"

#include "drex/control/v1/controller.pb.h"

#include <brpc/channel.h>
#include <brpc/controller.h>
#include <brpc/server.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace api = ::drex::control::v1;
using namespace std::chrono_literals;
using drex::agent::AgentHeartbeat;
using drex::agent::AgentSession;
using drex::agent::AgentStepKind;
using drex::agent::BrpcControllerClient;
using drex::agent::BrpcControllerClientOptions;
using drex::agent::CommandExecutionResult;
using drex::agent::ControllerCallResult;
using drex::agent::ControllerClient;
using drex::agent::NodeCommandAcknowledgement;
using drex::agent::NodeCommandExecutor;
using drex::agent::NodeCommandPollRequest;
using drex::agent::NodeCommandPollResult;
using drex::agent::NodeCommandProcessor;
using drex::agent::NodeCommandProcessorOptions;
using drex::agent::NodeCommandRuntime;
using drex::agent::NodeCommandRuntimeOptions;
using drex::agent::NodeCommandRuntimeState;
using drex::agent::NodeCommandStepKind;
using drex::agent::TaskStateReport;
using drex::controller::ControllerServiceClock;
using drex::controller::ControllerServiceImpl;
using drex::controller::ResourceController;
using drex::controller::TaskState;
using drex::controller::TimePoint;
using drex::resource::ComputeKind;
using drex::resource::ComputeResourceDescriptor;
using drex::resource::ComputeTier;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.substr(value.size() - suffix.size()) == suffix;
}

api::NodeCommand MakeLaunchCommand() {
    api::NodeCommand command;
    command.set_command_id("command-launch-allocation-1-1");
    command.set_sequence(1);
    command.set_node_id("node-a");
    command.set_agent_instance_id("instance-a");
    auto *allocation = command.mutable_launch_task()->mutable_allocation();
    allocation->set_allocation_id("allocation-1");
    allocation->set_task_id("task-a");
    allocation->set_node_id("node-a");
    allocation->mutable_lease()->set_generation(1);
    command.mutable_launch_task()->mutable_process()->add_argv("/bin/true");
    command.mutable_launch_task()->mutable_process()->set_working_directory("/tmp");
    return command;
}

api::NodeCommand MakeCancelCommand() {
    api::NodeCommand command;
    command.set_command_id("command-cancel-allocation-1-1");
    command.set_sequence(2);
    command.set_node_id("node-a");
    command.set_agent_instance_id("instance-a");
    auto *cancellation = command.mutable_cancel_task();
    cancellation->set_task_id("task-a");
    cancellation->set_allocation_id("allocation-1");
    cancellation->set_lease_generation(1);
    return command;
}

api::NodeCommand MakeComputeShareUpdateCommand() {
    api::NodeCommand command;
    command.set_command_id("command-share-allocation-1-7");
    command.set_sequence(3);
    command.set_node_id("node-a");
    command.set_agent_instance_id("instance-a");
    auto *update = command.mutable_update_compute_share();
    update->set_task_id("task-a");
    update->set_allocation_id("allocation-1");
    update->set_lease_generation(1);
    update->set_revision(7);
    update->set_resource_id("gpu-0");
    update->set_utilization_percent(75);
    return command;
}

class ScriptedControllerClient final : public ControllerClient {
  public:
    ControllerCallResult RegisterNode(const NodeDescriptor &, const std::string &,
                                      std::uint64_t,
                                      const drex::agent::AgentAdmissionStatus &) override {
        return ControllerCallResult::Success();
    }

    ControllerCallResult Heartbeat(const AgentHeartbeat &) override {
        return ControllerCallResult::Success();
    }

    NodeCommandPollResult PollNodeCommands(
        const NodeCommandPollRequest &request) override {
        polls.push_back(request);
        if (poll_results.empty()) {
            return {ControllerCallResult::Success(), {}};
        }
        NodeCommandPollResult result = std::move(poll_results.front());
        poll_results.pop_front();
        return result;
    }

    ControllerCallResult AckNodeCommand(
        const NodeCommandAcknowledgement &acknowledgement) override {
        acknowledgements.push_back(acknowledgement);
        if (ack_results.empty()) {
            return ControllerCallResult::Success();
        }
        ControllerCallResult result = std::move(ack_results.front());
        ack_results.pop_front();
        return result;
    }

    ControllerCallResult ReportTaskState(const TaskStateReport &) override {
        return ControllerCallResult::Success();
    }

    drex::agent::LeaseRenewalResult RenewLease(
        const drex::agent::LeaseRenewalRequest &) override {
        return {ControllerCallResult::Success(), 1, 30s};
    }

    std::deque<NodeCommandPollResult> poll_results;
    std::deque<ControllerCallResult> ack_results;
    std::vector<NodeCommandPollRequest> polls;
    std::vector<NodeCommandAcknowledgement> acknowledgements;
};

class ScriptedExecutor final : public NodeCommandExecutor {
  public:
    CommandExecutionResult Launch(const api::LaunchTaskCommand &launch) override {
        launched_allocations.push_back(launch.allocation().allocation_id());
        if (launch_results.empty()) {
            return CommandExecutionResult::Applied("launch applied");
        }
        CommandExecutionResult result = std::move(launch_results.front());
        launch_results.pop_front();
        return result;
    }

    CommandExecutionResult Cancel(
        const api::CancelTaskCommand &cancellation) override {
        canceled_allocations.push_back(cancellation.allocation_id());
        if (cancel_results.empty()) {
            return CommandExecutionResult::Applied("cancel applied");
        }
        CommandExecutionResult result = std::move(cancel_results.front());
        cancel_results.pop_front();
        return result;
    }

    CommandExecutionResult UpdateComputeShare(
        const api::UpdateTaskComputeShareCommand &update) override {
        compute_share_updates.push_back(update);
        if (update_results.empty()) {
            return CommandExecutionResult::Applied("share update applied");
        }
        CommandExecutionResult result = std::move(update_results.front());
        update_results.pop_front();
        return result;
    }

    std::deque<CommandExecutionResult> launch_results;
    std::deque<CommandExecutionResult> cancel_results;
    std::deque<CommandExecutionResult> update_results;
    std::vector<std::string> launched_allocations;
    std::vector<std::string> canceled_allocations;
    std::vector<api::UpdateTaskComputeShareCommand> compute_share_updates;
};

bool TestExecutionAndAcknowledgementRetries() {
    ScriptedControllerClient client;
    ScriptedExecutor executor;
    const api::NodeCommand launch = MakeLaunchCommand();
    const api::NodeCommand cancel = MakeCancelCommand();
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {launch}});
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {cancel}});
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {cancel}});
    client.ack_results.push_back(
        ControllerCallResult::Failure(api::ERROR_CODE_INTERNAL,
                                      "Controller acknowledgement is uncertain"));
    client.ack_results.push_back(ControllerCallResult::Success());
    client.ack_results.push_back(ControllerCallResult::Failure(
        api::ERROR_CODE_FAILED_PRECONDITION, "cancellation remains pending"));
    client.ack_results.push_back(ControllerCallResult::Success());
    executor.cancel_results.push_back(
        CommandExecutionResult::Rejected("process is still stopping"));
    executor.cancel_results.push_back(
        CommandExecutionResult::Applied("process stopped"));

    NodeCommandProcessorOptions options;
    options.node_id = "node-a";
    options.agent_instance_id = "instance-a";
    options.poll_wait_timeout_ms = 0;
    NodeCommandProcessor processor(std::move(options), client, executor);

    bool ok = true;
    const auto first_launch = processor.Step();
    ok &= Expect(first_launch.kind == NodeCommandStepKind::kRetry &&
                     executor.launched_allocations.size() == 1,
                 "failed launch acknowledgement should retain one execution result");
    const auto repeated_launch = processor.Step();
    ok &= Expect(repeated_launch.kind == NodeCommandStepKind::kProcessed &&
                     executor.launched_allocations.size() == 1,
                 "retry step should acknowledge the cached launch without executing twice");

    const auto rejected_cancel = processor.Step();
    ok &= Expect(rejected_cancel.kind == NodeCommandStepKind::kRetry &&
                     executor.canceled_allocations.size() == 1 &&
                     client.acknowledgements.at(2).result ==
                         api::NODE_COMMAND_RESULT_REJECTED,
                 "rejected cancellation should remain retryable");
    const auto repeated_cancel = processor.Step();
    ok &= Expect(repeated_cancel.kind == NodeCommandStepKind::kProcessed &&
                     executor.canceled_allocations.size() == 2 &&
                     client.acknowledgements.at(3).result ==
                         api::NODE_COMMAND_RESULT_APPLIED,
                 "redelivered cancellation should invoke the executor again and then apply");
    ok &= Expect(client.polls.size() == 3 &&
                     client.polls.front().max_commands == 4 &&
                     client.acknowledgements.at(0).command_id == launch.command_id() &&
                     client.acknowledgements.at(1).sequence == launch.sequence(),
                 "processor should preserve poll bounds and command identity across retries");
    return ok;
}

bool TestRetryableLaunchIsNotAcknowledged() {
    ScriptedControllerClient client;
    ScriptedExecutor executor;
    const api::NodeCommand launch = MakeLaunchCommand();
    api::NodeCommand cancel = MakeCancelCommand();
    cancel.set_command_id("command-cancel-allocation-2-1");
    cancel.mutable_cancel_task()->set_task_id("task-b");
    cancel.mutable_cancel_task()->set_allocation_id("allocation-2");
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {launch, cancel}});
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {launch}});
    executor.launch_results.push_back(
        CommandExecutionResult::Retryable("scheduling backend is unavailable"));
    executor.launch_results.push_back(
        CommandExecutionResult::Applied("launch applied after recovery"));

    NodeCommandProcessorOptions options;
    options.node_id = "node-a";
    options.agent_instance_id = "instance-a";
    options.poll_wait_timeout_ms = 0;
    NodeCommandProcessor processor(std::move(options), client, executor);

    const auto unavailable = processor.Step();
    bool ok = true;
    ok &= Expect(unavailable.kind == NodeCommandStepKind::kRetry &&
                     unavailable.call.error_code ==
                         api::ERROR_CODE_RETRY_LATER &&
                     unavailable.acknowledged_commands == 1 &&
                     client.acknowledgements.size() == 1 &&
                     client.acknowledgements.front().command_id ==
                         cancel.command_id() &&
                     executor.canceled_allocations.size() == 1,
                 "retryable launch must remain unacknowledged without blocking later commands");

    const auto recovered = processor.Step();
    ok &= Expect(recovered.kind == NodeCommandStepKind::kProcessed &&
                     executor.launched_allocations.size() == 2 &&
                     client.acknowledgements.size() == 2 &&
                     client.acknowledgements.back().result ==
                         api::NODE_COMMAND_RESULT_APPLIED,
                 "redelivered launch should execute and acknowledge after recovery");
    return ok;
}

bool TestAcknowledgementDiagnosticIsBounded() {
    ScriptedControllerClient client;
    ScriptedExecutor executor;
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {MakeLaunchCommand()}});
    executor.launch_results.push_back(CommandExecutionResult::Applied(
        std::string(drex::control_limits::kMaximumDiagnosticBytes + 1'024,
                    'x')));

    NodeCommandProcessorOptions options;
    options.node_id = "node-a";
    options.agent_instance_id = "instance-a";
    options.poll_wait_timeout_ms = 0;
    NodeCommandProcessor processor(std::move(options), client, executor);

    const auto result = processor.Step();
    constexpr std::string_view marker = "... [truncated]";
    return Expect(
        result.kind == NodeCommandStepKind::kProcessed &&
            client.acknowledgements.size() == 1 &&
            client.acknowledgements.front().message.size() ==
                drex::control_limits::kMaximumDiagnosticBytes &&
            EndsWith(client.acknowledgements.front().message, marker),
        "Agent command acknowledgements should bound executor diagnostics");
}

bool TestComputeShareUpdateDispatchAndRetry() {
    ScriptedControllerClient client;
    ScriptedExecutor executor;
    const api::NodeCommand update = MakeComputeShareUpdateCommand();
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {update}});
    client.poll_results.push_back(
        {ControllerCallResult::Success(), {update}});
    executor.update_results.push_back(
        CommandExecutionResult::Retryable("XSched is recovering"));
    executor.update_results.push_back(
        CommandExecutionResult::Applied("XSched queues updated"));

    NodeCommandProcessorOptions options;
    options.node_id = "node-a";
    options.agent_instance_id = "instance-a";
    options.poll_wait_timeout_ms = 0;
    NodeCommandProcessor processor(std::move(options), client, executor);

    const auto unavailable = processor.Step();
    bool ok = Expect(
        unavailable.kind == NodeCommandStepKind::kRetry &&
            client.acknowledgements.empty() &&
            executor.compute_share_updates.size() == 1,
        "retryable share update should remain unacknowledged");
    const auto applied = processor.Step();
    ok &= Expect(
        applied.kind == NodeCommandStepKind::kProcessed &&
            executor.compute_share_updates.size() == 2 &&
            client.acknowledgements.size() == 1 &&
            client.acknowledgements.front().result ==
                api::NODE_COMMAND_RESULT_APPLIED &&
            client.acknowledgements.front().command_id == update.command_id(),
        "redelivered share update should be applied and acknowledged");
    if (!executor.compute_share_updates.empty()) {
        const auto &delivered = executor.compute_share_updates.back();
        ok &= Expect(delivered.task_id() == "task-a" &&
                         delivered.allocation_id() == "allocation-1" &&
                         delivered.lease_generation() == 1 &&
                         delivered.revision() == 7 &&
                         delivered.resource_id() == "gpu-0" &&
                         delivered.utilization_percent() == 75,
                     "Agent should preserve the complete runtime-share command");
    }
    return ok;
}

NodeDescriptor MakeNode() {
    NodeDescriptor node;
    node.node_id = "remote-node";
    node.endpoint = "10.0.0.11:8063";
    node.accepts_tasks = true;
    node.cpu_core_count = 8;
    node.memory_bytes = 64ULL * 1'024ULL;

    ComputeResourceDescriptor gpu;
    gpu.resource_id = "gpu-0";
    gpu.kind = ComputeKind::kGpu;
    gpu.vendor = "NVIDIA";
    gpu.model = "simulated-gpu";
    gpu.profile = "gpu-medium";
    gpu.tier = ComputeTier::kMedium;
    gpu.capacity.memory_bytes = 16ULL * 1'024ULL;
    gpu.capacity.compute_units = 80;
    gpu.capacity.utilization_percent = 100;
    node.compute_resources.push_back(std::move(gpu));
    return node;
}

api::SubmitTaskRequest MakeSubmitRequest() {
    api::SubmitTaskRequest request;
    request.set_lease_duration_ms(30'000);
    auto *task = request.mutable_task();
    task->set_task_id("remote-task");
    task->mutable_process()->add_argv("/bin/true");
    task->mutable_process()->set_working_directory("/tmp");
    task->mutable_resources()->set_cpu_core_count(1);
    task->mutable_resources()->set_memory_bytes(1'024);
    auto *compute = task->mutable_resources()->add_compute_resources();
    compute->set_kind(api::COMPUTE_KIND_GPU);
    compute->set_profile("gpu-medium");
    compute->set_minimum_tier(api::COMPUTE_TIER_MEDIUM);
    compute->set_count(1);
    compute->set_memory_bytes(1'024);
    compute->set_compute_units(1);
    compute->set_utilization_percent(50);
    return request;
}

ControllerServiceClock MakeClock(TimePoint *monotonic_now,
                                 std::int64_t *unix_now_ms) {
    ControllerServiceClock clock;
    clock.monotonic_now = [monotonic_now]() { return *monotonic_now; };
    clock.unix_now_ms = [unix_now_ms]() { return *unix_now_ms; };
    return clock;
}

class RecordingExecutor final : public NodeCommandExecutor {
  public:
    CommandExecutionResult Launch(const api::LaunchTaskCommand &launch) override {
        std::lock_guard<std::mutex> lock(mutex_);
        launched_task_ids_.push_back(launch.allocation().task_id());
        return CommandExecutionResult::Applied("fake process started");
    }

    CommandExecutionResult Cancel(
        const api::CancelTaskCommand &cancellation) override {
        std::lock_guard<std::mutex> lock(mutex_);
        canceled_task_ids_.push_back(cancellation.task_id());
        return CommandExecutionResult::Applied("fake process stopped");
    }

    [[nodiscard]] std::size_t launch_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return launched_task_ids_.size();
    }

    [[nodiscard]] std::size_t cancel_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return canceled_task_ids_.size();
    }

  private:
    mutable std::mutex mutex_;
    std::vector<std::string> launched_task_ids_;
    std::vector<std::string> canceled_task_ids_;
};

bool TestRemoteCommandRuntimeEndToEnd() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(controller,
                                  MakeClock(&monotonic_now, &unix_now_ms));
    brpc::Server server;
    if (!Expect(server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) == 0,
                "Controller command service should register with bRPC")) {
        return false;
    }
    brpc::ServerOptions server_options;
    if (!Expect(server.Start("127.0.0.1", brpc::PortRange(45'001, 50'000),
                             &server_options) == 0,
                "Controller should listen for a remote Agent command client")) {
        return false;
    }

    BrpcControllerClientOptions client_options;
    client_options.controller_address =
        "127.0.0.1:" + std::to_string(server.listen_address().port);
    client_options.timeout_ms = 1'000;
    BrpcControllerClient client(client_options);
    AgentSession session(MakeNode(), "remote-instance", client);
    bool ok = Expect(client.ready() &&
                         session.Step().kind == AgentStepKind::kRegistered,
                     "remote Agent should register before polling commands");

    brpc::ChannelOptions channel_options;
    channel_options.protocol = "baidu_std";
    channel_options.timeout_ms = 1'000;
    brpc::Channel channel;
    const std::string controller_address =
        "127.0.0.1:" + std::to_string(server.listen_address().port);
    ok &= Expect(channel.Init(controller_address.c_str(), "", &channel_options) == 0,
                 "remote Client should connect independently to the Controller");

    api::ControllerService_Stub stub(&channel);
    api::SubmitTaskRequest submit = MakeSubmitRequest();
    api::SubmitTaskResponse submit_response;
    brpc::Controller submit_rpc;
    stub.SubmitTask(&submit_rpc, &submit, &submit_response, nullptr);
    ok &= Expect(!submit_rpc.Failed() &&
                     submit_response.task().state() == api::TASK_STATE_ALLOCATED,
                 "remote Client submission should create a command for the device Agent");

    RecordingExecutor executor;
    NodeCommandProcessorOptions processor_options;
    processor_options.node_id = "remote-node";
    processor_options.agent_instance_id = "remote-instance";
    processor_options.poll_wait_timeout_ms = 50;
    NodeCommandProcessor processor(std::move(processor_options), client, executor);
    NodeCommandRuntimeOptions runtime_options;
    runtime_options.retry_interval = 10ms;
    runtime_options.idle_interval = 5ms;
    std::mutex observer_mutex;
    std::condition_variable observer_wakeup;
    std::size_t acknowledged = 0;
    NodeCommandRuntime runtime(
        processor, runtime_options, [&](const auto &result) {
            {
                std::lock_guard<std::mutex> lock(observer_mutex);
                acknowledged += result.acknowledged_commands;
            }
            observer_wakeup.notify_one();
        });
    ok &= Expect(runtime.Start(), "Agent command runtime should start");
    {
        std::unique_lock<std::mutex> lock(observer_mutex);
        ok &= Expect(observer_wakeup.wait_for(
                         lock, 2s, [&]() { return acknowledged >= 1; }),
                     "Agent should pull, execute, and acknowledge the launch command");
    }
    const auto running_task = controller.GetTask("remote-task");
    ok &= Expect(executor.launch_count() == 1 && running_task.has_value() &&
                     running_task->state == TaskState::kRunning,
                 "launch acknowledgement should move the remote task to running");

    api::CancelTaskRequest cancel;
    cancel.set_task_id("remote-task");
    api::CancelTaskResponse cancel_response;
    brpc::Controller cancel_rpc;
    stub.CancelTask(&cancel_rpc, &cancel, &cancel_response, nullptr);
    ok &= Expect(!cancel_rpc.Failed(),
                 "remote Client should request cancellation through the Controller");
    {
        std::unique_lock<std::mutex> lock(observer_mutex);
        ok &= Expect(observer_wakeup.wait_for(
                         lock, 2s, [&]() { return acknowledged >= 2; }),
                     "Agent should pull and acknowledge the cancellation command");
    }
    runtime.Stop();
    ok &= Expect(executor.cancel_count() == 1 &&
                     runtime.Snapshot().state == NodeCommandRuntimeState::kStopped &&
                     runtime.Snapshot().acknowledged_commands == 2,
                 "command runtime should stop cleanly after the remote lifecycle completes");

    server.Stop(0);
    server.Join();
    return ok;
}

} // namespace

int main() {
    const bool ok = TestExecutionAndAcknowledgementRetries() &&
                    TestRetryableLaunchIsNotAcknowledged() &&
                    TestAcknowledgementDiagnosticIsBounded() &&
                    TestComputeShareUpdateDispatchAndRetry() &&
                    TestRemoteCommandRuntimeEndToEnd();
    if (ok) {
        std::cout << "node_command_runtime_test: PASS\n";
        return 0;
    }
    return 1;
}
