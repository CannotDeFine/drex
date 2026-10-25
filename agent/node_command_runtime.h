#pragma once

#include "agent/controller_client.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

namespace drex::agent {

enum class CommandExecutionDisposition {
    kApplied,
    kRejected,
    kRetryLater,
};

struct CommandExecutionResult {
    CommandExecutionDisposition disposition{
        CommandExecutionDisposition::kRejected};
    std::string message;

    [[nodiscard]] bool applied() const;
    [[nodiscard]] bool retry_later() const;

    static CommandExecutionResult Applied(std::string message = {});
    static CommandExecutionResult Rejected(std::string message);
    static CommandExecutionResult Retryable(std::string message);
};

class NodeCommandExecutor {
  public:
    virtual ~NodeCommandExecutor() = default;

    // Implementations must make launch/cancel idempotent by allocation ID
    // and lease generation because delivery is at least once. A production
    // executor must also persist or reconcile this identity across restarts.
    [[nodiscard]] virtual CommandExecutionResult Launch(
        const ::drex::control::v1::LaunchTaskCommand &launch) = 0;
    [[nodiscard]] virtual CommandExecutionResult Cancel(
        const ::drex::control::v1::CancelTaskCommand &cancellation) = 0;
    // Runtime updates additionally fence by revision; identical retries must
    // not change the already applied outcome. Unsupported backends reject them.
    [[nodiscard]] virtual CommandExecutionResult UpdateComputeShare(
        const ::drex::control::v1::UpdateTaskComputeShareCommand &update) {
        (void)update;
        return CommandExecutionResult::Rejected(
            "node command executor does not support runtime compute-share updates");
    }
};

enum class NodeCommandStepKind {
    kIdle,
    kProcessed,
    kRetry,
};

struct NodeCommandStepResult {
    NodeCommandStepKind kind{NodeCommandStepKind::kRetry};
    ControllerCallResult call;
    std::size_t acknowledged_commands{0};
};

struct NodeCommandProcessorOptions {
    std::string node_id;
    std::string agent_instance_id;
    std::uint32_t max_commands{4};
    std::uint32_t poll_wait_timeout_ms{1'000};
};

// Single-threaded command consumer. Retains completed execution results across
// acknowledgement failures, avoiding repeated local side effects on retry.
class NodeCommandProcessor {
  public:
    NodeCommandProcessor(NodeCommandProcessorOptions options,
                         ControllerClient &controller_client,
                         NodeCommandExecutor &executor);

    // Poll, validate, execute, and acknowledge one batch. RetryLater commands
    // remain unacknowledged and do not prevent independent commands proceeding.
    [[nodiscard]] NodeCommandStepResult Step();

  private:
    struct CachedExecution {
        std::uint64_t sequence{0};
        ::drex::control::v1::NodeCommand::PayloadCase payload_case{
            ::drex::control::v1::NodeCommand::PAYLOAD_NOT_SET};
        CommandExecutionResult result;
    };

    [[nodiscard]] ControllerCallResult ValidateOptions() const;
    [[nodiscard]] ControllerCallResult ValidateCommand(
        const ::drex::control::v1::NodeCommand &command) const;
    [[nodiscard]] ControllerCallResult Acknowledge(
        const std::string &command_id, const CachedExecution &execution);
    [[nodiscard]] CommandExecutionResult Execute(
        const ::drex::control::v1::NodeCommand &command) const;

    NodeCommandProcessorOptions options_;
    ControllerClient &controller_client_;
    NodeCommandExecutor &executor_;
    std::map<std::string, CachedExecution> pending_acknowledgements_;
};

enum class NodeCommandRuntimeState {
    kStarting,
    kPolling,
    kRetrying,
    kStopped,
};

struct NodeCommandRuntimeSnapshot {
    NodeCommandRuntimeState state{NodeCommandRuntimeState::kStarting};
    std::uint64_t acknowledged_commands{0};
    int last_error_code{0};
    std::string last_error;
};

struct NodeCommandRuntimeOptions {
    std::chrono::milliseconds retry_interval{1'000};
    std::chrono::milliseconds idle_interval{10};
};

using NodeCommandStepObserver = std::function<void(const NodeCommandStepResult &)>;

// Owns the processor's retry loop. Dependencies are borrowed; observer callbacks
// run on this worker and must not call Stop or throw out of the callback.
class NodeCommandRuntime {
  public:
    NodeCommandRuntime(NodeCommandProcessor &processor,
                       NodeCommandRuntimeOptions options = {},
                       NodeCommandStepObserver observer = {});
    ~NodeCommandRuntime();

    NodeCommandRuntime(const NodeCommandRuntime &) = delete;
    NodeCommandRuntime &operator=(const NodeCommandRuntime &) = delete;

    // Start a worker with positive intervals; false reports invalid/running state.
    [[nodiscard]] bool Start();
    // Join the worker; an in-flight poll may finish before shutdown returns.
    void Stop();
    [[nodiscard]] NodeCommandRuntimeSnapshot Snapshot() const;

  private:
    void Run();

    NodeCommandProcessor &processor_;
    NodeCommandRuntimeOptions options_;
    NodeCommandStepObserver observer_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    NodeCommandRuntimeSnapshot snapshot_;
    bool running_{false};
    bool stop_requested_{false};
    std::thread thread_;
};

} // namespace drex::agent
