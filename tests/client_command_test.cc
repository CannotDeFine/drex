#include "client/client_command.h"

#include "common/control_limits.h"
#include "common/diagnostic_text.h"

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
    std::deque<TaskCallResult> get_results;
};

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
    if (!parsed.ok()) {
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
            output.str().find("pending") != std::string::npos,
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
    input.memory_bytes = 4'096;
    input.lease_duration_ms = 45'000;

    const auto parsed = ParseClientCommand(input);
    bool ok = Expect(parsed.ok(), "valid submit command should parse");
    if (!parsed.ok()) {
        return false;
    }
    const auto &request = parsed.command->submit_request;
    ok &= Expect(parsed.command->kind == ClientCommandKind::kSubmit,
                 "submit should preserve its command kind");
    ok &= Expect(request.lease_duration_ms() == 45'000 &&
                     request.task().task_id() == "task-submit",
                 "submit should preserve task identity and lease");
    ok &= Expect(request.task().resources().cpu_core_count() == 2 &&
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
    if (!parsed.ok()) {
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
    nodes_input.page_size = 7;
    nodes_input.page_token = "node-page";
    const auto nodes = ParseClientCommand(nodes_input);
    ClientCommandInput tasks_input;
    tasks_input.positional_arguments = {"tasks"};
    tasks_input.page_size = 9;
    tasks_input.page_token = "task-page";
    const auto tasks = ParseClientCommand(tasks_input);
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
    if (!nodes.ok() || !tasks.ok()) {
        return false;
    }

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
                     output.str().find("DReX // RESOURCE POOL / NODES") !=
                         std::string::npos &&
                     output.str().find("\033[1;36m") != std::string::npos &&
                     output.str().find("1 shown  |  1 healthy") !=
                         std::string::npos &&
                     output.str().find("draining") != std::string::npos &&
                     output.str().find("CAPACITY") != std::string::npos &&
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
    const ClientExitCode table_exit =
        RunClientCommand(client, table_tasks, output, error);
    ok &= Expect(table_exit == ClientExitCode::kSuccess &&
                     output.str().find("DReX // RESOURCE POOL / TASKS") !=
                         std::string::npos &&
                     output.str().find("━━━━") != std::string::npos &&
                     output.str().find("\033[") == std::string::npos &&
                     output.str().find("pending") != std::string::npos &&
                     output.str().find("succeeded") != std::string::npos &&
                     output.str().find("node-a") != std::string::npos &&
                     output.str().find("RESOURCES") != std::string::npos &&
                     output.str().find("1 cores / 64 MiB") !=
                         std::string::npos &&
                     output.str().find("compute share  GPU=40/100") !=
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

bool TestDiagnosticTextPresentation() {
    FakeControllerClient client;
    auto *task = client.task_list_result.response.add_tasks();
    task->mutable_spec()->set_task_id("diagnostic-task");
    task->set_state(api::TASK_STATE_FAILED);
    task->set_status_message("阶段一\n\t\x1b[31m\u2028\u2029\u202E" +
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
    return Expect(exit == ClientExitCode::kSuccess && error.str().empty() &&
                      rendered.find(
                          "阶段一\\n\\t\\x1B[31m\\u2028\\u2029\\u202E") !=
                          std::string::npos &&
                      rendered.find('\x1b') == std::string::npos &&
                      rendered.find("use --output=json") !=
                          std::string::npos &&
                      line_count <= 10,
                  "table diagnostics should be safe, UTF-8 preserving, and bounded");
}

bool TestWideCharacterTableAlignment() {
    FakeControllerClient client;
    auto *ascii_task = client.task_list_result.response.add_tasks();
    ascii_task->mutable_spec()->set_task_id("ascii");
    ascii_task->set_state(api::TASK_STATE_PENDING);
    auto *wide_task = client.task_list_result.response.add_tasks();
    wide_task->mutable_spec()->set_task_id("任务一");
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
        if (line.find("任务一") != std::string::npos) {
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

} // namespace

int main() {
    if (TestSubmitParsingAndExecution() && TestGpuSubmitParsing() &&
        TestRuntimeShareCommand() && TestParsingFailures() &&
        TestPoolStatusCommands() && TestDiagnosticTextPresentation() &&
        TestWideCharacterTableAlignment() && TestLookupCancelAndWait() &&
        TestRpcFailure()) {
        std::cout << "client_command_test: PASS\n";
        return 0;
    }
    return 1;
}
