#pragma once

#include "common/resource_model.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drex::agent {

struct AssignedComputeResource {
    std::string resource_id;
    resource::ComputeKind kind{resource::ComputeKind::kCustom};
    std::uint32_t utilization_percent{0};
};

class NodeAllocationValidator;

class ValidatedSchedulingRequest {
  public:
    ValidatedSchedulingRequest(const ValidatedSchedulingRequest &) = default;
    ValidatedSchedulingRequest(ValidatedSchedulingRequest &&) noexcept = default;
    ValidatedSchedulingRequest &operator=(const ValidatedSchedulingRequest &) = default;
    ValidatedSchedulingRequest &operator=(ValidatedSchedulingRequest &&) noexcept = default;

    [[nodiscard]] const std::string &task_id() const;
    [[nodiscard]] const std::string &allocation_id() const;
    [[nodiscard]] std::uint64_t lease_generation() const;
    [[nodiscard]] const std::vector<AssignedComputeResource> &compute_resources() const;

  private:
    friend class NodeAllocationValidator;

    ValidatedSchedulingRequest() = default;

    std::string task_id_;
    std::string allocation_id_;
    std::uint64_t lease_generation_{0};
    std::vector<AssignedComputeResource> compute_resources_;
};

struct SchedulingLaunchConfig {
    std::map<std::string, std::string> environment;
    std::vector<std::filesystem::path> prepend_library_paths;
};

enum class SchedulingPreparationDisposition {
    kPrepared,
    kRejected,
    kUnavailable,
};

class SchedulingPreparationResult {
  public:
    [[nodiscard]] bool ok() const;
    [[nodiscard]] bool retryable() const;
    [[nodiscard]] SchedulingPreparationDisposition disposition() const;
    [[nodiscard]] const std::optional<SchedulingLaunchConfig> &launch_config()
        const;
    [[nodiscard]] const std::string &error() const;
    [[nodiscard]] SchedulingLaunchConfig TakeLaunchConfig() &&;

    static SchedulingPreparationResult Success(SchedulingLaunchConfig launch_config);
    static SchedulingPreparationResult Failure(std::string error);
    static SchedulingPreparationResult Unavailable(std::string error);

  private:
    SchedulingPreparationResult() = default;

    SchedulingPreparationDisposition disposition_{
        SchedulingPreparationDisposition::kRejected};
    std::optional<SchedulingLaunchConfig> launch_config_;
    std::string error_;
};

class SchedulingBackend {
  public:
    virtual ~SchedulingBackend() = default;

    [[nodiscard]] virtual std::string_view Name() const = 0;

    // Refresh may perform blocking backend I/O and is reserved for the
    // background health monitor. It converts probe exceptions into a cached
    // failure so command and status paths observe the same readiness state.
    [[nodiscard]] std::string RefreshReadiness();
    [[nodiscard]] std::string ReadinessError() const;
    [[nodiscard]] virtual SchedulingPreparationResult Prepare(const ValidatedSchedulingRequest &request) const = 0;

  protected:
    [[nodiscard]] virtual std::string ProbeReadiness() = 0;

  private:
    mutable std::mutex readiness_mutex_;
    std::string readiness_error_{
        "scheduling backend readiness has not been checked"};
};

} // namespace drex::agent
