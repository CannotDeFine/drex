#include "agent/execution_inventory.h"

#include <algorithm>
#include <iterator>
#include <vector>

namespace drex::agent {
namespace {

std::string ControlGranularityName(SchedulingControlGranularity granularity) {
    switch (granularity) {
    case SchedulingControlGranularity::kCommandQueue:
        return "command-queue";
    case SchedulingControlGranularity::kProcess:
        return "process";
    case SchedulingControlGranularity::kNone:
        return "none";
    }
    return "unknown";
}

void PublishControlCapabilities(
    const SchedulingBackendCapabilities &capabilities,
    resource::ComputeResourceDescriptor *descriptor) {
    descriptor->labels.insert_or_assign("drex.control.backend",
                                        capabilities.backend);
    descriptor->labels.insert_or_assign("drex.control.policy",
                                        capabilities.policy);
    descriptor->labels.insert_or_assign("drex.control.domain",
                                        capabilities.domain);
    descriptor->labels.insert_or_assign(
        "drex.control.granularity",
        ControlGranularityName(capabilities.granularity));
    descriptor->labels.insert_or_assign(
        "drex.control.share",
        capabilities.weighted_sharing ? "weighted" : "none");
    descriptor->labels.insert_or_assign(
        "drex.control.work_conserving",
        capabilities.work_conserving ? "true" : "false");
    descriptor->labels.insert_or_assign(
        "drex.control.preemptive",
        capabilities.preemptive ? "true" : "false");
    descriptor->labels.insert_or_assign(
        "drex.isolation.compute",
        capabilities.compute_isolation ? "true" : "false");
    descriptor->labels.insert_or_assign(
        "drex.isolation.memory",
        capabilities.memory_isolation ? "true" : "false");
    descriptor->labels.insert_or_assign(
        "drex.isolation.device",
        capabilities.device_isolation ? "true" : "false");
}

} // namespace

resource::NodeDescriptor ConfigureExecutionInventory(
    resource::NodeDescriptor inventory,
    const ExecutionInventoryOptions &options) {
    inventory.execution_model_version = 1;
    inventory.accepts_tasks = options.execution_enabled;
    if (!options.execution_enabled) {
        return inventory;
    }
    inventory.compute_resources.erase(
        std::remove_if(inventory.compute_resources.begin(),
                       inventory.compute_resources.end(), [&options](const auto &descriptor) {
                           return descriptor.kind != resource::ComputeKind::kCpu &&
                                  !(options.accelerator_control.has_value() &&
                                    descriptor.kind == resource::ComputeKind::kGpu);
                       }),
        inventory.compute_resources.end());
    if (options.accelerator_control.has_value()) {
        const std::size_t gpu_count = static_cast<std::size_t>(std::count_if(
            inventory.compute_resources.begin(),
            inventory.compute_resources.end(), [](const auto &descriptor) {
                return descriptor.kind == resource::ComputeKind::kGpu;
            }));
        const std::size_t maximum =
            options.accelerator_control->maximum_accelerators_per_node;
        for (auto &descriptor : inventory.compute_resources) {
            if (descriptor.kind == resource::ComputeKind::kGpu) {
                PublishControlCapabilities(*options.accelerator_control,
                                           &descriptor);
                if (maximum != 0 && gpu_count > maximum) {
                    descriptor.labels.insert_or_assign(
                        "drex.control.unavailable",
                        "backend supports only one visible GPU per scheduling domain");
                }
            }
        }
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
    for (auto &descriptor : inventory.compute_resources) {
        if (descriptor.kind == resource::ComputeKind::kCpu) {
            descriptor.capacity.compute_units = inventory.cpu_core_count;
            descriptor.labels.insert_or_assign("drex.control.backend",
                                               inventory.cpu_core_count != 0 ? "cgroup-v2" : "none");
            descriptor.labels.erase("drex.control.cpu-utilization");
            if (inventory.cpu_core_count != 0 && options.cpu_utilization_supported) {
                descriptor.labels.emplace("drex.control.cpu-utilization", "cpu.max");
            }
        }
    }
    if (options.delegated_memory_bytes != 0) {
        inventory.memory_bytes =
            std::min(inventory.memory_bytes, options.delegated_memory_bytes);
    }
    if (inventory.cpu_core_count == 0) {
        inventory.memory_bytes = 0;
    }
    for (auto &descriptor : inventory.compute_resources) {
        if (descriptor.kind == resource::ComputeKind::kCpu) {
            descriptor.capacity.memory_bytes = inventory.memory_bytes;
        }
    }
    const auto statuses = ComputeExecutionStatus(inventory, true, false, {});
    inventory.accepts_tasks = std::any_of(statuses.begin(), statuses.end(),
                                          [](const auto &status) { return status.accepts_tasks; });
    return inventory;
}

std::vector<resource::ComputeResourceStatus> ComputeExecutionStatus(
    const resource::NodeDescriptor &inventory, bool execution_enabled,
    bool cpu_cleanup_blocked, const std::string &accelerator_error) {
    std::vector<resource::ComputeResourceStatus> result;
    for (const auto &device : inventory.compute_resources) {
        resource::ComputeResourceStatus status{device.resource_id, false, {}};
        if (!execution_enabled) {
            status.health_error = "task execution is disabled";
        } else if (device.kind == resource::ComputeKind::kCpu) {
            if (inventory.cpu_core_count == 0 || inventory.memory_bytes == 0) {
                status.health_error = "CPU cgroup execution is not configured";
            } else if (cpu_cleanup_blocked) {
                status.health_error = "CPU cgroup cleanup is blocked";
            } else {
                status.accepts_tasks = true;
            }
        } else if (device.kind == resource::ComputeKind::kGpu &&
                   device.labels.count("drex.control.backend") != 0) {
            const auto unavailable = device.labels.find("drex.control.unavailable");
            status.health_error = unavailable != device.labels.end()
                                      ? unavailable->second
                                      : accelerator_error;
            status.accepts_tasks = status.health_error.empty();
        } else {
            status.health_error = "device execution backend is not configured";
        }
        result.push_back(std::move(status));
    }
    return result;
}

} // namespace drex::agent
