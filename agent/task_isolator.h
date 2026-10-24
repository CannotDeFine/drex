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

enum class TaskIsolationCleanupState {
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

class PreparedTaskIsolation {
  public:
    virtual ~PreparedTaskIsolation() = default;

    [[nodiscard]] virtual int attach_file_descriptor() const = 0;
    virtual void CloseAttachFile() = 0;
    [[nodiscard]] virtual bool Kill(std::string *error) = 0;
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

    [[nodiscard]] virtual TaskIsolationPrepareResult Prepare(
        const TaskIsolationRequest &request) = 0;
};

} // namespace drex::agent
