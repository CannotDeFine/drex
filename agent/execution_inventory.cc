#include "agent/execution_inventory.h"

#include <algorithm>
#include <iterator>
#include <vector>

namespace drex::agent {

resource::NodeDescriptor ConfigureExecutionInventory(
    resource::NodeDescriptor inventory,
    const ExecutionInventoryOptions &options) {
    inventory.accepts_tasks = options.execution_enabled;
    if (!options.execution_enabled) {
        return inventory;
    }
    inventory.compute_resources.erase(
        std::remove_if(inventory.compute_resources.begin(),
                       inventory.compute_resources.end(), [&options](const auto &descriptor) {
                           return descriptor.kind != resource::ComputeKind::kCpu &&
                                  !(options.gpu_execution_enabled &&
                                    descriptor.kind == resource::ComputeKind::kGpu);
                       }),
        inventory.compute_resources.end());
    if (options.gpu_execution_enabled) {
        inventory.accepts_tasks = std::any_of(
            inventory.compute_resources.begin(),
            inventory.compute_resources.end(), [](const auto &descriptor) {
                return descriptor.kind == resource::ComputeKind::kGpu;
            });
    }
    inventory.network_channels.clear();
    std::vector<std::uint32_t> discovered_cpu_ids = inventory.cpu_core_ids;
    if (discovered_cpu_ids.empty()) {
        discovered_cpu_ids.reserve(inventory.cpu_core_count);
        for (std::uint32_t cpu = 0; cpu < inventory.cpu_core_count; ++cpu) {
            discovered_cpu_ids.push_back(cpu);
        }
    }
    std::vector<std::uint32_t> sorted_delegated =
        options.delegated_cpu_ids;
    std::sort(discovered_cpu_ids.begin(), discovered_cpu_ids.end());
    std::sort(sorted_delegated.begin(), sorted_delegated.end());
    inventory.cpu_core_ids.clear();
    std::set_intersection(
        discovered_cpu_ids.begin(), discovered_cpu_ids.end(),
        sorted_delegated.begin(), sorted_delegated.end(),
        std::back_inserter(inventory.cpu_core_ids));
    inventory.cpu_core_count =
        static_cast<std::uint32_t>(inventory.cpu_core_ids.size());
    inventory.accepts_tasks =
        inventory.accepts_tasks && inventory.cpu_core_count != 0;
    for (auto &descriptor : inventory.compute_resources) {
        if (descriptor.kind == resource::ComputeKind::kCpu) {
            descriptor.capacity.compute_units = inventory.cpu_core_count;
        }
    }
    if (options.delegated_memory_bytes != 0) {
        inventory.memory_bytes =
            std::min(inventory.memory_bytes, options.delegated_memory_bytes);
        inventory.accepts_tasks =
            inventory.accepts_tasks && inventory.memory_bytes != 0;
    }
    return inventory;
}

} // namespace drex::agent
