#pragma once

#include "agent/scheduling/scheduling_backend.h"
#include "common/resource_model.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace drex::agent {

struct ExecutionInventoryOptions {
    bool execution_enabled{false};
    std::optional<SchedulingBackendCapabilities> accelerator_control;
    std::vector<std::uint32_t> delegated_cpu_ids;
    std::uint64_t delegated_memory_bytes{0};
    bool cpu_utilization_supported{false};
};

// Restricts discovered inventory to resources enforced by the active Agent
// execution composition before registration with the Controller.
[[nodiscard]] resource::NodeDescriptor ConfigureExecutionInventory(
    resource::NodeDescriptor inventory,
    const ExecutionInventoryOptions &options);

// Backend failures affect only devices served by that backend. Shared failures
// (result delivery, leases, shutdown) remain a separate node admission gate.
[[nodiscard]] std::vector<resource::ComputeResourceStatus> ComputeExecutionStatus(
    const resource::NodeDescriptor &inventory, bool execution_enabled,
    bool cpu_cleanup_blocked, const std::string &accelerator_error);

} // namespace drex::agent
