#include "client/client_command.h"

#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <chrono>
#include <iterator>
#include <limits>
#include <ostream>
#include <string>
#include <thread>
#include <utility>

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
    if (input.positional_arguments.size() != 1) {
        return ParseFailure("this command does not accept process arguments");
    }
    if (input.task_id.empty()) {
        return ParseFailure("--task_id must not be empty");
    }
    ClientCommand command;
    command.kind = kind;
    command.task_id = input.task_id;
    return {std::move(command), {}};
}

ClientCommandParseResult ParseSubmit(const ClientCommandInput &input) {
    if (input.task_id.empty()) {
        return ParseFailure("--task_id must not be empty");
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
    if (input.cpu_core_count < 0 ||
        input.cpu_core_count >
            static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())) {
        return ParseFailure("--cpu_core_count is outside the uint32 range");
    }
    if (input.cpu_core_count == 0 || input.memory_bytes == 0) {
        return ParseFailure(
            "CPU submit requires positive CPU cores and memory bytes");
    }
    if (input.lease_duration_ms <= 0) {
        return ParseFailure("--lease_duration_ms must be positive");
    }

    ClientCommand command;
    command.kind = ClientCommandKind::kSubmit;
    auto *request = &command.submit_request;
    request->set_lease_duration_ms(
        static_cast<std::uint64_t>(input.lease_duration_ms));
    auto *task = request->mutable_task();
    task->set_task_id(input.task_id);
    task->mutable_resources()->set_cpu_core_count(
        static_cast<std::uint32_t>(input.cpu_core_count));
    task->mutable_resources()->set_memory_bytes(input.memory_bytes);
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

bool PrintTask(const api::TaskRecord &task, std::ostream &output,
               std::string *error) {
    google::protobuf::util::JsonPrintOptions options;
    options.add_whitespace = true;
    options.preserve_proto_field_names = true;
    std::string json;
    const auto status =
        google::protobuf::util::MessageToJsonString(task, &json, options);
    if (!status.ok()) {
        *error = "failed to serialize task response: " + status.ToString();
        return false;
    }
    output << json << '\n';
    if (!output) {
        *error = "failed to write task response";
        return false;
    }
    return true;
}

ClientExitCode FinishCall(const TaskCallResult &result, CommandStreams streams) {
    if (!result.call.ok()) {
        streams.error << "Controller RPC failed (" << result.call.error_code
                      << "): " << result.call.message << '\n';
        return ClientExitCode::kRpcFailure;
    }
    std::string output_error;
    if (!PrintTask(result.task, streams.output, &output_error)) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode WaitForTask(ControllerClient &client,
                           const ClientCommand &command,
                           CommandStreams streams) {
    const auto started = std::chrono::steady_clock::now();
    while (true) {
        TaskCallResult result = client.GetTask(command.task_id);
        if (!result.call.ok()) {
            return FinishCall(result, streams);
        }
        if (IsTerminalTaskState(result.task.state())) {
            const api::TaskState state = result.task.state();
            std::string output_error;
            if (!PrintTask(result.task, streams.output, &output_error)) {
                streams.error << output_error << '\n';
                return ClientExitCode::kOutputFailure;
            }
            return state == api::TASK_STATE_SUCCEEDED
                       ? ClientExitCode::kSuccess
                       : ClientExitCode::kTaskUnsuccessful;
        }

        const auto elapsed = std::chrono::steady_clock::now() - started;
        if (command.wait_timeout.count() != 0 &&
            elapsed >= command.wait_timeout) {
            streams.error << "timed out waiting for task " << command.task_id
                          << '\n';
            return ClientExitCode::kWaitTimeout;
        }

        auto delay = command.poll_interval;
        if (command.wait_timeout.count() != 0) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    command.wait_timeout - elapsed);
            delay = std::min(delay, std::max(remaining,
                                             std::chrono::milliseconds(1)));
        }
        std::this_thread::sleep_for(delay);
    }
}

} // namespace

bool ClientCommandParseResult::ok() const { return command.has_value(); }

ClientCommandParseResult ParseClientCommand(const ClientCommandInput &input) {
    if (input.positional_arguments.empty()) {
        return ParseFailure("a command is required: submit, get, cancel, or wait");
    }

    const std::string &name = input.positional_arguments.front();
    if (name == "submit") {
        return ParseSubmit(input);
    }
    if (name == "get") {
        return ParseTaskLookup(input, ClientCommandKind::kGet);
    }
    if (name == "cancel") {
        return ParseTaskLookup(input, ClientCommandKind::kCancel);
    }
    if (name == "wait") {
        return ParseWait(input);
    }
    return ParseFailure("unknown command '" + name +
                        "'; expected submit, get, cancel, or wait");
}

ClientExitCode RunClientCommand(ControllerClient &client,
                                const ClientCommand &command,
                                std::ostream &output, std::ostream &error) {
    CommandStreams streams{output, error};
    switch (command.kind) {
    case ClientCommandKind::kSubmit:
        return FinishCall(client.SubmitTask(command.submit_request), streams);
    case ClientCommandKind::kGet:
        return FinishCall(client.GetTask(command.task_id), streams);
    case ClientCommandKind::kCancel:
        return FinishCall(client.CancelTask(command.task_id), streams);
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
