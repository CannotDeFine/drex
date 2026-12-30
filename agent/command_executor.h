#pragma once

#include "drex/control/v1/controller.pb.h"

#include <cstdint>
#include <string>

namespace drex::agent {

// Execution and reporting contracts do not require the RPC transport.
struct ControllerCallResult {
    int error_code{0};
    std::string message;

    [[nodiscard]] bool ok() const;

    static ControllerCallResult Success();
    static ControllerCallResult Failure(int error_code, std::string message);
};

struct TaskStateReport {
    std::string task_id;
    std::uint64_t lease_generation{0};
    ::drex::control::v1::TaskState state{
        ::drex::control::v1::TASK_STATE_UNSPECIFIED};
    std::string message;
};

enum class CommandExecutionDisposition : std::uint8_t {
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

    // Implementations must make both operations idempotent by allocation ID
    // and lease generation because delivery is at least once. A production
    // executor must also persist or reconcile this identity across restarts.
    [[nodiscard]] virtual CommandExecutionResult Launch(
        const ::drex::control::v1::LaunchTaskCommand &launch) = 0;
    [[nodiscard]] virtual CommandExecutionResult Cancel(
        const ::drex::control::v1::CancelTaskCommand &cancellation) = 0;
    [[nodiscard]] virtual CommandExecutionResult UpdateComputeShare(
        const ::drex::control::v1::UpdateTaskComputeShareCommand &update) {
        (void)update;
        return CommandExecutionResult::Rejected(
            "node command executor does not support runtime compute-share updates");
    }
};

} // namespace drex::agent
