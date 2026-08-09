#include "client/client_command.h"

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

    NodeListCallResult ListNodes() override {
        ++list_nodes_calls;
        return node_list_result;
    }

    TaskListCallResult ListTasks() override {
        ++list_tasks_calls;
        return task_list_result;
    }

    TaskCallResult CancelTask(const std::string &task_id) override {
        ++cancel_calls;
        last_task_id = task_id;
        return cancel_result;
    }

    std::size_t submit_calls{0};
    std::size_t list_nodes_calls{0};
    std::size_t get_calls{0};
    std::size_t list_tasks_calls{0};
    std::size_t cancel_calls{0};
    std::string last_task_id;
    api::SubmitTaskRequest submitted;
    TaskCallResult submit_result;
    TaskCallResult cancel_result;
    TaskCallResult fallback_get_result;
    NodeListCallResult node_list_result;
    TaskListCallResult task_list_result;
    std::deque<TaskCallResult> get_results;
};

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

bool TestParsingFailures() {
    bool ok = true;
    ClientCommandInput input;
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "missing command should be rejected");

    input.positional_arguments = {"unknown"};
    ok &= Expect(!ParseClientCommand(input).ok(),
                 "unknown command should be rejected");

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
    return ok;
}

bool TestPoolStatusCommands() {
    ClientCommandInput nodes_input;
    nodes_input.positional_arguments = {"nodes"};
    nodes_input.output_format = "table";
    nodes_input.rich_output = true;
    const auto nodes = ParseClientCommand(nodes_input);
    ClientCommandInput tasks_input;
    tasks_input.positional_arguments = {"tasks"};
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
    node->mutable_node()->add_compute_resources()->set_kind(
        api::COMPUTE_KIND_GPU);
    node->set_health(api::NODE_HEALTH_HEALTHY);
    node->set_workload_health_error("task isolation cleanup is blocked");
    auto *task = client.task_list_result.response.add_tasks();
    task->mutable_spec()->set_task_id("task-a");
    task->mutable_spec()->mutable_resources()->set_cpu_core_count(2);
    task->mutable_spec()->mutable_resources()->set_memory_bytes(
        4ULL * 1'024 * 1'024 * 1'024);
    task->set_state(api::TASK_STATE_PENDING);
    task->set_status_message("waiting for compatible capacity");

    std::ostringstream output;
    std::ostringstream error;
    ok &= Expect(RunClientCommand(client, *nodes.command, output, error) ==
                         ClientExitCode::kSuccess &&
                     client.list_nodes_calls == 1 &&
                     output.str().find("DReX // RESOURCE POOL / NODES") !=
                         std::string::npos &&
                     output.str().find("\033[1;36m") != std::string::npos &&
                     output.str().find("1 total  |  1 healthy") !=
                         std::string::npos &&
                     output.str().find("draining") != std::string::npos &&
                     output.str().find("CAPACITY") != std::string::npos &&
                     output.str().find("DEVICES") != std::string::npos &&
                     output.str().find("GPU x1") != std::string::npos &&
                     output.str().find("task isolation cleanup") !=
                         std::string::npos,
                 "nodes should expose a compact operator table");
    output.str({});
    output.clear();
    ok &= Expect(RunClientCommand(client, *tasks.command, output, error) ==
                         ClientExitCode::kSuccess &&
                     client.list_tasks_calls == 1 &&
                     output.str().find("\"task_id\": \"task-a\"") !=
                         std::string::npos &&
                     error.str().empty(),
                 "tasks should expose the Controller task inventory");
    output.str({});
    output.clear();
    ClientCommand table_tasks = *tasks.command;
    table_tasks.output_format = ClientOutputFormat::kTable;
    ok &= Expect(RunClientCommand(client, table_tasks, output, error) ==
                         ClientExitCode::kSuccess &&
                     output.str().find("DReX // RESOURCE POOL / TASKS") !=
                         std::string::npos &&
                     output.str().find("━━━━") != std::string::npos &&
                     output.str().find("\033[") == std::string::npos &&
                     output.str().find("pending") != std::string::npos &&
                     output.str().find("2 cores / 4.0 GiB") !=
                         std::string::npos &&
                     output.str().find("waiting for compatible capacity") !=
                         std::string::npos,
                 "tasks should expose a compact operator table");
    return ok;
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
    if (TestSubmitParsingAndExecution() && TestParsingFailures() &&
        TestPoolStatusCommands() && TestLookupCancelAndWait() &&
        TestRpcFailure()) {
        std::cout << "client_command_test: PASS\n";
        return 0;
    }
    return 1;
}
