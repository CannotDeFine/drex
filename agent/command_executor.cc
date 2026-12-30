#include "agent/command_executor.h"

#include <utility>

namespace drex::agent {

bool ControllerCallResult::ok() const { return error_code == 0; }

ControllerCallResult ControllerCallResult::Success() { return {}; }

ControllerCallResult ControllerCallResult::Failure(int error_code, std::string message) {
    return {error_code, std::move(message)};
}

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

} // namespace drex::agent
