#include "agent/execution_inventory.h"

#include <algorithm>

namespace drex::agent {

resource::NodeDescriptor ConfigureCpuExecutionInventory(
    resource::NodeDescriptor inventory, bool execution_enabled) {
    inventory.accepts_tasks = execution_enabled;
    if (!execution_enabled) {
        return inventory;
    }
    inventory.compute_resources.erase(
        std::remove_if(inventory.compute_resources.begin(),
                       inventory.compute_resources.end(), [](const auto &descriptor) {
                           return descriptor.kind != resource::ComputeKind::kCpu;
                       }),
        inventory.compute_resources.end());
    inventory.network_channels.clear();
    return inventory;
}

} // namespace drex::agent
