#include "client/client_command.h"

#include "client/client_output.h"
#include "common/control_limits.h"

#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <ostream>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace drex::client {
namespace {

namespace api = ::drex::control::v1;

struct CommandStreams {
    std::ostream &output;
    std::ostream &error;
};

ClientCommandParseResult ParseFailure(std::string message) {
    return {std::nullopt, std::move(message)};
}

ClientCommandParseResult ParseTaskLookup(const ClientCommandInput &input,
                                         ClientCommandKind kind) {
    if (input.positional_arguments.size() > 2) {
        return ParseFailure("this command accepts one task ID");
    }
    const std::string task_id = input.positional_arguments.size() == 2
                                    ? input.positional_arguments[1]
                                    : input.task_id;
    if (input.positional_arguments.size() == 2 && !input.task_id.empty() &&
        input.task_id != task_id) {
        return ParseFailure("positional task ID conflicts with --task_id");
    }
    if (!control_limits::IsStableIdentifier(task_id)) {
        return ParseFailure("provide a task ID containing 1 to 255 bytes");
    }
    ClientCommand command;
    command.kind = kind;
    command.task_id = task_id;
    return {std::move(command), {}};
}

ClientCommandParseResult ParseList(const ClientCommandInput &input,
                                   ClientCommandKind kind) {
    if (input.positional_arguments.size() != 1) {
        return ParseFailure("this command does not accept arguments");
    }
    if (input.page_size <= 0 ||
        input.page_size > static_cast<std::int64_t>(
                              control_limits::kMaximumListPageSize)) {
        return ParseFailure("--page_size must be between 1 and 64");
    }
    if (!control_limits::IsOptionalStableIdentifier(input.page_token)) {
        return ParseFailure("--page_token must not exceed 255 bytes");
    }
    if (kind == ClientCommandKind::kStatus && !input.page_token.empty()) {
        return ParseFailure("status shows the first page of each inventory; use nodes or tasks with --page_token");
    }
    ClientCommand command;
    command.kind = kind;
    command.page_size = static_cast<std::uint32_t>(input.page_size);
    command.page_token = input.page_token;
    return {std::move(command), {}};
}

ClientCommandParseResult ParseSubmit(const ClientCommandInput &input) {
    if (!control_limits::IsStableIdentifier(input.task_id)) {
        return ParseFailure("--task_id must contain 1 to 255 bytes");
    }
    if (input.positional_arguments.size() < 2) {
        return ParseFailure("submit requires an absolute executable path");
    }
    if (input.positional_arguments[1].empty() ||
        input.positional_arguments[1].front() != '/') {
        return ParseFailure("the task executable must be an absolute path");
    }
    if (input.working_directory.empty() ||
        input.working_directory.front() != '/') {
        return ParseFailure("--working_directory must be an absolute path");
    }
    if (input.cpu_core_count < -1 ||
        input.cpu_core_count > static_cast<std::int64_t>(
                                   control_limits::kMaximumCpuCoreIds)) {
        return ParseFailure("--cpu_core_count must not exceed 65536");
    }
    const std::int64_t cpu_core_count = input.cpu_core_count == -1
                                            ? (input.gpu_count > 0 ? 0 : 1)
                                            : input.cpu_core_count;
    if (input.cpu_utilization_percent < 0 || input.cpu_utilization_percent > 100 ||
        (cpu_core_count == 0 && input.cpu_utilization_percent != 0)) {
        return ParseFailure("--cpu_util must be 1..100 for a CPU allocation, or zero for legacy behavior");
    }
    if ((cpu_core_count == 0) != (input.memory_bytes == 0) ||
        (cpu_core_count == 0 && input.gpu_count == 0)) {
        return ParseFailure(
            "request positive CPU cores and host memory together, or GPU resources without host limits");
    }
    const bool has_gpu_constraints =
        !input.gpu_profile.empty() || !input.gpu_minimum_tier.empty() ||
        input.gpu_memory_bytes != 0 || input.gpu_compute_units != 0 ||
        input.gpu_share != 0;
    if (input.gpu_count < 0 || input.gpu_count > 1) {
        return ParseFailure(
            "--gpu_count must be 0 or 1 for the current XSched backend");
    }
    if (input.gpu_count == 0 && has_gpu_constraints) {
        return ParseFailure(
            "--gpu_count=1 is required when GPU constraints are specified");
    }
    if (!control_limits::IsOptionalStableIdentifier(input.gpu_profile)) {
        return ParseFailure("--gpu_profile must not exceed 255 bytes");
    }
    api::ComputeTier gpu_minimum_tier =
        api::COMPUTE_TIER_UNSPECIFIED;
    if (!input.gpu_minimum_tier.empty()) {
        if (input.gpu_minimum_tier == "low") {
            gpu_minimum_tier = api::COMPUTE_TIER_LOW;
        } else if (input.gpu_minimum_tier == "medium") {
            gpu_minimum_tier = api::COMPUTE_TIER_MEDIUM;
        } else if (input.gpu_minimum_tier == "high") {
            gpu_minimum_tier = api::COMPUTE_TIER_HIGH;
        } else {
            return ParseFailure(
                "--gpu_minimum_tier must be low, medium, or high");
        }
    }
    if (input.gpu_compute_units < 0 ||
        input.gpu_compute_units > std::numeric_limits<std::uint32_t>::max()) {
        return ParseFailure(
            "--gpu_compute_units must fit an unsigned 32-bit integer");
    }
    if (input.gpu_count == 1 &&
        (input.gpu_share <= 0 || input.gpu_share > 100)) {
        return ParseFailure(
            "GPU submit requires --gpu_share between 1 and 100");
    }
    if (input.lease_duration_ms <= 0) {
        return ParseFailure("--lease_duration_ms must be positive");
    }
    if (input.positional_arguments.size() - 1 >
            control_limits::kMaximumArguments ||
        input.environment.size() >
            control_limits::kMaximumEnvironmentEntries) {
        return ParseFailure(
            "process argv and environment exceed their allowed counts");
    }
    std::size_t process_bytes = input.working_directory.size();
    for (auto argument = std::next(input.positional_arguments.begin());
         argument != input.positional_arguments.end(); ++argument) {
        if (argument->size() > control_limits::kMaximumArgumentBytes ||
            argument->find('\0') != std::string::npos) {
            return ParseFailure(
                "process arguments must be bounded and contain no NUL bytes");
        }
        process_bytes += argument->size();
    }
    if (input.working_directory.size() >
            control_limits::kMaximumArgumentBytes ||
        input.working_directory.find('\0') != std::string::npos) {
        return ParseFailure(
            "--working_directory must be bounded and contain no NUL bytes");
    }
    for (const auto &[key, value] : input.environment) {
        if (key.empty() ||
            key.size() > control_limits::kMaximumEnvironmentKeyBytes ||
            key.find('=') != std::string::npos ||
            key.find('\0') != std::string::npos ||
            value.size() >
                control_limits::kMaximumEnvironmentValueBytes ||
            value.find('\0') != std::string::npos) {
            return ParseFailure(
                "process environment contains an invalid key or value");
        }
        process_bytes += key.size() + value.size();
    }
    if (process_bytes > control_limits::kMaximumProcessBytes) {
        return ParseFailure("process specification exceeds 65536 bytes");
    }

    ClientCommand command;
    command.kind = ClientCommandKind::kSubmit;
    auto *request = &command.submit_request;
    request->set_lease_duration_ms(
        static_cast<std::uint64_t>(input.lease_duration_ms));
    auto *task = request->mutable_task();
    task->set_task_id(input.task_id);
    task->mutable_resources()->set_cpu_core_count(
        static_cast<std::uint32_t>(cpu_core_count));
    task->mutable_resources()->set_cpu_utilization_percent(
        static_cast<std::uint32_t>(input.cpu_utilization_percent));
    task->mutable_resources()->set_memory_bytes(input.memory_bytes);
    if (input.gpu_count == 1) {
        auto *gpu = task->mutable_resources()->add_compute_resources();
        gpu->set_kind(api::COMPUTE_KIND_GPU);
        gpu->set_count(1);
        gpu->set_minimum_tier(gpu_minimum_tier);
        gpu->set_profile(input.gpu_profile);
        gpu->set_memory_bytes(input.gpu_memory_bytes);
        gpu->set_compute_units(
            static_cast<std::uint32_t>(input.gpu_compute_units));
        gpu->set_utilization_percent(
            static_cast<std::uint32_t>(input.gpu_share));
    }
    auto *process = task->mutable_process();
    for (auto argument = std::next(input.positional_arguments.begin());
         argument != input.positional_arguments.end(); ++argument) {
        process->add_argv(*argument);
    }
    process->set_working_directory(input.working_directory);
    process->mutable_environment()->insert(input.environment.begin(),
                                           input.environment.end());
    return {std::move(command), {}};
}

ClientCommandParseResult ParseWait(const ClientCommandInput &input) {
    ClientCommandParseResult parsed =
        ParseTaskLookup(input, ClientCommandKind::kWait);
    if (!parsed.ok()) {
        return parsed;
    }
    if (input.poll_interval_ms <= 0) {
        return ParseFailure("--poll_interval_ms must be positive");
    }
    if (input.wait_timeout_ms < 0) {
        return ParseFailure("--wait_timeout_ms must not be negative");
    }
    parsed.command->poll_interval =
        std::chrono::milliseconds(input.poll_interval_ms);
    parsed.command->wait_timeout =
        std::chrono::milliseconds(input.wait_timeout_ms);
    return parsed;
}

ClientCommandParseResult ParseShare(const ClientCommandInput &input) {
    ClientCommandParseResult parsed =
        ParseTaskLookup(input, ClientCommandKind::kShare);
    if (!parsed.ok()) {
        return parsed;
    }
    if (input.compute_share <= 0 || input.compute_share > 100) {
        return ParseFailure("--compute_share must be between 1 and 100");
    }
    if (!control_limits::IsOptionalStableIdentifier(input.resource_id)) {
        return ParseFailure("--resource_id must not exceed 255 bytes");
    }
    auto *request = &parsed.command->share_request;
    request->set_task_id(parsed.command->task_id);
    request->set_resource_id(input.resource_id);
    request->set_utilization_percent(
        static_cast<std::uint32_t>(input.compute_share));
    request->set_expected_revision(input.expected_revision);
    return parsed;
}

ClientCommandParseResult ApplyOutputFormat(ClientCommandParseResult parsed,
                                           const std::string &format,
                                           bool rich_output, bool details,
                                           std::size_t terminal_columns) {
    if (!parsed.ok()) {
        return parsed;
    }
    parsed.command->terminal_columns = terminal_columns;
    parsed.command->details = details || parsed.command->kind == ClientCommandKind::kGet;
    if (format == "json" || format == "auto") {
        parsed.command->output_format = ClientOutputFormat::kJson;
        parsed.command->rich_output = false;
        return parsed;
    }
    if (format == "table") {
        parsed.command->output_format = ClientOutputFormat::kTable;
        parsed.command->rich_output = rich_output;
        return parsed;
    }
    return ParseFailure("--output must be auto, table, or json");
}

ClientExitCode ReportRpcFailure(const ControllerCallStatus &call,
                                CommandStreams streams) {
    streams.error << "Controller RPC failed (" << call.error_code
                  << "): " << call.message << '\n';
    return ClientExitCode::kRpcFailure;
}

ClientTableOptions TableOptions(const ClientCommand &command) {
    return {command.rich_output,
            command.details || command.kind == ClientCommandKind::kGet,
            command.terminal_columns};
}

ClientExitCode FinishCall(const TaskCallResult &result,
                          const ClientCommand &command, CommandStreams streams) {
    if (!result.call.ok()) {
        return ReportRpcFailure(result.call, streams);
    }
    std::string output_error;
    if (!PrintTaskOutput(result.task, command.output_format, TableOptions(command),
                         streams.output, &output_error)) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode FinishNodeListCall(const NodeListCallResult &result,
                                  const ClientCommand &command, CommandStreams streams) {
    if (!result.call.ok()) {
        return ReportRpcFailure(result.call, streams);
    }
    std::string output_error;
    const bool printed = command.output_format == ClientOutputFormat::kJson
                             ? PrintMessage(result.response, streams.output, &output_error)
                             : PrintNodesTable(result.response, TableOptions(command),
                                               streams.output, &output_error);
    if (!printed) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode FinishTaskListCall(const TaskListCallResult &result,
                                  const ClientCommand &command, CommandStreams streams) {
    if (!result.call.ok()) {
        return ReportRpcFailure(result.call, streams);
    }
    std::string output_error;
    bool printed = false;
    if (command.output_format == ClientOutputFormat::kJson) {
        printed = PrintMessage(result.response, streams.output, &output_error);
    } else {
        std::vector<const api::TaskRecord *> tasks;
        tasks.reserve(static_cast<std::size_t>(result.response.tasks_size()));
        for (const auto &task : result.response.tasks()) {
            tasks.push_back(&task);
        }
        printed = PrintTasksTable(tasks, TableOptions(command), streams.output,
                                  &output_error, result.response.next_page_token());
    }
    if (!printed) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode ShowStatus(ControllerClient &client, const ClientCommand &command,
                          CommandStreams streams) {
    api::ListNodesRequest nodes_request;
    nodes_request.set_page_size(command.page_size);
    const auto nodes = client.ListNodes(nodes_request);
    if (!nodes.call.ok()) {
        return ReportRpcFailure(nodes.call, streams);
    }
    api::ListTasksRequest tasks_request;
    tasks_request.set_page_size(command.page_size);
    const auto tasks = client.ListTasks(tasks_request);
    if (!tasks.call.ok()) {
        return ReportRpcFailure(tasks.call, streams);
    }
    // Avoid success-looking partial output if either inventory request fails.
    std::ostringstream rendered;
    CommandStreams buffered{rendered, streams.error};
    if (command.output_format == ClientOutputFormat::kJson) {
        rendered << "{\"node_inventory\": ";
    }
    const auto node_status = FinishNodeListCall(nodes, command, buffered);
    if (node_status != ClientExitCode::kSuccess) {
        return node_status;
    }
    rendered << (command.output_format == ClientOutputFormat::kJson
                     ? ", \"task_inventory\": "
                     : "\n");
    const auto task_status = FinishTaskListCall(tasks, command, buffered);
    if (task_status != ClientExitCode::kSuccess) {
        return task_status;
    }
    if (command.output_format == ClientOutputFormat::kJson) {
        rendered << "}\n";
    }
    streams.output << rendered.str();
    if (!streams.output) {
        streams.error << "failed to write Controller response\n";
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode WaitForTask(ControllerClient &client, const ClientCommand &command,
                           CommandStreams streams) {
    const auto started = std::chrono::steady_clock::now();
    while (true) {
        TaskCallResult result = client.GetTask(command.task_id);
        if (!result.call.ok()) {
            return FinishCall(result, command, streams);
        }
        if (IsTerminalTaskState(result.task.state())) {
            const auto state = result.task.state();
            const auto printed = FinishCall(result, command, streams);
            if (printed != ClientExitCode::kSuccess) {
                return printed;
            }
            return state == api::TASK_STATE_SUCCEEDED
                       ? ClientExitCode::kSuccess
                       : ClientExitCode::kTaskUnsuccessful;
        }
        const auto elapsed = std::chrono::steady_clock::now() - started;
        if (command.wait_timeout.count() != 0 && elapsed >= command.wait_timeout) {
            streams.error << "timed out waiting for task " << command.task_id << '\n';
            return ClientExitCode::kWaitTimeout;
        }
        auto delay = command.poll_interval;
        if (command.wait_timeout.count() != 0) {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                command.wait_timeout - elapsed);
            delay = std::min(delay, std::max(remaining, std::chrono::milliseconds(1)));
        }
        std::this_thread::sleep_for(delay);
    }
}

} // namespace

bool ClientCommandParseResult::ok() const { return command.has_value(); }

ClientCommandParseResult ParseClientCommand(const ClientCommandInput &input) {
    if (input.positional_arguments.empty()) {
        return ParseFailure(
            "a command is required: status, submit, nodes, get, tasks, cancel, share, or wait");
    }

    const std::string &name = input.positional_arguments.front();
    if (name == "submit") {
        return ApplyOutputFormat(ParseSubmit(input), input.output_format,
                                 input.rich_output, input.details, input.terminal_columns);
    }
    if (name == "status") {
        return ApplyOutputFormat(ParseList(input, ClientCommandKind::kStatus),
                                 input.output_format, input.rich_output, input.details, input.terminal_columns);
    }
    if (name == "nodes") {
        return ApplyOutputFormat(ParseList(input, ClientCommandKind::kNodes),
                                 input.output_format, input.rich_output, input.details, input.terminal_columns);
    }
    if (name == "get") {
        return ApplyOutputFormat(
            ParseTaskLookup(input, ClientCommandKind::kGet),
            input.output_format, input.rich_output, input.details, input.terminal_columns);
    }
    if (name == "tasks") {
        return ApplyOutputFormat(ParseList(input, ClientCommandKind::kTasks),
                                 input.output_format, input.rich_output, input.details, input.terminal_columns);
    }
    if (name == "cancel") {
        return ApplyOutputFormat(
            ParseTaskLookup(input, ClientCommandKind::kCancel),
            input.output_format, input.rich_output, input.details, input.terminal_columns);
    }
    if (name == "share") {
        return ApplyOutputFormat(ParseShare(input), input.output_format,
                                 input.rich_output, input.details, input.terminal_columns);
    }
    if (name == "wait") {
        return ApplyOutputFormat(ParseWait(input), input.output_format,
                                 input.rich_output, input.details, input.terminal_columns);
    }
    return ParseFailure("unknown command '" + name +
                        "'; expected status, submit, nodes, get, tasks, cancel, share, or wait");
}

ClientExitCode RunClientCommand(ControllerClient &client,
                                const ClientCommand &command,
                                std::ostream &output, std::ostream &error) {
    CommandStreams streams{output, error};
    switch (command.kind) {
    case ClientCommandKind::kStatus:
        return ShowStatus(client, command, streams);
    case ClientCommandKind::kSubmit:
        return FinishCall(client.SubmitTask(command.submit_request),
                          command, streams);
    case ClientCommandKind::kNodes: {
        api::ListNodesRequest request;
        request.set_page_size(command.page_size);
        request.set_page_token(command.page_token);
        const NodeListCallResult result = client.ListNodes(request);
        return FinishNodeListCall(result, command, streams);
    }
    case ClientCommandKind::kGet:
        return FinishCall(client.GetTask(command.task_id),
                          command, streams);
    case ClientCommandKind::kTasks: {
        api::ListTasksRequest request;
        request.set_page_size(command.page_size);
        request.set_page_token(command.page_token);
        const TaskListCallResult result = client.ListTasks(request);
        return FinishTaskListCall(result, command, streams);
    }
    case ClientCommandKind::kCancel:
        return FinishCall(client.CancelTask(command.task_id),
                          command, streams);
    case ClientCommandKind::kShare:
        return FinishCall(
            client.UpdateTaskComputeShare(command.share_request),
            command, streams);
    case ClientCommandKind::kWait:
        return WaitForTask(client, command, streams);
    }
    error << "unsupported client command\n";
    return ClientExitCode::kUsage;
}

bool IsTerminalTaskState(api::TaskState state) {
    return state == api::TASK_STATE_SUCCEEDED ||
           state == api::TASK_STATE_FAILED ||
           state == api::TASK_STATE_CANCELED ||
           state == api::TASK_STATE_EXPIRED;
}

} // namespace drex::client
