#pragma once

#include "common/resource_model.h"

namespace drex::agent {

// Applies the capabilities of the current CPU-only execution composition to
// discovered inventory before registration with the Controller.
[[nodiscard]] resource::NodeDescriptor ConfigureCpuExecutionInventory(
    resource::NodeDescriptor inventory, bool execution_enabled);

} // namespace drex::agent
