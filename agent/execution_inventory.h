#pragma once

#include "common/resource_model.h"

#include <cstdint>
#include <vector>

namespace drex::agent {

// Applies the capabilities of the current CPU-only execution composition to
// discovered inventory before registration with the Controller.
[[nodiscard]] resource::NodeDescriptor ConfigureCpuExecutionInventory(
    resource::NodeDescriptor inventory, bool execution_enabled,
    const std::vector<std::uint32_t> &delegated_cpu_ids,
    std::uint64_t delegated_memory_bytes);

} // namespace drex::agent
