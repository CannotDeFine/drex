#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace drex::agent {

struct TaskIsolationRequest {
    std::string allocation_id;
    std::vector<std::uint32_t> cpu_core_ids;
    std::uint64_t memory_bytes{0};
    std::uint32_t cpu_utilization_percent{0};
};

enum class TaskIsolationCleanupState : std::uint8_t {
    kComplete,
    kRetry,
    kFailed,
};

struct TaskIsolationCleanupResult {
    TaskIsolationCleanupState state{TaskIsolationCleanupState::kFailed};
    std::string error;

    static TaskIsolationCleanupResult Complete();
    static TaskIsolationCleanupResult Retry();
    static TaskIsolationCleanupResult Failed(std::string error);
};

// Owns one prepared isolation domain. Keep it until all workload descendants
// are gone; destruction alone is not evidence that cleanup completed.
class PreparedTaskIsolation {
  public:
    virtual ~PreparedTaskIsolation() = default;

    // Borrowed descriptor for child-side attachment before exec; callers must
    // not close it directly. CloseAttachFile closes this process's owned copy.
    [[nodiscard]] virtual int attach_file_descriptor() const = 0;
    virtual void CloseAttachFile() = 0;
    // Request termination; success does not imply the domain is already empty.
    [[nodiscard]] virtual bool Kill(std::string *error) = 0;
    // Retry means cleanup is still in progress. Capacity must not be released
    // until Complete; Failed requires a later retry or operator intervention.
    [[nodiscard]] virtual TaskIsolationCleanupResult Cleanup() = 0;
};

struct TaskIsolationPrepareResult {
    std::unique_ptr<PreparedTaskIsolation> isolation;
    std::string error;

    [[nodiscard]] bool ok() const;

    static TaskIsolationPrepareResult Success(
        std::unique_ptr<PreparedTaskIsolation> isolation);
    static TaskIsolationPrepareResult Failure(std::string error);
};

class TaskIsolator {
  public:
    virtual ~TaskIsolator() = default;

    // Prepare limits before user code runs. Success transfers domain ownership
    // to the result; failure reports a diagnostic without a launchable domain.
    [[nodiscard]] virtual TaskIsolationPrepareResult Prepare(
        const TaskIsolationRequest &request) = 0;
};

} // namespace drex::agent
