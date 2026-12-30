#include "client/client_command.h"

#include "client/client_output.h"
#include "client/compute_output.h"
#include "common/control_limits.h"
#include "common/diagnostic_text.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <iomanip>
#include <iterator>
#include <limits>
#include <ostream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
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
        return ParseFailure(input.positional_arguments.front() + " requires an absolute executable path");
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
                                            ? (input.gpu_count > 0 || input.dpu ? 0 : 1)
                                            : input.cpu_core_count;
    if (input.cpu_utilization_percent < 0 || input.cpu_utilization_percent > 100 ||
        (cpu_core_count == 0 && input.cpu_utilization_percent != 0)) {
        return ParseFailure("--cpu_util must be 1..100 for a CPU allocation, or zero for legacy behavior");
    }
    if ((cpu_core_count == 0) != (input.memory_bytes == 0) ||
        (cpu_core_count == 0 && input.gpu_count == 0 && !input.dpu)) {
        return ParseFailure(
            "request positive CPU cores and host memory together, or an accelerator without host limits");
    }
    const bool has_gpu_constraints =
        !input.gpu_profile.empty() || !input.gpu_minimum_tier.empty() ||
        input.gpu_memory_bytes != 0 || input.gpu_compute_units != 0 ||
        input.gpu_share != 0;
    if (input.dpu && (has_gpu_constraints || input.gpu_count != 0 || input.gpu ||
                      *input.dpu < 1 || *input.dpu > 100)) {
        return ParseFailure("--dpu requires a weight from 1 to 100 and cannot be combined with GPU options");
    }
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
    command.task_id = input.task_id;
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
    if (input.dpu) {
        auto *dpu = task->mutable_resources()->add_compute_resources();
        dpu->set_kind(api::COMPUTE_KIND_DPU);
        dpu->set_count(1);
        dpu->set_utilization_percent(static_cast<std::uint32_t>(*input.dpu));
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

ClientCommandParseResult WithPolling(ClientCommandParseResult parsed,
                                     const ClientCommandInput &input) {
    if (!parsed.command.has_value()) {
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
    parsed.command->follow = input.follow;
    return parsed;
}

std::optional<std::uint64_t> ParseAmount(std::string_view text) {
    std::uint64_t value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value == 0) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::uint64_t> RunMemory(std::string_view text) {
    if (text.empty()) {
        return 512ULL << 20;
    }
    const char unit = text.back();
    if (unit != 'M' && unit != 'G') {
        return std::nullopt;
    }
    const auto value = ParseAmount(text.substr(0, text.size() - 1));
    const unsigned shift = unit == 'M' ? 20 : 30;
    if (!value || *value > (std::numeric_limits<std::uint64_t>::max() >> shift)) {
        return std::nullopt;
    }
    return *value << shift;
}

ClientCommandParseResult ParseRun(ClientCommandInput &input) {
    if (!input.directory.empty() && !input.working_directory.empty()) {
        return ParseFailure("choose either --dir or --working_directory");
    }
    if (input.working_directory.empty()) {
        input.working_directory = input.directory;
    }
    if (input.working_directory.empty() || input.working_directory.front() != '/') {
        return ParseFailure("run requires an absolute Agent directory via --dir or DREX_WORKDIR");
    }
    if (input.gpu) {
        if (input.gpu_count != 0 || input.gpu_share != 0) {
            return ParseFailure("use --gpu alone or --gpu_count with --gpu_share");
        }
        if (*input.gpu < 1 || *input.gpu > 100) {
            return ParseFailure("--gpu must be between 1 and 100");
        }
        input.gpu_count = 1;
        input.gpu_share = *input.gpu;
    }
    if (!input.memory.empty() && input.memory_bytes != 0) {
        return ParseFailure("choose either --mem or --memory_bytes");
    }
    // Match submit: accelerator-only work reserves no host capacity unless
    // the caller asks for memory or cores.
    const bool accelerator_only = (input.gpu_count > 0 || input.dpu) && input.memory.empty() &&
                                  input.memory_bytes == 0 && input.cpu_core_count <= 0;
    if (input.memory_bytes == 0 && !accelerator_only) {
        const auto bytes = RunMemory(input.memory);
        if (!bytes) {
            return ParseFailure("--mem requires a positive size such as 512M or 2G");
        }
        input.memory_bytes = *bytes;
    }
    if (input.memory_bytes != 0 && input.cpu_core_count == -1) {
        input.cpu_core_count = 1;
    }
    if (input.task_id.empty()) {
        std::random_device random;
        std::ostringstream id;
        id << "job-" << std::hex << std::setfill('0') << std::setw(8) << random()
           << std::setw(8) << random();
        input.task_id = id.str();
    }
    return ParseSubmit(input);
}

ClientCommandParseResult ParseShare(const ClientCommandInput &input) {
    ClientCommandParseResult parsed =
        ParseTaskLookup(input, ClientCommandKind::kShare);
    if (!parsed.command) {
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
    if (!parsed.command) {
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
                  << "): " << diagnostics::FormatValue(call.message, 1024) << '\n';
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

bool PauseBeforePoll(const ClientCommand &command, std::chrono::steady_clock::time_point started) {
    auto delay = command.poll_interval;
    if (command.wait_timeout.count() != 0) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - started);
        if (elapsed >= command.wait_timeout) {
            return false;
        }
        delay = std::min(delay, command.wait_timeout - elapsed);
    }
    std::this_thread::sleep_for(delay);
    return true;
}

bool PrintComputeAdmission(const api::ComputeAdmissionResponse &response, const ClientTableOptions &options,
                           std::ostream &output, std::string *error) {
    api::ListNodesResponse nodes;
    *nodes.add_nodes() = response.node();
    ClientTableOptions table = options;
    table.details = true;
    return PrintNodesTable(nodes, table, output, error);
}

ClientExitCode FinishAdmission(const api::ComputeAdmissionResponse &response, const ClientCommand &command,
                               CommandStreams streams) {
    std::string output_error;
    const bool printed = command.output_format == ClientOutputFormat::kJson
                             ? PrintMessage(response, streams.output, &output_error)
                             : PrintComputeAdmission(response, TableOptions(command), streams.output, &output_error);
    if (!printed) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode SetComputeAdmission(ControllerClient &client, const ClientCommand &command, CommandStreams streams) {
    auto request = command.admission_request;
    const bool drain = request.drain();
    const auto started = std::chrono::steady_clock::now();
    std::string instance;
    while (true) {
        const auto result = client.ComputeAdmission(request);
        if (!result.call.ok()) {
            return ReportRpcFailure(result.call, streams);
        }
        const auto &node = result.response.node();
        if (!result.response.has_idle() || node.node().node_id() != request.node_id() ||
            !node.node().compute_sessions_only() || node.agent_instance_id().empty()) {
            streams.error << "invalid compute admission reply\n";
            return ClientExitCode::kRpcFailure;
        }
        if (node.compute_drain_requested() != drain || (drain && node.node().accepts_tasks()) ||
            (!instance.empty() && node.agent_instance_id() != instance)) {
            streams.error << "compute admission changed or Agent replaced; check drex nodes\n";
            return ClientExitCode::kTaskUnsuccessful;
        }
        if (!command.follow || result.response.idle()) {
            return FinishAdmission(result.response, command, streams);
        }
        if (instance.empty()) {
            instance = node.agent_instance_id();
            // Apply the hold once. A concurrent resume must not be undone by polling.
            request.clear_drain();
            streams.error << "draining " << diagnostics::FormatValue(request.node_id(), 1024)
                          << "; waiting for outstanding sessions\n";
        }
        if (!PauseBeforePoll(command, started)) {
            streams.error << "timed out waiting for idle; drain not reverted\n";
            return ClientExitCode::kWaitTimeout;
        }
    }
}

template <typename Render>
ClientExitCode ShowSnapshots(const ClientCommand &command, CommandStreams streams, Render render) {
    const auto started = std::chrono::steady_clock::now();
    std::size_t lines = 0;
    do {
        std::ostringstream frame;
        const auto result = render(frame);
        if (result != ClientExitCode::kSuccess) {
            return result;
        }
        const auto text = frame.str();
        if (command.rich_output && command.follow && lines != 0) {
            streams.output << "\033[" << lines << "A\r\033[J";
        }
        if (!(streams.output << text << std::flush)) {
            streams.error << "failed to write compute snapshot\n";
            return ClientExitCode::kOutputFailure;
        }
        lines = static_cast<std::size_t>(std::count(text.begin(), text.end(), '\n'));
    } while (command.follow && PauseBeforePoll(command, started));
    return ClientExitCode::kSuccess;
}

ClientExitCode ShowCapacity(ControllerClient &client, const ClientCommand &command, CommandStreams streams) {
    api::GetComputePoolResponse previous;
    return ShowSnapshots(command, streams, [&](std::ostream &frame) {
        auto sample = client.GetComputePool();
        if (!sample.call.ok()) {
            return ReportRpcFailure(sample.call, streams);
        }
        std::string error;
        const bool ok = command.output_format == ClientOutputFormat::kJson
                            ? PrintMessage(sample.response, frame, &error, !command.follow)
                            : PrintCapacityTable(sample.response, command.rich_output, frame, &error,
                                                 command.follow ? &previous : nullptr);
        if (!ok) {
            streams.error << error << '\n';
            return ClientExitCode::kOutputFailure;
        }
        previous.Swap(&sample.response);
        return ClientExitCode::kSuccess;
    });
}

ClientExitCode ShowSessions(ControllerClient &client, const ClientCommand &command, CommandStreams streams) {
    api::ListTasksResponse previous;
    api::ListTasksRequest request;
    request.set_page_size(command.page_size);
    request.set_page_token(command.page_token);
    request.set_active_compute_only(true);
    return ShowSnapshots(command, streams, [&](std::ostream &frame) {
        auto result = client.ListTasks(request);
        if (!result.call.ok()) {
            return ReportRpcFailure(result.call, streams);
        }
        const auto &page = result.response;
        if (!page.active_compute_only()) {
            streams.error << "sessions requires a Controller with active compute filtering\n";
            return ClientExitCode::kRpcFailure;
        }
        for (const auto &task : page.tasks()) {
            if (!IsComputeSession(task) || IsTerminalTaskState(task.state()) || task.state() == api::TASK_STATE_UNSPECIFIED) {
                streams.error << "unexpected task in active compute response\n";
                return ClientExitCode::kRpcFailure;
            }
        }
        std::string error;
        const bool ok = command.output_format == ClientOutputFormat::kJson
                            ? PrintMessage(page, frame, &error, !command.follow)
                            : PrintSessionsTable(page, command.rich_output, frame, &error, previous, command.follow);
        if (!ok) {
            streams.error << error << '\n';
            return ClientExitCode::kOutputFailure;
        }
        if (command.follow && command.output_format != ClientOutputFormat::kJson) {
            previous.Swap(&result.response);
        }
        return ClientExitCode::kSuccess;
    });
}

bool SameShareRevision(const api::TaskRecord &task, const api::UpdateTaskComputeShareRequest &request,
                       const api::TaskComputeShareUpdate &initial) {
    const auto &update = task.compute_share_update();
    return task.spec().task_id() == request.task_id() && task.state() == api::TASK_STATE_RUNNING &&
           !initial.allocation_id().empty() && task.allocation().allocation_id() == initial.allocation_id() &&
           update.allocation_id() == initial.allocation_id() && update.revision() != 0 &&
           update.revision() == initial.revision() && update.resource_id() == initial.resource_id() &&
           (request.resource_id().empty() || update.resource_id() == request.resource_id()) &&
           update.target_utilization_percent() == request.utilization_percent();
}

bool AppliedShare(const api::TaskRecord &task) {
    const auto &update = task.compute_share_update();
    const auto &resources = task.allocation().compute_resources();
    return update.state() == api::TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED &&
           std::any_of(resources.begin(), resources.end(), [&](const auto &resource) {
               return resource.resource_id() == update.resource_id() &&
                      resource.utilization_percent() == update.target_utilization_percent();
           });
}

ClientExitCode UpdateShare(ControllerClient &client, const ClientCommand &command, CommandStreams streams) {
    const auto started = std::chrono::steady_clock::now();
    const auto &request = command.share_request;
    auto result = client.UpdateTaskComputeShare(request);
    if (!command.follow || !result.call.ok()) {
        return FinishCall(result, command, streams);
    }
    const auto initial = result.task.compute_share_update();
    for (;;) {
        const auto &update = result.task.compute_share_update();
        const bool matches = SameShareRevision(result.task, request, initial);
        if (!matches || update.state() != api::TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING) {
            const auto printed = FinishCall(result, command, streams);
            if (printed != ClientExitCode::kSuccess) {
                return printed;
            }
            if (matches && AppliedShare(result.task)) {
                return ClientExitCode::kSuccess;
            }
            streams.error << "share revision " << initial.revision()
                          << " was not confirmed for this running allocation\n";
            return ClientExitCode::kTaskUnsuccessful;
        }
        if (!PauseBeforePoll(command, started)) {
            streams.error << "timed out waiting for share revision " << initial.revision()
                          << "; check drex status " << diagnostics::FormatValue(request.task_id(), 1024) << '\n';
            return ClientExitCode::kWaitTimeout;
        }
        result = client.GetTask(request.task_id());
        if (!result.call.ok()) {
            return ReportRpcFailure(result.call, streams);
        }
    }
}

ClientExitCode WaitForTask(ControllerClient &client,
                           const ClientCommand &command,
                           CommandStreams streams,
                           std::optional<TaskCallResult> submitted = std::nullopt) {
    const auto started = std::chrono::steady_clock::now();
    auto result = submitted ? std::move(*submitted) : client.GetTask(command.task_id);
    std::string previous;
    while (true) {
        if (!result.call.ok()) {
            return FinishCall(result, command, streams);
        }
        if (IsTerminalTaskState(result.task.state())) {
            const api::TaskState state = result.task.state();
            const auto printed = FinishCall(result, command, streams);
            if (printed != ClientExitCode::kSuccess) {
                return printed;
            }
            return state == api::TASK_STATE_SUCCEEDED
                       ? ClientExitCode::kSuccess
                       : ClientExitCode::kTaskUnsuccessful;
        }
        if (command.follow) {
            const std::string progress = TaskProgress(result.task);
            if (progress != previous) {
                streams.error << progress << '\n' << std::flush;
                previous = progress;
            }
        }

        if (!PauseBeforePoll(command, started)) {
            streams.error << "timed out waiting for task " << diagnostics::FormatValue(command.task_id, 1024)
                          << '\n';
            return ClientExitCode::kWaitTimeout;
        }

        result = client.GetTask(command.task_id);
    }
}

} // namespace

bool ClientCommandParseResult::ok() const { return command.has_value(); }

ClientCommandParseResult ParseClientCommand(ClientCommandInput input) {
    if (input.positional_arguments.empty()) {
        return ParseFailure("a command is required; run drex --help for the list");
    }

    auto &args = input.positional_arguments;
    const auto finish = [&input](ClientCommandParseResult parsed) {
        return ApplyOutputFormat(std::move(parsed), input.output_format, input.rich_output,
                                 input.details, input.terminal_columns);
    };
    const std::string name = args.front();
    if (name != "run" && (input.gpu || input.dpu || !input.directory.empty() || !input.memory.empty())) {
        return ParseFailure("--dir, --mem, --gpu and --dpu are options for run");
    }
    if (name == "run" || name == "submit") {
        auto parsed = name == "run" ? ParseRun(input) : ParseSubmit(input);
        if (input.follow) {
            parsed = WithPolling(std::move(parsed), input);
        }
        return finish(std::move(parsed));
    }
    if (name == "drain" || name == "resume") {
        if (args.size() != 2 || !control_limits::IsStableIdentifier(args.back()) || !input.task_id.empty() ||
            !input.page_token.empty() || (input.follow && name != "drain")) {
            return ParseFailure("expected drain NODE [--follow] or resume NODE");
        }
        ClientCommand command;
        command.kind = ClientCommandKind::kComputeAdmission;
        command.admission_request.set_node_id(args.back());
        command.admission_request.set_drain(name == "drain");
        ClientCommandParseResult parsed{std::move(command), {}};
        if (input.follow) {
            if (input.poll_interval_ms < 50) {
                return ParseFailure("drain --follow requires at least 50 ms between samples");
            }
            parsed = WithPolling(std::move(parsed), input);
        }
        return finish(std::move(parsed));
    }
    if (name == "sessions") {
        if (!input.task_id.empty()) {
            return ParseFailure("sessions takes no task ID; use status ID");
        }
        auto parsed = ParseList(input, ClientCommandKind::kSessions);
        if (input.follow) {
            if (input.poll_interval_ms < 50) {
                return ParseFailure("sessions --follow requires at least 50 ms between samples");
            }
            parsed = WithPolling(std::move(parsed), input);
        }
        return finish(std::move(parsed));
    }
    if (input.follow && name != "share" && name != "capacity") {
        return ParseFailure("--follow requires run, submit, capacity, sessions, drain or share");
    }
    if (name == "share" && args.size() == 3) {
        const auto amount = ParseAmount(args.back());
        if (!amount || *amount > 100 || input.compute_share != 0) {
            return ParseFailure("share requires one target between 1 and 100");
        }
        input.compute_share = static_cast<std::int64_t>(*amount);
        args.pop_back();
    }
    if (name == "capacity") {
        if (args.size() != 1 || !input.task_id.empty() || !input.page_token.empty()) {
            return ParseFailure("capacity takes no arguments, task ID or page token");
        }
        ClientCommand command;
        command.kind = ClientCommandKind::kCapacity;
        ClientCommandParseResult parsed{std::move(command), {}};
        if (input.follow) {
            if (input.poll_interval_ms < 50) {
                return ParseFailure("capacity --follow requires at least 50 ms between samples");
            }
            parsed = WithPolling(std::move(parsed), input);
        }
        return finish(std::move(parsed));
    }
    if (name == "nodes") {
        return finish(ParseList(input, ClientCommandKind::kNodes));
    }
    if (name == "get" || (name == "status" && (args.size() > 1 || !input.task_id.empty()))) {
        return finish(
            ParseTaskLookup(input, ClientCommandKind::kGet));
    }
    if (name == "status") {
        return finish(ParseList(input, ClientCommandKind::kStatus));
    }
    if (name == "tasks") {
        return finish(ParseList(input, ClientCommandKind::kTasks));
    }
    if (name == "cancel") {
        return finish(
            ParseTaskLookup(input, ClientCommandKind::kCancel));
    }
    if (name == "share") {
        auto parsed = ParseShare(input);
        if (input.follow) {
            parsed = WithPolling(std::move(parsed), input);
        }
        return finish(std::move(parsed));
    }
    if (name == "wait" || name == "watch") {
        input.follow = name == "watch";
        return finish(
            WithPolling(ParseTaskLookup(input, ClientCommandKind::kWait), input));
    }
    return ParseFailure("unknown command '" + name + "'");
}

ClientExitCode RunClientCommand(ControllerClient &client,
                                const ClientCommand &command,
                                std::ostream &output, std::ostream &error) {
    CommandStreams streams{output, error};
    switch (command.kind) {
    case ClientCommandKind::kStatus:
        return ShowStatus(client, command, streams);
    case ClientCommandKind::kSubmit: {
        auto result = client.SubmitTask(command.submit_request);
        if (!result.call.ok()) {
            streams.error << "task " << diagnostics::FormatValue(command.task_id, 1024) << '\n';
        }
        if (command.follow) {
            return WaitForTask(client, command, streams, std::move(result));
        }
        return FinishCall(result, command, streams);
    }
    case ClientCommandKind::kNodes: {
        api::ListNodesRequest request;
        request.set_page_size(command.page_size);
        request.set_page_token(command.page_token);
        const NodeListCallResult result = client.ListNodes(request);
        return FinishNodeListCall(result, command, streams);
    }
    case ClientCommandKind::kCapacity:
        return ShowCapacity(client, command, streams);
    case ClientCommandKind::kSessions:
        return ShowSessions(client, command, streams);
    case ClientCommandKind::kComputeAdmission:
        return SetComputeAdmission(client, command, streams);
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
        return UpdateShare(client, command, streams);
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
