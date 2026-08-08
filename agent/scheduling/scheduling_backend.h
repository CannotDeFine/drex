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
};

struct NodeSchedulingRequest {
    std::string task_id;
    std::string allocation_id;
    std::uint64_t lease_generation{0};
    std::vector<AssignedComputeResource> compute_resources;
    std::optional<std::int32_t> priority;
    std::optional<std::uint32_t> utilization_percent;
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
    [[nodiscard]] virtual SchedulingPreparationResult Prepare(const NodeSchedulingRequest &request) const = 0;
};

} // namespace drex::agent
