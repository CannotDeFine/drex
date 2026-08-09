#include "agent/task_isolator.h"

#include <utility>

namespace drex::agent {

TaskIsolationCleanupResult TaskIsolationCleanupResult::Complete() {
    return {TaskIsolationCleanupState::kComplete, {}};
}

TaskIsolationCleanupResult TaskIsolationCleanupResult::Retry() {
    return {TaskIsolationCleanupState::kRetry, {}};
}

TaskIsolationCleanupResult TaskIsolationCleanupResult::Failed(
    std::string error) {
    return {TaskIsolationCleanupState::kFailed, std::move(error)};
}

bool TaskIsolationPrepareResult::ok() const {
    return isolation != nullptr && error.empty();
}

TaskIsolationPrepareResult TaskIsolationPrepareResult::Success(
    std::unique_ptr<PreparedTaskIsolation> isolation) {
    TaskIsolationPrepareResult result;
    result.isolation = std::move(isolation);
    return result;
}

TaskIsolationPrepareResult TaskIsolationPrepareResult::Failure(
    std::string error) {
    TaskIsolationPrepareResult result;
    result.error = std::move(error);
    return result;
}

} // namespace drex::agent
