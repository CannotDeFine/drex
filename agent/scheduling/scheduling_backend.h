#pragma once

#include "common/resource_model.h"

#include <cstdint>
#include <filesystem>
#include <map>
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

struct SchedulingPreparationResult {
    std::optional<SchedulingLaunchConfig> launch_config;
    std::string error;

    [[nodiscard]] bool ok() const;

    static SchedulingPreparationResult Success(SchedulingLaunchConfig launch_config);
    static SchedulingPreparationResult Failure(std::string error);
};

class SchedulingBackend {
  public:
    virtual ~SchedulingBackend() = default;

    [[nodiscard]] virtual std::string_view Name() const = 0;
    [[nodiscard]] virtual SchedulingPreparationResult Prepare(const ValidatedSchedulingRequest &request) const = 0;
};

} // namespace drex::agent
