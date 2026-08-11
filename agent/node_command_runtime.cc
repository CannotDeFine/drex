#include "agent/node_command_runtime.h"

#include "common/control_limits.h"

#include <exception>
#include <system_error>
#include <utility>

namespace drex::agent {
namespace {

namespace api = ::drex::control::v1;

ControllerCallResult LocalFailure(std::string message) {
    return ControllerCallResult::Failure(api::ERROR_CODE_INVALID_ARGUMENT,
                                         std::move(message));
}

api::NodeCommandResult ToProtoResult(const CommandExecutionResult &result) {
    return result.applied() ? api::NODE_COMMAND_RESULT_APPLIED
                            : api::NODE_COMMAND_RESULT_REJECTED;
}

bool IsControllerApplicationError(int error_code) {
    switch (error_code) {
    case api::ERROR_CODE_INVALID_ARGUMENT:
    case api::ERROR_CODE_ALREADY_EXISTS:
    case api::ERROR_CODE_NOT_FOUND:
    case api::ERROR_CODE_FAILED_PRECONDITION:
        return true;
    default:
        return false;
    }
}

} // namespace

bool CommandExecutionResult::applied() const {
    return disposition == CommandExecutionDisposition::kApplied;
}

bool CommandExecutionResult::retry_later() const {
    return disposition == CommandExecutionDisposition::kRetryLater;
}

CommandExecutionResult CommandExecutionResult::Applied(std::string message) {
    return {CommandExecutionDisposition::kApplied, std::move(message)};
}

CommandExecutionResult CommandExecutionResult::Rejected(std::string message) {
    return {CommandExecutionDisposition::kRejected, std::move(message)};
}

CommandExecutionResult CommandExecutionResult::Retryable(std::string message) {
    return {CommandExecutionDisposition::kRetryLater, std::move(message)};
}

NodeCommandProcessor::NodeCommandProcessor(NodeCommandProcessorOptions options,
                                           ControllerClient &controller_client,
                                           NodeCommandExecutor &executor)
    : options_(std::move(options)), controller_client_(controller_client),
      executor_(executor) {}

ControllerCallResult NodeCommandProcessor::ValidateOptions() const {
    if (options_.node_id.empty() || options_.agent_instance_id.empty() ||
        options_.max_commands == 0 || options_.max_commands > 16 ||
        options_.poll_wait_timeout_ms > 30'000) {
        return LocalFailure("node command processor options are invalid");
    }
    return ControllerCallResult::Success();
}

ControllerCallResult NodeCommandProcessor::ValidateCommand(
    const api::NodeCommand &command) const {
    if (command.command_id().empty() || command.sequence() == 0) {
        return LocalFailure("node command identity is incomplete");
    }
    if (command.node_id() != options_.node_id ||
        command.agent_instance_id() != options_.agent_instance_id) {
        return LocalFailure("node command belongs to a different Agent session");
    }
    if (command.payload_case() != api::NodeCommand::kLaunchTask &&
        command.payload_case() != api::NodeCommand::kCancelTask &&
        command.payload_case() != api::NodeCommand::kUpdateComputeShare) {
        return LocalFailure("node command payload is missing or unsupported");
    }
    return ControllerCallResult::Success();
}

ControllerCallResult NodeCommandProcessor::Acknowledge(
    const std::string &command_id, const CachedExecution &execution) {
    const NodeCommandAcknowledgement acknowledgement{
        options_.node_id, options_.agent_instance_id, command_id,
        execution.sequence, ToProtoResult(execution.result),
        control_limits::BoundDiagnostic(execution.result.message)};
    return controller_client_.AckNodeCommand(acknowledgement);
}

CommandExecutionResult NodeCommandProcessor::Execute(
    const api::NodeCommand &command) const {
    try {
        if (command.payload_case() == api::NodeCommand::kLaunchTask) {
            return executor_.Launch(command.launch_task());
        }
        if (command.payload_case() == api::NodeCommand::kCancelTask) {
            return executor_.Cancel(command.cancel_task());
        }
        return executor_.UpdateComputeShare(
            command.update_compute_share());
    } catch (const std::exception &error) {
        return CommandExecutionResult::Rejected(
            "node command executor threw an exception: " + std::string(error.what()));
    } catch (...) {
        return CommandExecutionResult::Rejected(
            "node command executor threw an unknown exception");
    }
}

NodeCommandStepResult NodeCommandProcessor::Step() {
    ControllerCallResult validation = ValidateOptions();
    if (!validation.ok()) {
        return {NodeCommandStepKind::kRetry, std::move(validation), 0};
    }
    if (!pending_acknowledgements_.empty()) {
        auto cached = pending_acknowledgements_.begin();
        ControllerCallResult ack = Acknowledge(cached->first, cached->second);
        if (!ack.ok()) {
            if (IsControllerApplicationError(ack.error_code)) {
                pending_acknowledgements_.erase(cached);
            }
            return {NodeCommandStepKind::kRetry, std::move(ack), 0};
        }
        pending_acknowledgements_.erase(cached);
        return {NodeCommandStepKind::kProcessed,
                ControllerCallResult::Success(), 1};
    }
    const NodeCommandPollRequest request{options_.node_id, options_.agent_instance_id,
                                         options_.max_commands,
                                         options_.poll_wait_timeout_ms};
    NodeCommandPollResult poll = controller_client_.PollNodeCommands(request);
    if (!poll.call.ok()) {
        return {NodeCommandStepKind::kRetry, std::move(poll.call), 0};
    }
    if (poll.commands.empty()) {
        return {NodeCommandStepKind::kIdle, ControllerCallResult::Success(), 0};
    }

    std::size_t acknowledged = 0;
    bool retry_later = false;
    ControllerCallResult retry_result = ControllerCallResult::Success();
    for (const auto &command : poll.commands) {
        validation = ValidateCommand(command);
        if (!validation.ok()) {
            return {NodeCommandStepKind::kRetry, std::move(validation), acknowledged};
        }

        auto cached = pending_acknowledgements_.find(command.command_id());
        if (cached != pending_acknowledgements_.end() &&
            (cached->second.sequence != command.sequence() ||
             cached->second.payload_case != command.payload_case())) {
            return {NodeCommandStepKind::kRetry,
                    LocalFailure("redelivered node command changed identity or kind"),
                    acknowledged};
        }
        if (cached == pending_acknowledgements_.end()) {
            CommandExecutionResult execution = Execute(command);
            if (execution.retry_later()) {
                if (!retry_later) {
                    retry_result = ControllerCallResult::Failure(
                        api::ERROR_CODE_RETRY_LATER,
                        std::move(execution.message));
                    retry_later = true;
                }
                continue;
            }
            cached = pending_acknowledgements_
                         .emplace(command.command_id(),
                                  CachedExecution{command.sequence(),
                                                  command.payload_case(),
                                                  std::move(execution)})
                         .first;
        }

        ControllerCallResult ack = Acknowledge(cached->first, cached->second);
        if (!ack.ok()) {
            if (IsControllerApplicationError(ack.error_code)) {
                pending_acknowledgements_.erase(cached);
            }
            return {NodeCommandStepKind::kRetry, std::move(ack), acknowledged};
        }
        pending_acknowledgements_.erase(cached);
        ++acknowledged;
    }
    if (retry_later) {
        return {NodeCommandStepKind::kRetry, std::move(retry_result),
                acknowledged};
    }
    return {NodeCommandStepKind::kProcessed, ControllerCallResult::Success(),
            acknowledged};
}

NodeCommandRuntime::NodeCommandRuntime(NodeCommandProcessor &processor,
                                       NodeCommandRuntimeOptions options,
                                       NodeCommandStepObserver observer)
    : processor_(processor), options_(options), observer_(std::move(observer)) {}

NodeCommandRuntime::~NodeCommandRuntime() { Stop(); }

bool NodeCommandRuntime::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ || options_.retry_interval <= std::chrono::milliseconds::zero() ||
        options_.idle_interval <= std::chrono::milliseconds::zero()) {
        return false;
    }
    stop_requested_ = false;
    snapshot_ = {};
    running_ = true;
    try {
        thread_ = std::thread([this]() { Run(); });
    } catch (const std::system_error &error) {
        running_ = false;
        snapshot_.state = NodeCommandRuntimeState::kStopped;
        snapshot_.last_error_code = error.code().value();
        snapshot_.last_error = error.what();
        return false;
    }
    return true;
}

void NodeCommandRuntime::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        stop_requested_ = true;
    }
    wakeup_.notify_one();
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    snapshot_.state = NodeCommandRuntimeState::kStopped;
}

void NodeCommandRuntime::Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_requested_) {
        lock.unlock();
        const NodeCommandStepResult result = processor_.Step();
        lock.lock();
        snapshot_.acknowledged_commands += result.acknowledged_commands;
        if (result.call.ok()) {
            snapshot_.state = NodeCommandRuntimeState::kPolling;
            snapshot_.last_error_code = 0;
            snapshot_.last_error.clear();
        } else {
            snapshot_.state = NodeCommandRuntimeState::kRetrying;
            snapshot_.last_error_code = result.call.error_code;
            snapshot_.last_error = result.call.message;
        }
        const NodeCommandStepObserver observer = observer_;
        std::chrono::milliseconds delay = std::chrono::milliseconds::zero();
        if (!result.call.ok()) {
            delay = options_.retry_interval;
        } else if (result.kind == NodeCommandStepKind::kIdle) {
            delay = options_.idle_interval;
        }
        lock.unlock();
        if (observer) {
            observer(result);
        }
        lock.lock();
        if (delay > std::chrono::milliseconds::zero()) {
            wakeup_.wait_for(lock, delay, [this]() { return stop_requested_; });
        }
    }
}

NodeCommandRuntimeSnapshot NodeCommandRuntime::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

} // namespace drex::agent
