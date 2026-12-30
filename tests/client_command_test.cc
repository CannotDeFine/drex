#include "client/client_command.h"

#include "common/control_limits.h"
#include "common/diagnostic_text.h"
#include "compute/shape.h"

#include <google/protobuf/struct.pb.h>
#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <cstddef>
#include <deque>
#include <iostream>
#include <sstream>
#include <string>
#include <utility>

namespace {

namespace api = ::drex::control::v1;
using drex::client::ClientCommand;
using drex::client::ClientCommandInput;
using drex::client::ClientCommandKind;
using drex::client::ClientExitCode;
using drex::client::ClientOutputFormat;
using drex::client::ControllerCallStatus;
using drex::client::ControllerClient;
using drex::client::NodeListCallResult;
using drex::client::ParseClientCommand;
using drex::client::RunClientCommand;
using drex::client::TaskCallResult;
using drex::client::TaskListCallResult;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

TaskCallResult TaskResult(const std::string &task_id, api::TaskState state) {
    TaskCallResult result;
    result.task.mutable_spec()->set_task_id(task_id);
    result.task.set_state(state);
    return result;
}

class FakeControllerClient final : public ControllerClient {
  public:
    TaskCallResult SubmitTask(const api::SubmitTaskRequest &request) override {
        ++submit_calls;
        submitted = request;
        return submit_result;
    }

    TaskCallResult GetTask(const std::string &task_id) override {
        ++get_calls;
        last_task_id = task_id;
        if (!get_results.empty()) {
            TaskCallResult result = std::move(get_results.front());
            get_results.pop_front();
            return result;
        }
        return fallback_get_result;
    }

    drex::client::ComputePoolCallResult GetComputePool() override {
        if (!samples.empty()) {
            pool_result = std::move(samples.front());
            samples.pop_front();
        }
        return pool_result;
    }
    std::deque<drex::client::ComputePoolCallResult> samples;
    drex::client::ComputePoolCallResult pool_result;

    NodeListCallResult ListNodes(
        const api::ListNodesRequest &request) override {
        ++list_nodes_calls;
        last_nodes_request = request;
        return node_list_result;
    }

    TaskListCallResult ListTasks(
        const api::ListTasksRequest &request) override {
        ++list_tasks_calls;
        last_tasks_request = request;
        if (!task_samples.empty()) {
            task_list_result = std::move(task_samples.front());
            task_samples.pop_front();
        }
        return task_list_result;
    }

    TaskCallResult CancelTask(const std::string &task_id) override {
        ++cancel_calls;
        last_task_id = task_id;
        return cancel_result;
    }

    TaskCallResult UpdateTaskComputeShare(
        const api::UpdateTaskComputeShareRequest &request) override {
        ++share_calls;
        last_share_request = request;
        return share_result;
    }

    std::size_t submit_calls{0};
    std::size_t list_nodes_calls{0};
    std::size_t get_calls{0};
    std::size_t list_tasks_calls{0};
    std::size_t cancel_calls{0};
    std::size_t share_calls{0};
    std::string last_task_id;
    api::SubmitTaskRequest submitted;
    api::ListNodesRequest last_nodes_request;
    api::ListTasksRequest last_tasks_request;
    api::UpdateTaskComputeShareRequest last_share_request;
    TaskCallResult submit_result;
    TaskCallResult cancel_result;
    TaskCallResult share_result;
    TaskCallResult fallback_get_result;
    NodeListCallResult node_list_result;
    TaskListCallResult task_list_result;
    std::deque<TaskListCallResult> task_samples;
    std::deque<TaskCallResult> get_results;
};

bool TestDailyCommands() {
    ClientCommandInput input;
    input.positional_arguments = {"run", "/usr/bin/worker", "--gpu=internal", "one argument"};
    input.directory = "/work";
    const auto cpu = ParseClientCommand(input);
    if (!cpu.command) {
        return Expect(false, "run should require just a directory and program");
    }
    const auto &task = cpu.command->submit_request.task();
    bool ok = Expect(task.task_id().find("job-") == 0 && task.task_id().size() == 20 &&
                         task.process().working_directory() == "/work" &&
                         task.process().argv_size() == 3 && task.process().argv(1) == "--gpu=internal" &&
                         task.process().argv(2) == "one argument" &&
                         task.resources().cpu_core_count() == 1 && task.resources().memory_bytes() == (512ULL << 20) &&
                         task.resources().compute_resources().empty(),
                     "run should keep argv intact and fill CPU defaults and a visible ID");
    input.task_id = "fg";
    input.dpu = 2;
    const auto dpu = ParseClientCommand(input);
    ok &= Expect(dpu.command && dpu.command->submit_request.task().resources().compute_resources_size() == 1 &&
                     dpu.command->submit_request.task().resources().compute_resources(0).kind() == api::COMPUTE_KIND_DPU &&
                     dpu.command->submit_request.task().resources().compute_resources(0).utilization_percent() == 2,
                 "run must translate the DPU weight");
    input.dpu = 0;
    ok &= Expect(!ParseClientCommand(input).ok(), "DPU weight must be positive");
    input.dpu = 2;
    input.gpu = 40;
    ok &= Expect(!ParseClientCommand(input).ok(), "cannot request both a DPU and GPU");
    input.dpu.reset();
    input.memory = "2G";
    input.gpu_profile = "gpu-medium";
    const auto gpu = ParseClientCommand(input);
    if (!gpu.command) {
        return Expect(false, "run should accept a GPU share and memory size");
    }
    const auto &request = gpu.command->submit_request.task();
    ok &= Expect(request.task_id() == "fg" && request.resources().memory_bytes() == (2ULL << 30) &&
                     request.resources().compute_resources_size() == 1 &&
                     request.resources().compute_resources(0).profile() == "gpu-medium" &&
                     request.resources().compute_resources(0).utilization_percent() == 40,
                 "run should use the same GPU request as submit");
    for (const auto *invalid : {"0M", "-1G", "1GB", "2", "18446744073709551615G"}) {
        input.memory = invalid;
        ok &= Expect(!ParseClientCommand(input).ok(), "invalid or overflowing memory must fail locally");
    }
    input.memory = "64M";
    input.gpu = 101;
    ok &= Expect(!ParseClientCommand(input).ok(), "invalid share must fail locally");
    input.gpu = 50;
    input.gpu_count = 1;
    ok &= Expect(!ParseClientCommand(input).ok(), "conflicting GPU options must fail locally");

    input = {};
    input.positional_arguments = {"status"};
    const auto overview = ParseClientCommand(input);
    ok &= Expect(overview.command && overview.command->kind == ClientCommandKind::kStatus,
                 "status should show the pool overview");
    input.positional_arguments = {"status", "fg"};
    const auto get = ParseClientCommand(input);
    ok &= Expect(get.command && get.command->kind == ClientCommandKind::kGet && get.command->task_id == "fg",
                 "status ID should look up one task");
    input.positional_arguments = {"watch", "fg"};
    const auto watch = ParseClientCommand(input);
    ok &= Expect(watch.command && watch.command->kind == ClientCommandKind::kWait && watch.command->follow,
                 "watch should enable progress output");
    input.positional_arguments = {"drain", "worker"};
    input.follow = true;
    const auto drain = ParseClientCommand(input);
    ok &= Expect(drain.command && drain.command->follow && drain.command->admission_request.drain() &&
                     drain.command->admission_request.node_id() == "worker",
                 "parse drain NODE --follow");
    input.positional_arguments = {"resume", "worker"};
    ok &= Expect(!ParseClientCommand(input).ok(), "resume does not support follow");
    input.follow = false;
    const auto resume = ParseClientCommand(input);
    ok &= Expect(resume.command && resume.command->admission_request.has_drain() &&
                     !resume.command->admission_request.drain(),
                 "resume must send an explicit false");
    input.positional_arguments = {"drain"};
    ok &= Expect(!ParseClientCommand(input).ok(), "drain requires a node ID");
    input.positional_arguments = {"share", "fg", "60"};
    const auto share = ParseClientCommand(input);
    ok &= Expect(share.command && share.command->share_request.task_id() == "fg" &&
                     share.command->share_request.utilization_percent() == 60,
                 "share should accept positional ID and weight");
    input.positional_arguments = {"cancel", "fg"};
    input.task_id = "bg";
    ok &= Expect(!ParseClientCommand(input).ok(), "ambiguous task IDs must fail before cancellation");
    return ok;
}

bool TestFollowSubmission() {
    ClientCommandInput input;
    input.positional_arguments = {"run", "/usr/bin/worker"};
    input.directory = "/work";
    input.gpu = 40;
    input.poll_interval_ms = 1;
    input.follow = true;
    const auto parsed = ParseClientCommand(input);
    if (!parsed.command) {
        return Expect(false, "run --follow should parse");
    }
    const auto &id = parsed.command->submit_request.task().task_id();
    FakeControllerClient client;
    client.submit_result = TaskResult(id, api::TASK_STATE_PENDING);
    auto running = TaskResult(id, api::TASK_STATE_RUNNING);
    auto *allocation = running.task.mutable_allocation();
    allocation->set_node_id("node-a");
    auto *gpu = allocation->add_compute_resources();
    gpu->set_kind(api::COMPUTE_KIND_GPU);
    gpu->set_utilization_percent(40);
    auto *measurement = running.task.mutable_compute_progress();
    measurement->set_timer("device-event");
    measurement->set_slices(2);
    measurement->set_compute_ns(2'200'000);
    measurement->set_completed_batches(1);
    client.get_results.push_back(running);
    allocation->mutable_lease()->set_remaining_duration_ms(1900);
    client.get_results.push_back(running);
    auto *update = running.task.mutable_compute_share_update();
    update->set_state(api::TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING);
    update->set_target_utilization_percent(60);
    measurement->set_contended_ns(0);
    client.get_results.push_back(running);
    update->set_state(api::TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED);
    measurement->set_contended_ns(1'200'000);
    running.task.mutable_allocation()->mutable_compute_resources(0)->set_utilization_percent(60);
    client.get_results.push_back(running);
    client.get_results.push_back(TaskResult(id, api::TASK_STATE_SUCCEEDED));
    std::ostringstream output;
    std::ostringstream error;
    const auto exit = RunClientCommand(client, *parsed.command, output, error);
    const auto progress = error.str();
    return Expect(exit == ClientExitCode::kSuccess && client.submit_calls == 1 && client.last_task_id == id &&
                      progress.find(id) != std::string::npos && progress.find("node-a") != std::string::npos &&
                      progress.find("GPU=40/100") != std::string::npos && progress.find("GPU=60/100") != std::string::npos &&
                      progress.find("applied") != std::string::npos &&
                      progress.find("contended 0.000 ms") > progress.find('\n') &&
                      progress.find("contended 0.000 ms") != std::string::npos &&
                      progress.find("contended 1.200 ms") != std::string::npos &&
                      progress.find("task_compute_share_update_state_") == std::string::npos &&
                      std::count(progress.begin(), progress.end(), '\n') == 4 &&
                      output.str().find("TASK_STATE_SUCCEEDED") != std::string::npos &&
                      output.str().find("TASK_STATE_RUNNING") == std::string::npos,
                  "follow should submit once, skip lease-only changes and preserve final JSON");
}

bool TestFollowShare() {
    ClientCommandInput input;
    input.positional_arguments = {"share", "session", "25"};
    input.follow = true;
    input.poll_interval_ms = 1;
    input.wait_timeout_ms = 100;
    auto parsed = ParseClientCommand(input);
    if (!parsed.command || !parsed.command->follow) {
        return Expect(false, "share --follow should accept a positional target");
    }
    input.poll_interval_ms = 0;
    bool ok = Expect(!ParseClientCommand(input).ok(), "share --follow must validate polling");
    auto pending = TaskResult("session", api::TASK_STATE_RUNNING);
    pending.task.mutable_allocation()->set_allocation_id("owner");
    auto *update = pending.task.mutable_compute_share_update();
    update->set_revision(7);
    update->set_allocation_id("owner");
    update->set_resource_id("cpu-0");
    update->set_target_utilization_percent(25);
    update->set_state(api::TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING);
    auto applied = pending;
    applied.task.mutable_compute_share_update()->set_state(api::TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED);
    auto *resource = applied.task.mutable_allocation()->add_compute_resources();
    resource->set_resource_id("cpu-0");
    resource->set_utilization_percent(25);
    FakeControllerClient client;
    client.share_result = pending;
    client.get_results.push_back(pending);
    client.get_results.push_back(applied);
    std::ostringstream output;
    std::ostringstream error;
    const auto run = [&] {
        output.str("");
        error.str("");
        return RunClientCommand(client, *parsed.command, output, error);
    };
    ok &= Expect(run() == ClientExitCode::kSuccess && client.share_calls == 1 && client.get_calls == 2 &&
                     output.str().find("STATE_APPLIED") != std::string::npos &&
                     output.str().find("STATE_PENDING") == std::string::npos,
                 "wait should observe one revision, never resubmit or print intermediate JSON");
    auto other = applied;
    other.task.mutable_allocation()->mutable_compute_resources(0)->set_utilization_percent(60);
    client.get_results.push_back(other);
    ok &= Expect(run() == ClientExitCode::kTaskUnsuccessful, "applied weight must appear in the active allocation");
    other = applied;
    other.task.mutable_compute_share_update()->set_revision(8);
    client.get_results.push_back(other);
    ok &= Expect(run() == ClientExitCode::kTaskUnsuccessful, "same weight on a later revision is not confirmation");
    other = applied;
    other.task.mutable_allocation()->set_allocation_id("replacement");
    client.get_results.push_back(other);
    ok &= Expect(run() == ClientExitCode::kTaskUnsuccessful, "a replacement cannot acknowledge the update");
    other = pending;
    other.task.mutable_compute_share_update()->set_state(api::TASK_COMPUTE_SHARE_UPDATE_STATE_REJECTED);
    client.get_results.push_back(other);
    ok &= Expect(run() == ClientExitCode::kTaskUnsuccessful, "rejection must not appear successful");
    client.fallback_get_result = pending;
    parsed.command->wait_timeout = std::chrono::milliseconds(2);
    ok &= Expect(run() == ClientExitCode::kWaitTimeout && output.str().empty() &&
                     error.str().find("revision 7") != std::string::npos && client.cancel_calls == 0,
                 "timeout must identify the pending revision and leave ownership alone");
    client.share_result = applied;
    const auto calls = client.get_calls;
    ok &= Expect(run() == ClientExitCode::kSuccess && client.get_calls == calls, "already applied returns immediately");
    return ok;
}

bool TestRuntimeShareCommand() {
    ClientCommandInput input;
    input.positional_arguments = {"share"};
    input.task_id = "task-share";
    input.resource_id = "gpu:GPU-a";
    input.compute_share = 65;
    input.expected_revision = 4;
    input.output_format = "table";
    const auto parsed = ParseClientCommand(input);
    bool ok = Expect(parsed.ok(), "valid share command should parse");
    if (!parsed.command) {
        return false;
    }
    ok &= Expect(
        parsed.command->kind == ClientCommandKind::kShare &&
            parsed.command->share_request.task_id() == "task-share" &&
            parsed.command->share_request.resource_id() == "gpu:GPU-a" &&
            parsed.command->share_request.utilization_percent() == 65 &&
            parsed.command->share_request.expected_revision() == 4,
        "share should preserve its target and optimistic revision");

    FakeControllerClient client;
    client.share_result = TaskResult("task-share", api::TASK_STATE_RUNNING);
    auto *update = client.share_result.task.mutable_compute_share_update();
    update->set_revision(5);
    update->set_resource_id("gpu:GPU-a");
    update->set_previous_utilization_percent(40);
    update->set_target_utilization_percent(65);
    update->set_state(api::TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING);
    std::ostringstream output;
    std::ostringstream error;
    ok &= Expect(
        RunClientCommand(client, *parsed.command, output, error) ==
                ClientExitCode::kSuccess &&
            client.share_calls == 1 &&
            client.last_share_request.utilization_percent() == 65 &&
            output.str().find("share update") != std::string::npos &&
            output.str().find("r5 pending") != std::string::npos,
        "share should invoke the Controller and expose pending convergence");

    input.compute_share = 0;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "share should reject a zero scheduling weight");
    return ok;
}

bool TestSubmitParsingAndExecution() {
    ClientCommandInput input;
    input.positional_arguments = {"submit", "/srv/drex/bin/worker", "--size", "4"};
    input.task_id = "task-submit";
    input.working_directory = "/srv/drex/workspaces/task-submit";
    input.environment.emplace("DREX_MODE", "test");
    input.cpu_core_count = 2;
    input.cpu_utilization_percent = 25;
    input.memory_bytes = 4'096;
    input.lease_duration_ms = 45'000;

    const auto parsed = ParseClientCommand(input);
    bool ok = Expect(parsed.ok(), "valid submit command should parse");
    if (!parsed.command) {
        return false;
    }
    const auto &request = parsed.command->submit_request;
    ok &= Expect(parsed.command->kind == ClientCommandKind::kSubmit,
                 "submit should preserve its command kind");
    ok &= Expect(request.lease_duration_ms() == 45'000 &&
                     request.task().task_id() == "task-submit",
                 "submit should preserve task identity and lease");
    ok &= Expect(request.task().resources().cpu_core_count() == 2 &&
                     request.task().resources().cpu_utilization_percent() == 25 &&
                     request.task().resources().memory_bytes() == 4'096,
                 "submit should preserve CPU and memory requirements");
    ok &= Expect(request.task().process().argv_size() == 3 &&
                     request.task().process().argv(1) == "--size" &&
                     request.task().process().environment().at("DREX_MODE") ==
                         "test",
                 "submit should preserve shell-free argv and environment");

    FakeControllerClient client;
    client.submit_result = TaskResult("task-submit", api::TASK_STATE_ALLOCATED);
    client.submit_result.task.mutable_allocation()->set_node_id("node-a");
    std::ostringstream output;
    std::ostringstream error;
    const ClientExitCode exit =
        RunClientCommand(client, *parsed.command, output, error);
    ok &= Expect(exit == ClientExitCode::kSuccess && client.submit_calls == 1,
                 "submit should call the Controller once");
    ok &= Expect(client.submitted.SerializeAsString() == request.SerializeAsString(),
                 "submit should send the parsed request unchanged");
    ok &= Expect(output.str().find("\"task_id\": \"task-submit\"") !=
                         std::string::npos &&
                     output.str().find("TASK_STATE_ALLOCATED") !=
                         std::string::npos &&
                     output.str().find("\"node_id\": \"node-a\"") !=
                         std::string::npos &&
                     output.str().find("\"nodeId\"") == std::string::npos &&
                     error.str().empty(),
                 "submit should emit stable snake-case protobuf JSON");
    return ok;
}

ClientCommandInput MakeGpuSubmitInput() {
    ClientCommandInput input;
    input.positional_arguments = {"submit", "/srv/drex/bin/gpu-worker"};
    input.task_id = "task-gpu-submit";
    input.working_directory = "/srv/drex/workspaces/task-gpu-submit";
    input.cpu_core_count = 2;
    input.memory_bytes = 1ULL << 30U;
    input.gpu_count = 1;
    input.gpu_profile = "nvidia-gpu";
    input.gpu_minimum_tier = "medium";
    input.gpu_memory_bytes = 8ULL << 30U;
    input.gpu_compute_units = 40;
    input.gpu_share = 50;
    return input;
}

bool TestGpuSubmitParsing() {
    ClientCommandInput input = MakeGpuSubmitInput();
    const auto parsed = ParseClientCommand(input);
    bool ok = Expect(parsed.ok(), "valid GPU submit should parse");
    if (!parsed.command) {
        return false;
    }
    const auto &resources =
        parsed.command->submit_request.task().resources();
    ok &= Expect(
        resources.compute_resources_size() == 1 &&
            resources.compute_resources(0).kind() == api::COMPUTE_KIND_GPU &&
            resources.compute_resources(0).count() == 1 &&
            resources.compute_resources(0).profile() == "nvidia-gpu" &&
            resources.compute_resources(0).minimum_tier() ==
                api::COMPUTE_TIER_MEDIUM &&
            resources.compute_resources(0).memory_bytes() == (8ULL << 30U) &&
            resources.compute_resources(0).compute_units() == 40 &&
            resources.compute_resources(0).utilization_percent() == 50,
        "GPU submit should preserve every accelerator constraint");

    FakeControllerClient client;
    client.submit_result =
        TaskResult("task-gpu-submit", api::TASK_STATE_ALLOCATED);
    std::ostringstream output;
    std::ostringstream error;
    ok &= Expect(
        RunClientCommand(client, *parsed.command, output, error) ==
                ClientExitCode::kSuccess &&
            client.submit_calls == 1 &&
            client.submitted.task()
                    .resources()
                    .compute_resources(0)
                    .utilization_percent() == 50,
        "GPU submit should send the parsed requirement unchanged");

    input = MakeGpuSubmitInput();
    input.cpu_core_count = -1;
    input.memory_bytes = 0;
    input.cpu_utilization_percent = 25;
    ok &= Expect(!ParseClientCommand(input).ok(), "GPU-only requests cannot specify a host CPU utilization");
    input.cpu_utilization_percent = 0;
    const auto gpu_only = ParseClientCommand(input);
    ok &= Expect(gpu_only.command && gpu_only.command->submit_request.task().resources().cpu_core_count() == 0 &&
                     gpu_only.command->submit_request.task().resources().memory_bytes() == 0,
                 "GPU submit should default to no host resource reservation");
    input.memory_bytes = 1024;
    ok &= Expect(!ParseClientCommand(input).ok(), "partial host reservation must not be silently inferred");
    input = MakeGpuSubmitInput();
    input.gpu_count = 2;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "GPU submit should reject unsupported multi-GPU execution");
    input = MakeGpuSubmitInput();
    input.gpu_share = 0;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "GPU submit should require a scheduling share");
    input = MakeGpuSubmitInput();
    input.gpu_share = 101;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "GPU submit should reject an oversized scheduling share");
    input = MakeGpuSubmitInput();
    input.gpu_minimum_tier = "ultra";
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "GPU submit should reject an unknown minimum tier");
    input = MakeGpuSubmitInput();
    input.gpu_compute_units = -1;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "GPU submit should reject negative compute capacity");
    input = MakeGpuSubmitInput();
    input.gpu_count = 0;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "GPU constraints should require an explicit GPU count");
    input = MakeGpuSubmitInput();
    input.gpu_profile.assign(
        drex::control_limits::kMaximumStableIdentifierBytes + 1, 'p');
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "GPU submit should reject an oversized profile");
    return ok;
}

bool TestParsingFailures() {
    bool ok = true;
    ClientCommandInput input;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "missing command should be rejected");

    input.positional_arguments = {"unknown"};
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "unknown command should be rejected");

    input.positional_arguments = {"get"};
    input.task_id.assign(
        drex::control_limits::kMaximumStableIdentifierBytes + 1, 't');
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "oversized task identifiers should be rejected locally");

    input.positional_arguments = {"submit", "relative-program"};
    input.task_id = "task";
    input.working_directory = "/workspace";
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "relative executable should be rejected locally");

    input.positional_arguments = {"submit", "/bin/true"};
    input.cpu_core_count = 0;
    input.memory_bytes = 1'024;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "CPU task without cores should be rejected locally");

    input.cpu_core_count = 1;
    input.memory_bytes = 0;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "CPU task without a memory limit should be rejected locally");

    input.positional_arguments = {"get", "unexpected"};
    input.cpu_core_count = 1;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "lookup commands should reject process arguments");

    input.positional_arguments = {"nodes", "unexpected"};
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "list commands should reject positional arguments");

    input.positional_arguments = {"nodes"};
    input.output_format = "yaml";
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "unknown output formats should be rejected locally");

    input.output_format = "json";
    input.page_size = 65;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "oversized list pages should be rejected locally");
    input.page_size = 32;
    input.page_token.assign(
        drex::control_limits::kMaximumStableIdentifierBytes + 1, 'p');
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "oversized page tokens should be rejected locally");
    return ok;
}

bool TestPoolStatusCommands() {
    ClientCommandInput nodes_input;
    nodes_input.positional_arguments = {"nodes"};
    nodes_input.output_format = "table";
    nodes_input.rich_output = true;
    nodes_input.details = true;
    nodes_input.page_size = 7;
    nodes_input.page_token = "node-page";
    const auto nodes = ParseClientCommand(nodes_input);
    ClientCommandInput tasks_input;
    tasks_input.positional_arguments = {"tasks"};
    tasks_input.page_size = 9;
    tasks_input.page_token = "task-page";
    const auto tasks = ParseClientCommand(tasks_input);
    if (!nodes.command || !tasks.command) {
        return Expect(false, "nodes and tasks should parse");
    }
    bool ok = Expect(nodes.ok() && tasks.ok() &&
                         nodes.command->kind == ClientCommandKind::kNodes &&
                         tasks.command->kind == ClientCommandKind::kTasks &&
                         nodes.command->output_format ==
                             ClientOutputFormat::kTable &&
                         nodes.command->rich_output &&
                         tasks.command->output_format ==
                             ClientOutputFormat::kJson &&
                         !tasks.command->rich_output,
                     "pool status commands should preserve their output format");

    FakeControllerClient client;
    auto *node = client.node_list_result.response.add_nodes();
    node->mutable_node()->set_node_id("node-a");
    node->mutable_node()->set_accepts_tasks(false);
    node->mutable_node()->set_cpu_core_count(8);
    node->mutable_node()->set_memory_bytes(16ULL * 1'024 * 1'024 * 1'024);
    auto *gpu = node->mutable_node()->add_compute_resources();
    gpu->set_kind(api::COMPUTE_KIND_GPU);
    (*gpu->mutable_labels())["drex.control.backend"] = "xsched-cuda-up";
    (*gpu->mutable_labels())["drex.control.policy"] = "up";
    (*gpu->mutable_labels())["drex.control.granularity"] = "command-queue";
    (*gpu->mutable_labels())["drex.control.share"] = "weighted";
    (*gpu->mutable_labels())["drex.isolation.compute"] = "false";
    (*gpu->mutable_labels())["drex.isolation.memory"] = "false";
    (*gpu->mutable_labels())["drex.isolation.device"] = "false";
    node->set_health(api::NODE_HEALTH_HEALTHY);
    node->set_workload_health_error("task isolation cleanup is blocked");
    auto *task = client.task_list_result.response.add_tasks();
    task->mutable_spec()->set_task_id("task-a");
    task->mutable_spec()->mutable_resources()->set_cpu_core_count(2);
    task->mutable_spec()->mutable_resources()->set_memory_bytes(
        4ULL * 1'024 * 1'024 * 1'024);
    task->set_state(api::TASK_STATE_PENDING);
    task->set_status_message("waiting for compatible capacity");
    auto *terminal_task = client.task_list_result.response.add_tasks();
    terminal_task->mutable_spec()->set_task_id("task-terminal");
    terminal_task->mutable_spec()->mutable_resources()->set_cpu_core_count(1);
    terminal_task->mutable_spec()->mutable_resources()->set_memory_bytes(
        64ULL * 1'024 * 1'024);
    terminal_task->set_state(api::TASK_STATE_SUCCEEDED);
    terminal_task->mutable_placement()->set_allocation_id("allocation-7");
    terminal_task->mutable_placement()->set_node_id("node-a");
    terminal_task->mutable_placement()->add_cpu_core_ids(3);
    terminal_task->mutable_placement()->set_memory_bytes(64ULL * 1'024 * 1'024);
    auto *terminal_gpu =
        terminal_task->mutable_placement()->add_compute_resources();
    terminal_gpu->set_kind(api::COMPUTE_KIND_GPU);
    terminal_gpu->set_utilization_percent(40);
    terminal_task->set_status_message(
        "workload process exited successfully with complete placement diagnostics");
    auto *legacy_active_task = client.task_list_result.response.add_tasks();
    legacy_active_task->mutable_spec()->set_task_id("task-legacy-active");
    legacy_active_task->mutable_spec()
        ->mutable_resources()
        ->set_cpu_core_count(3);
    legacy_active_task->mutable_spec()->mutable_resources()->set_memory_bytes(
        96ULL * 1'024 * 1'024);
    legacy_active_task->set_state(api::TASK_STATE_RUNNING);
    legacy_active_task->mutable_allocation()->set_node_id("legacy-node");
    legacy_active_task->mutable_allocation()->add_cpu_core_ids(0);
    legacy_active_task->mutable_allocation()->add_cpu_core_ids(1);
    legacy_active_task->mutable_allocation()->add_cpu_core_ids(2);
    legacy_active_task->mutable_allocation()->set_memory_bytes(
        96ULL * 1'024 * 1'024);

    std::ostringstream output;
    std::ostringstream error;
    ok &= Expect(RunClientCommand(client, *nodes.command, output, error) ==
                         ClientExitCode::kSuccess &&
                     client.list_nodes_calls == 1 &&
                     client.last_nodes_request.page_size() == 7 &&
                     client.last_nodes_request.page_token() == "node-page" &&
                     output.str().find("Nodes") !=
                         std::string::npos &&
                     output.str().find("\033[") != std::string::npos &&
                     output.str().find("0 ready / 1 shown") !=
                         std::string::npos &&
                     output.str().find("draining") != std::string::npos &&
                     output.str().find("CPU allocatable") != std::string::npos &&
                     output.str().find("DEVICES") != std::string::npos &&
                     output.str().find("GPU x1") != std::string::npos &&
                     output.str().find("xsched-cuda-up / up / weighted command-queue") !=
                         std::string::npos &&
                     output.str().find("no hardware isolation") !=
                         std::string::npos &&
                     output.str().find("task isolation cleanup") !=
                         std::string::npos,
                 "nodes should expose a compact operator table");
    output.str({});
    output.clear();
    ok &= Expect(RunClientCommand(client, *tasks.command, output, error) ==
                         ClientExitCode::kSuccess &&
                     client.list_tasks_calls == 1 &&
                     client.last_tasks_request.page_size() == 9 &&
                     client.last_tasks_request.page_token() == "task-page" &&
                     output.str().find("\"task_id\": \"task-a\"") !=
                         std::string::npos &&
                     output.str().find("\"placement\"") !=
                         std::string::npos &&
                     output.str().find("\"node_id\": \"node-a\"") !=
                         std::string::npos &&
                     error.str().empty(),
                 "tasks should expose the Controller task inventory");
    output.str({});
    output.clear();
    ClientCommand table_tasks = *tasks.command;
    table_tasks.output_format = ClientOutputFormat::kTable;
    table_tasks.details = true;
    const ClientExitCode table_exit =
        RunClientCommand(client, table_tasks, output, error);
    ok &= Expect(table_exit == ClientExitCode::kSuccess &&
                     output.str().find("Tasks") !=
                         std::string::npos &&
                     output.str().find("+---") != std::string::npos &&
                     output.str().find("\033[") == std::string::npos &&
                     output.str().find("pending") != std::string::npos &&
                     output.str().find("succeeded") != std::string::npos &&
                     output.str().find("node-a") != std::string::npos &&
                     output.str().find("assigned resources") != std::string::npos &&
                     output.str().find("1 cores / 64 MiB") !=
                         std::string::npos &&
                     output.str().find("GPU=40/100") !=
                         std::string::npos &&
                     output.str().find("legacy-node") != std::string::npos &&
                     output.str().find("3 cores / 96 MiB") !=
                         std::string::npos &&
                     output.str().find("2 cores / 4.0 GiB") !=
                         std::string::npos &&
                     output.str().find("waiting for compatible capacity") !=
                         std::string::npos &&
                     output.str().find("complete") !=
                         std::string::npos &&
                     output.str().find("diagnostics") !=
                         std::string::npos,
                 "tasks should expose retained placement, legacy active allocation, and wrapped status details");
    return ok;
}

bool TestSessionTables() {
    FakeControllerClient client;
    auto *row = client.node_list_result.response.add_nodes();
    auto *node = row->mutable_node();
    node->set_node_id("reference");
    node->set_compute_sessions_only(true);
    node->set_accepts_tasks(true);
    row->set_health(api::NODE_HEALTH_STALE);
    auto *descriptor = node->add_compute_resources();
    descriptor->set_resource_id("ref");
    descriptor->set_kind(api::COMPUTE_KIND_NPU);
    descriptor->set_tier(api::COMPUTE_TIER_LOW);
    descriptor->set_model("CPU reference: sim-npu");
    (*descriptor->mutable_labels())["simulated"] = "true";
    descriptor->mutable_capacity()->set_compute_units(2);
    descriptor->mutable_capacity()->set_memory_bytes(100);
    descriptor->mutable_capacity()->set_utilization_percent(100);
    ClientCommand command;
    command.output_format = ClientOutputFormat::kTable;
    command.details = true;
    auto render = [&](ClientCommandKind kind) {
        command.kind = kind;
        std::ostringstream output;
        std::ostringstream error;
        return RunClientCommand(client, command, output, error) == ClientExitCode::kSuccess ? output.str() : std::string{};
    };
    const auto unknown = render(ClientCommandKind::kNodes);
    bool ok = Expect(unknown.find("?/2 slots") != std::string::npos &&
                         unknown.find("reservation unknown") != std::string::npos,
                     "older nodes without reservation data should never claim free slots");
    auto *usage = row->add_compute_reservations();
    usage->set_resource_id("ref");
    usage->mutable_reserved()->set_compute_units(1);
    usage->mutable_reserved()->set_utilization_percent(30);
    const auto stale = render(ClientCommandKind::kNodes);
    ok &= Expect(stale.find("1/2 slots") != std::string::npos && stale.find("NPU (sim)") != std::string::npos &&
                     stale.find("CPU reference: sim-npu") != std::string::npos &&
                     stale.find("available weight 0") != std::string::npos &&
                     stale.find("| tier ") != std::string::npos && stale.find("| low ") != std::string::npos && stale.find(" cores / ") == std::string::npos,
                 "session slots are not host cores and stale nodes cannot admit new weight");
    auto *pending = client.task_list_result.response.add_tasks();
    pending->mutable_spec()->set_task_id("pending");
    pending->set_state(api::TASK_STATE_PENDING);
    pending->mutable_spec()->set_compute_priority(7);
    pending->mutable_spec()->set_compute_queue_seconds(12);
    pending->mutable_compute_progress();
    auto *request = pending->mutable_spec()->mutable_resources()->add_compute_resources();
    request->set_kind(api::COMPUTE_KIND_NPU);
    request->set_profile(drex::compute::kReferenceProfile);
    request->set_utilization_percent(40);
    const auto queued = render(ClientCommandKind::kTasks);
    ok &= Expect(queued.find("NPU (sim) / weight 40") != std::string::npos &&
                     queued.find("priority 7 / queue limit 12s") != std::string::npos &&
                     queued.find(" cores / ") == std::string::npos,
                 "pending sessions expose the requested weight and distinguish CPU references");
    return ok;
}

bool TestDiagnosticTextPresentation() {
    FakeControllerClient client;
    auto *task = client.task_list_result.response.add_tasks();
    task->mutable_spec()->set_task_id("diagnostic-task");
    task->set_state(api::TASK_STATE_FAILED);
    task->set_status_message("\u9636\u6BB5\u4E00\n\t\x1b[31m\u2028\u2029\u202E" +
                             std::string(4'096, 'x'));

    ClientCommand command;
    command.kind = ClientCommandKind::kTasks;
    command.output_format = ClientOutputFormat::kTable;
    std::ostringstream output;
    std::ostringstream error;
    const ClientExitCode exit =
        RunClientCommand(client, command, output, error);
    const std::string rendered = output.str();
    const std::size_t line_count = static_cast<std::size_t>(
        std::count(rendered.begin(), rendered.end(), '\n'));
    const bool ok = Expect(exit == ClientExitCode::kSuccess && error.str().empty() &&
                               rendered.find(
                                   "\u9636\u6BB5\u4E00\\n\\t\\x1B[31m\\u2028\\u2029\\u202E") !=
                                   std::string::npos &&
                               rendered.find('\x1b') == std::string::npos &&
                               rendered.find("--output=json") !=
                                   std::string::npos &&
                               line_count <= 10,
                           "table diagnostics should be safe, UTF-8 preserving, and bounded");
    if (!ok) {
        std::cerr << rendered << error.str();
    }
    return ok;
}

bool TestActiveSessions() {
    ClientCommandInput input;
    input.positional_arguments = {"sessions"};
    input.page_size = 4;
    input.page_token = "cursor";
    input.output_format = "table";
    const auto parsed = ParseClientCommand(input);
    if (!parsed.command) {
        return Expect(false, "parse sessions");
    }
    FakeControllerClient client;
    std::ostringstream output;
    std::ostringstream error;
    bool ok = Expect(RunClientCommand(client, *parsed.command, output, error) == ClientExitCode::kRpcFailure &&
                         output.str().empty() && client.last_tasks_request.active_compute_only() &&
                         client.last_tasks_request.page_token() == "cursor" && client.last_tasks_request.page_size() == 4,
                     "do not present unfiltered history from an older Controller");
    client.task_list_result.response.set_active_compute_only(true);
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) == ClientExitCode::kSuccess &&
                     output.str().find("No active compute sessions") != std::string::npos,
                 "empty active view");
    auto &task = *client.task_list_result.response.add_tasks();
    task.set_state(api::TASK_STATE_CANCELING);
    task.mutable_spec()->set_task_id("compute-123456789012345678901234");
    task.mutable_spec()->set_compute_priority(9);
    auto *slot = task.mutable_spec()->mutable_resources()->add_compute_resources();
    slot->set_utilization_percent(100);
    slot->set_kind(api::COMPUTE_KIND_FPGA);
    slot->set_profile(drex::compute::kReferenceProfile);
    task.mutable_allocation()->set_node_id("local-sim-fpga");
    task.mutable_compute_progress()->set_completed_batches(123456);
    output.str("");
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) == ClientExitCode::kSuccess &&
                     output.str().find("local-sim-fpga") != std::string::npos &&
                     output.str().find("123k") != std::string::npos,
                 "active sessions show IDs, device and compact count");
    std::istringstream lines(output.str());
    for (std::string line; std::getline(lines, line);) {
        ok &= Expect(drex::diagnostics::DisplayWidth(line) <= 80, "session rows fit 80 columns");
    }
    client.task_list_result.response.add_tasks()->set_state(api::TASK_STATE_SUCCEEDED);
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) == ClientExitCode::kRpcFailure,
                 "reject malformed active pages");
    input.follow = true;
    input.poll_interval_ms = 10;
    ok &= Expect(!ParseClientCommand(input).ok(), "sessions must rate limit requests");
    input.poll_interval_ms = 50;
    input.task_id = "unexpected";
    return Expect(!ParseClientCommand(input).ok(), "sessions takes no task ID") && ok;
}

bool TestSessionRates() {
    ClientCommandInput input;
    input.positional_arguments = {"sessions"};
    input.output_format = "table";
    input.follow = true;
    input.poll_interval_ms = 50;
    input.wait_timeout_ms = 60;
    const auto parsed = ParseClientCommand(input);
    if (!parsed.command) {
        return Expect(false, "parse sessions --follow");
    }
    auto sample = [](std::uint64_t ms) {
        TaskListCallResult result;
        auto &page = result.response;
        page.set_active_compute_only(true);
        page.set_controller_started_unix_ms(123);
        page.set_sample_elapsed_ms(ms);
        auto &task = *page.add_tasks();
        task.set_state(api::TASK_STATE_RUNNING);
        task.mutable_spec()->set_task_id("compute-123456789012345678901234");
        task.mutable_spec()->mutable_resources()->add_compute_resources()->set_kind(api::COMPUTE_KIND_GPU);
        task.mutable_allocation()->set_allocation_id("a");
        task.mutable_allocation()->set_node_id("local-gpu");
        task.mutable_allocation()->mutable_lease()->set_generation(5);
        auto &stats = *task.mutable_compute_progress();
        stats.set_completed_batches(ms / 10);
        stats.set_timer("cuda-event");
        stats.set_compute_ns(ms * 750'000);
        stats.set_contended_ns(ms * 500'000);
        stats.set_macs(ms * 2'500'000);
        return result;
    };
    auto render = [&](TaskListCallResult after) {
        FakeControllerClient client;
        client.task_samples = {sample(100), std::move(after)};
        std::ostringstream output;
        std::ostringstream error;
        const auto status = RunClientCommand(client, *parsed.command, output, error);
        return status == ClientExitCode::kSuccess ? output.str() : std::string{};
    };
    auto text = render(sample(300));
    bool ok = Expect(text.find("100.0") != std::string::npos && text.find("750.0") != std::string::npos &&
                         text.find("500.0") != std::string::npos && text.find("C-MS/S") != std::string::npos &&
                         text.find("MAC/S") != std::string::npos && text.find("2.5G") != std::string::npos,
                     "measure a session on Controller time");
    auto missing = sample(300);
    missing.response.mutable_tasks(0)->mutable_compute_progress()->clear_macs();
    missing.response.mutable_tasks(0)->mutable_compute_progress()->clear_contended_ns();
    text = render(missing);
    ok &= Expect(text.find("100.0") != std::string::npos && text.find("750.0") == std::string::npos &&
                     text.find("2.5G") == std::string::npos,
                 "incomplete timing must not produce a service rate");
    auto changed = sample(300);
    changed.response.mutable_tasks(0)->mutable_allocation()->mutable_lease()->set_generation(6);
    ok &= Expect(render(changed).find("100.0") == std::string::npos, "do not cross allocation generations");
    changed = sample(300);
    changed.response.set_controller_started_unix_ms(999);
    ok &= Expect(render(changed).find("100.0") == std::string::npos, "do not cross Controller restarts");
    return ok;
}

bool TestComputeCapacity() {
    ClientCommandInput input;
    input.positional_arguments = {"capacity"};
    input.output_format = "table";
    const auto parsed = ParseClientCommand(input);
    if (!parsed.command) {
        return Expect(false, "parse capacity");
    }
    FakeControllerClient client;
    auto *row = client.pool_result.response.add_groups();
    row->set_kind(api::COMPUTE_KIND_NPU);
    row->set_reference(true);
    row->set_ready_medium(2);
    row->set_registered_devices(3);
    row->set_slots(6);
    row->set_reserved_slots(2);
    row->set_max_available_weight(30);
    row->set_pending_sessions(1);
    row->set_pending_weight(50);
    row->set_highest_requested_tier(api::COMPUTE_TIER_HIGH);
    std::ostringstream out;
    std::ostringstream error;
    const auto code = RunClientCommand(client, *parsed.command, out, error);
    input.positional_arguments.push_back("extra");
    return Expect(code == ClientExitCode::kSuccess && out.str().find("sim-npu") != std::string::npos &&
                      out.str().find("0/2/0") != std::string::npos && out.str().find("2/6") != std::string::npos &&
                      out.str().find("queued weight 50") != std::string::npos &&
                      out.str().find("minimum tier high") != std::string::npos && !ParseClientCommand(input).ok(),
                  "capacity reports simulation, tiers and demand");
}

bool TestCapacityFollow() {
    ClientCommandInput input;
    input.positional_arguments = {"capacity"};
    input.output_format = "table";
    input.follow = true;
    input.poll_interval_ms = 49;
    bool ok = Expect(!ParseClientCommand(input).ok(), "reject excessive capacity polling");
    input.poll_interval_ms = 50;
    input.wait_timeout_ms = 60;
    auto parsed = ParseClientCommand(input);
    if (!parsed.command || !parsed.command->follow) {
        return Expect(false, "parse capacity --follow");
    }
    auto sample = [](std::uint64_t elapsed) {
        drex::client::ComputePoolCallResult result;
        result.response.set_controller_started_unix_ms(7);
        result.response.set_sample_elapsed_ms(elapsed);
        for (bool simulated : {false, true}) {
            auto *row = result.response.add_groups();
            row->set_kind(api::COMPUTE_KIND_NPU);
            row->set_reference(simulated);
            row->set_completed_batches_total(simulated ? 3 : elapsed / 10);
            if (!simulated) {
                auto *service = row->mutable_service();
                service->set_timed_batches(elapsed / 10);
                service->set_compute_ns(elapsed * 784'000);
                service->set_contention_samples(elapsed / 10);
                service->set_contended_ns(elapsed * 196'000);
            }
        }
        return result;
    };
    FakeControllerClient client;
    client.samples = {sample(100), sample(200)};
    std::ostringstream output;
    std::ostringstream error;
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) == ClientExitCode::kSuccess &&
                     output.str().find("BATCH/S") != std::string::npos &&
                     output.str().find("100.0") != std::string::npos &&
                     output.str().find("MS/S") != std::string::npos && output.str().find("784.0") != std::string::npos &&
                     output.str().find("CONTEND") != std::string::npos && output.str().find("25.0%") != std::string::npos &&
                     output.str().find('\033') == std::string::npos,
                 "rate uses only compatible samples and Controller elapsed time");
    std::istringstream frames(output.str());
    for (std::string line; std::getline(frames, line);) {
        ok &= Expect(drex::diagnostics::DisplayWidth(line) <= 80, "typical capacity frames should fit 80 columns");
    }
    auto partial = sample(200);
    auto *service = partial.response.mutable_groups(0)->mutable_service();
    service->set_contention_samples(19);
    client.samples = {sample(100), partial};
    output.str({});
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) == ClientExitCode::kSuccess &&
                     output.str().find("784.0") != std::string::npos && output.str().find("25.0%") == std::string::npos,
                 "missing contention data must not hide fully measured service");
    service->set_timed_batches(19);
    client.samples = {sample(100), partial};
    output.str({});
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) == ClientExitCode::kSuccess &&
                     output.str().find("100.0") != std::string::npos && output.str().find("784.0") == std::string::npos,
                 "partial timing coverage still permits batch rate, not service rate");
    return ok;
}

bool TestWideCharacterTableAlignment() {
    FakeControllerClient client;
    auto *ascii_task = client.task_list_result.response.add_tasks();
    ascii_task->mutable_spec()->set_task_id("ascii");
    ascii_task->set_state(api::TASK_STATE_PENDING);
    auto *wide_task = client.task_list_result.response.add_tasks();
    wide_task->mutable_spec()->set_task_id("\u4EFB\u52A1\u4E00");
    wide_task->set_state(api::TASK_STATE_PENDING);

    ClientCommand command;
    command.kind = ClientCommandKind::kTasks;
    command.output_format = ClientOutputFormat::kTable;
    std::ostringstream output;
    std::ostringstream error;
    if (RunClientCommand(client, command, output, error) !=
            ClientExitCode::kSuccess ||
        !error.str().empty()) {
        return Expect(false, "wide-character task table should render");
    }

    std::string ascii_line;
    std::string wide_line;
    std::istringstream lines(output.str());
    for (std::string line; std::getline(lines, line);) {
        if (line.find("ascii") != std::string::npos) {
            ascii_line = line;
        }
        if (line.find("\u4EFB\u52A1\u4E00") != std::string::npos) {
            wide_line = line;
        }
    }
    const std::size_t ascii_state = ascii_line.find("pending");
    const std::size_t wide_state = wide_line.find("pending");
    return Expect(!ascii_line.empty() && !wide_line.empty() &&
                      ascii_state != std::string::npos &&
                      wide_state != std::string::npos &&
                      drex::diagnostics::DisplayWidth(
                          std::string_view(ascii_line).substr(0, ascii_state)) ==
                          drex::diagnostics::DisplayWidth(
                              std::string_view(wide_line).substr(0, wide_state)),
                  "ASCII and wide task IDs should preserve column alignment");
}

bool TestLookupCancelAndWait() {
    bool ok = true;
    FakeControllerClient client;
    std::ostringstream output;
    std::ostringstream error;

    ClientCommand get;
    get.kind = ClientCommandKind::kGet;
    get.task_id = "task-get";
    client.fallback_get_result =
        TaskResult("task-get", api::TASK_STATE_RUNNING);
    ok &= Expect(RunClientCommand(client, get, output, error) ==
                         ClientExitCode::kSuccess &&
                     client.get_calls == 1 && client.last_task_id == "task-get",
                 "get should return the current task record");

    ClientCommand cancel;
    cancel.kind = ClientCommandKind::kCancel;
    cancel.task_id = "task-cancel";
    client.cancel_result =
        TaskResult("task-cancel", api::TASK_STATE_CANCELING);
    ok &= Expect(RunClientCommand(client, cancel, output, error) ==
                         ClientExitCode::kSuccess &&
                     client.cancel_calls == 1 &&
                     client.last_task_id == "task-cancel",
                 "cancel should return the Controller cancellation state");

    ClientCommand wait;
    wait.kind = ClientCommandKind::kWait;
    wait.task_id = "task-wait";
    wait.poll_interval = std::chrono::milliseconds(1);
    wait.wait_timeout = std::chrono::milliseconds(100);
    client.get_results.push_back(
        TaskResult("task-wait", api::TASK_STATE_ALLOCATED));
    client.get_results.push_back(
        TaskResult("task-wait", api::TASK_STATE_SUCCEEDED));
    ok &= Expect(RunClientCommand(client, wait, output, error) ==
                     ClientExitCode::kSuccess,
                 "wait should succeed only after the task succeeds");

    client.get_results.push_back(
        TaskResult("task-wait", api::TASK_STATE_FAILED));
    ok &= Expect(RunClientCommand(client, wait, output, error) ==
                     ClientExitCode::kTaskUnsuccessful,
                 "wait should expose an unsuccessful terminal task in its exit code");
    return ok;
}

bool TestRpcFailure() {
    FakeControllerClient client;
    client.fallback_get_result.call = ControllerCallStatus::Failure(
        api::ERROR_CODE_NOT_FOUND, "task does not exist");
    ClientCommand command;
    command.kind = ClientCommandKind::kGet;
    command.task_id = "missing";
    std::ostringstream output;
    std::ostringstream error;
    const ClientExitCode exit =
        RunClientCommand(client, command, output, error);
    return Expect(exit == ClientExitCode::kRpcFailure && output.str().empty() &&
                      error.str().find("10003") != std::string::npos,
                  "RPC failures should preserve stable Controller error codes");
}

bool TestShortCommandsAndOverview() {
    bool ok = true;
    for (const std::string name : {"get", "cancel", "wait", "share"}) {
        ClientCommandInput input;
        input.positional_arguments = {name, "short-id"};
        input.compute_share = 25;
        auto parsed = ParseClientCommand(input);
        ok &= Expect(parsed.command && parsed.command->task_id == "short-id",
                     "lookup operations should accept a positional task ID");
        if (name == "share") {
            ok &= Expect(parsed.command &&
                             parsed.command->share_request.task_id() == "short-id",
                         "share should send the positional ID");
        }
        if (name == "get") {
            ok &= Expect(parsed.command && parsed.command->details,
                         "get should expand task details");
        }
        input.task_id = "short-id";
        ok &= Expect(ParseClientCommand(input).ok(),
                     "matching positional and legacy IDs should work");
        input.task_id = "different-id";
        ok &= Expect(!ParseClientCommand(input).ok(),
                     "conflicting IDs should be rejected without a mutation");
        input.task_id.clear();
        input.positional_arguments.push_back("extra");
        ok &= Expect(!ParseClientCommand(input).ok(),
                     "lookup operations must not accept excess arguments");
    }

    ClientCommandInput input;
    input.positional_arguments = {"status"};
    input.page_size = 5;
    input.output_format = "table";
    auto parsed = ParseClientCommand(input);
    if (!Expect(parsed.ok(), "status should parse") || !parsed.command) {
        return false;
    }
    FakeControllerClient client;
    auto *ready = client.node_list_result.response.add_nodes();
    ready->mutable_node()->set_node_id("ready-node");
    ready->mutable_node()->set_accepts_tasks(true);
    ready->set_health(api::NODE_HEALTH_HEALTHY);
    ready->mutable_node()->set_execution_model_version(1);
    auto *cpu_device = ready->mutable_node()->add_compute_resources();
    cpu_device->set_kind(api::COMPUTE_KIND_CPU);
    cpu_device->set_resource_id("cpu:host");
    auto *gpu_device = ready->mutable_node()->add_compute_resources();
    gpu_device->set_kind(api::COMPUTE_KIND_GPU);
    gpu_device->set_resource_id("gpu-0");
    auto *cpu_status = ready->add_compute_resources();
    cpu_status->set_resource_id("cpu:host");
    cpu_status->set_health_error("CPU execution is not configured");
    auto *gpu_status = ready->add_compute_resources();
    gpu_status->set_resource_id("gpu-0");
    gpu_status->set_accepts_tasks(true);
    auto *stale = client.node_list_result.response.add_nodes();
    *stale = *ready;
    stale->mutable_node()->set_node_id("stale-node");
    stale->set_health(api::NODE_HEALTH_STALE);
    client.node_list_result.response.set_next_page_token("more-nodes");
    client.task_list_result.response.set_next_page_token("more-tasks");
    auto *task = client.task_list_result.response.add_tasks();
    *task = TaskResult("running-task", api::TASK_STATE_RUNNING).task;
    task->set_status_message("ordinary status hidden from the compact list");
    auto *gpu = task->mutable_allocation()->add_compute_resources();
    gpu->set_kind(api::COMPUTE_KIND_GPU);
    gpu->set_utilization_percent(25);
    task->mutable_allocation()->set_node_id("ready-node");
    std::ostringstream output;
    std::ostringstream error;
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) ==
                         ClientExitCode::kSuccess &&
                     client.list_nodes_calls == 1 && client.list_tasks_calls == 1 &&
                     client.last_nodes_request.page_size() == 5 &&
                     client.last_tasks_request.page_size() == 5 &&
                     output.str().find("1 ready / 2 shown (more available)") != std::string::npos &&
                     output.str().find("1 running / 1 shown (more available)") != std::string::npos &&
                     output.str().find("heartbeat timed out") != std::string::npos &&
                     output.str().find("GPU=25/100") != std::string::npos &&
                     output.str().find("CPU 0/1 ready") != std::string::npos &&
                     output.str().find("GPU 1/1 ready") != std::string::npos &&
                     output.str().find("GPU 0/1 ready") != std::string::npos &&
                     output.str().find("ordinary status") == std::string::npos &&
                     output.str().find("last heartbeat") == std::string::npos &&
                     output.str().find("Node details") == std::string::npos &&
                     error.str().empty(),
                 "overview should combine compact pages without counting stale nodes as ready");

    output.str({});
    parsed.command->output_format = ClientOutputFormat::kJson;
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) ==
                     ClientExitCode::kSuccess,
                 "status should support machine-readable output");
    google::protobuf::Struct json;
    const auto json_status = google::protobuf::util::JsonStringToMessage(output.str(), &json);
    ok &= Expect(json_status.ok() && json.fields().count("node_inventory") == 1 &&
                     json.fields().count("task_inventory") == 1 &&
                     output.str().find("more-nodes") != std::string::npos &&
                     output.str().find("more-tasks") != std::string::npos,
                 "status JSON should be one object retaining both opaque page tokens");

    client.task_list_result.call = ControllerCallStatus::Failure(1, "tasks unavailable");
    output.str({});
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) ==
                         ClientExitCode::kRpcFailure &&
                     output.str().empty(),
                 "a second overview RPC failure must not print a partial success");
    client.node_list_result.call = ControllerCallStatus::Failure(1, "nodes unavailable");
    const auto calls = client.list_tasks_calls;
    ok &= Expect(RunClientCommand(client, *parsed.command, output, error) ==
                         ClientExitCode::kRpcFailure &&
                     output.str().empty() &&
                     client.list_tasks_calls == calls,
                 "a first overview RPC failure must stop immediately");
    input.page_token = "ambiguous-token";
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "status must not apply one page token to two inventories");
    return ok;
}

bool TestCompactAndDetailedTables() {
    FakeControllerClient client;
    auto *node = client.node_list_result.response.add_nodes();
    node->mutable_node()->set_node_id("node-a");
    node->mutable_node()->set_accepts_tasks(false);
    node->set_health(api::NODE_HEALTH_HEALTHY);
    ClientCommand command;
    command.kind = ClientCommandKind::kNodes;
    command.output_format = ClientOutputFormat::kTable;
    std::ostringstream output;
    std::ostringstream error;
    bool ok = Expect(RunClientCommand(client, command, output, error) ==
                             ClientExitCode::kSuccess &&
                         output.str().find("draining") != std::string::npos &&
                         output.str().find("REASON") != std::string::npos &&
                         output.str().find("last heartbeat") == std::string::npos,
                     "draining reason should be visible without detailed metadata");
    node->set_workload_health_error("execution is unavailable");
    output.str({});
    ok &= Expect(RunClientCommand(client, command, output, error) ==
                         ClientExitCode::kSuccess &&
                     output.str().find("unhealthy") != std::string::npos &&
                     output.str().find("execution is unavailable") != std::string::npos,
                 "workload health errors must remain visible in the compact table");

    client.fallback_get_result = TaskResult("task-a", api::TASK_STATE_FAILED);
    auto &task = client.fallback_get_result.task;
    task.mutable_placement()->set_node_id("node-a");
    task.mutable_placement()->set_allocation_id("allocation-1");
    task.mutable_placement()->add_cpu_core_ids(7);
    task.mutable_placement()->set_memory_bytes(1'048'576);
    task.set_status_message(std::string(600, 'x') + " diagnostic-tail exit_code=1");
    command.kind = ClientCommandKind::kGet;
    command.task_id = "task-a";
    output.str({});
    ok &= Expect(RunClientCommand(client, command, output, error) ==
                         ClientExitCode::kSuccess &&
                     output.str().find("Task details") != std::string::npos &&
                     output.str().find("last allocation (released)") != std::string::npos &&
                     output.str().find("CPU core IDs") != std::string::npos &&
                     output.str().find("allocation-1") != std::string::npos &&
                     output.str().find("exit_code=1") != std::string::npos &&
                     output.str().find("diagnostic-tail") != std::string::npos,
                 "get should show retained resources and diagnostics beyond the old three-line bound");
    std::istringstream lines(output.str());
    std::size_t table_width = 0;
    for (std::string line; std::getline(lines, line);) {
        if (line.empty() || (line.front() != '|' && line.front() != '+')) {
            table_width = 0;
            continue;
        }
        const auto width = drex::diagnostics::DisplayWidth(line);
        if (table_width == 0) {
            table_width = width;
        }
        ok &= Expect(width == table_width, "all table borders and rows should align");
    }
    output.setstate(std::ios::badbit);
    ok &= Expect(RunClientCommand(client, command, output, error) ==
                     ClientExitCode::kOutputFailure,
                 "tables should preserve output failure exit codes");
    return ok;
}

std::string StripColors(const std::string &text) {
    std::string result;
    for (std::size_t index = 0; index < text.size(); ++index) {
        if (text[index] == '\033' && index + 1 < text.size() && text[index + 1] == '[') {
            const auto end = text.find('m', index + 2);
            if (end != std::string::npos) {
                index = end;
                continue;
            }
        }
        result += text[index];
    }
    return result;
}

bool CheckTableGrid(const std::string &text, std::size_t maximum_width) {
    bool ok = true;
    std::istringstream lines(StripColors(text));
    std::vector<std::size_t> borders;
    for (std::string line; std::getline(lines, line);) {
        ok &= Expect(drex::diagnostics::DisplayWidth(line) <= maximum_width,
                     "no output line should exceed the terminal budget");
        if (line.empty() || (line.front() != '+' && line.front() != '|')) {
            borders.clear();
            continue;
        }
        const char delimiter = line.front();
        std::vector<std::size_t> positions;
        for (std::size_t index = 0; index < line.size(); ++index) {
            if (line[index] == delimiter) {
                positions.push_back(drex::diagnostics::DisplayWidth(
                    std::string_view(line).substr(0, index)));
            }
        }
        if (borders.empty()) {
            borders = positions;
        }
        ok &= Expect(positions == borders,
                     "every vertical boundary must match the header and horizontal rules");
    }
    return ok;
}

bool TestAdaptiveTableAlignment() {
    FakeControllerClient client;
    // Mix wide glyphs, combining marks, modifiers, and flags to catch
    // byte-count-based alignment mistakes. Keep fixtures escaped in source.
    for (const std::string id : {"short", "\u4EFB\u52A1-e\u0301-\U0001F44D\U0001F3FD-\U0001F1E8\U0001F1F3",
                                 "a-task-identifier-that-is-longer-than-thirty-two-columns",
                                 "literal|pipe\n\t\033[31m"}) {
        auto *task = client.task_list_result.response.add_tasks();
        task->mutable_spec()->set_task_id(id);
        task->set_state(api::TASK_STATE_FAILED);
        task->mutable_placement()->set_node_id("\u8BBE\u5907\u8282\u70B9-with-a-long-name");
        task->set_status_message("error: " + std::string(160, 'x'));
    }
    ClientCommand command;
    command.kind = ClientCommandKind::kTasks;
    command.output_format = ClientOutputFormat::kTable;
    bool ok = true;
    for (const std::size_t width : {40, 60, 80, 100, 160, 240}) {
        command.terminal_columns = width;
        for (const bool color : {false, true}) {
            command.rich_output = color;
            for (const bool details : {false, true}) {
                command.details = details;
                std::ostringstream output;
                std::ostringstream error;
                ok &= Expect(RunClientCommand(client, command, output, error) ==
                                     ClientExitCode::kSuccess &&
                                 error.str().empty(),
                             "tables should render at supported terminal widths");
                ok &= CheckTableGrid(output.str(), width);
                if (width == 240 && !details) {
                    ok &= Expect(output.str().find(
                                     "a-task-identifier-that-is-longer-than-thirty-two-columns") !=
                                     std::string::npos,
                                 "columns should grow to fit long identifiers when space permits");
                }
            }
        }
    }
    client.task_list_result.response.clear_tasks();
    command.terminal_columns = 40;
    std::ostringstream empty;
    std::ostringstream error;
    ok &= Expect(RunClientCommand(client, command, empty, error) ==
                     ClientExitCode::kSuccess,
                 "empty tables should still render aligned headers");
    ok &= CheckTableGrid(empty.str(), command.terminal_columns);
    command.terminal_columns = 20;
    empty.str({});
    ok &= Expect(RunClientCommand(client, command, empty, error) ==
                         ClientExitCode::kOutputFailure &&
                     empty.str().empty() &&
                     error.str().find("--output=json") != std::string::npos,
                 "unsupported tiny terminals should not print broken tables");
    command.output_format = ClientOutputFormat::kJson;
    ok &= Expect(RunClientCommand(client, command, empty, error) ==
                     ClientExitCode::kSuccess,
                 "JSON must remain usable at every terminal width");
    return ok;
}

} // namespace

int main() {
    if (TestDailyCommands() && TestFollowSubmission() &&
        TestSubmitParsingAndExecution() && TestGpuSubmitParsing() &&
        TestRuntimeShareCommand() && TestFollowShare() && TestParsingFailures() &&
        TestPoolStatusCommands() && TestSessionTables() && TestDiagnosticTextPresentation() &&
        TestActiveSessions() && TestSessionRates() && TestComputeCapacity() && TestCapacityFollow() && TestWideCharacterTableAlignment() &&
        TestLookupCancelAndWait() &&
        TestRpcFailure() && TestShortCommandsAndOverview() &&
        TestCompactAndDetailedTables() && TestAdaptiveTableAlignment()) {
        std::cout << "client_command_test: PASS\n";
        return 0;
    }
    return 1;
}
