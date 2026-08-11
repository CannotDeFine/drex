#include "agent/execution_inventory.h"

#include <cstdint>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

drex::resource::NodeDescriptor MakeInventory() {
    drex::resource::NodeDescriptor node;
    node.node_id = "inventory-node";
    node.endpoint = "127.0.0.1:8063";
    node.cpu_core_count = 8;
    node.cpu_core_ids = {0, 1, 2, 3, 8, 9, 10, 11};
    node.memory_bytes = 64ULL * 1'024ULL;

    drex::resource::ComputeResourceDescriptor cpu;
    cpu.resource_id = "cpu:host";
    cpu.kind = drex::resource::ComputeKind::kCpu;
    node.compute_resources.push_back(cpu);

    drex::resource::ComputeResourceDescriptor gpu;
    gpu.resource_id = "gpu-0";
    gpu.kind = drex::resource::ComputeKind::kGpu;
    node.compute_resources.push_back(gpu);

    drex::resource::NetworkChannelDescriptor network;
    network.channel_id = "network-0";
    node.network_channels.push_back(network);
    return node;
}

bool TestExecutionAdmissionInventory() {
    const auto status_only = drex::agent::ConfigureExecutionInventory(
        MakeInventory(), {});
    bool ok = true;
    ok &= Expect(!status_only.accepts_tasks &&
                     status_only.compute_resources.size() == 2 &&
                     status_only.network_channels.size() == 1,
                 "status-only inventory should remain visible but unschedulable");

    drex::agent::ExecutionInventoryOptions cpu_options;
    cpu_options.execution_enabled = true;
    cpu_options.delegated_cpu_ids = {2, 3, 4, 8};
    cpu_options.delegated_memory_bytes = 16'384;
    const auto cpu_execution = drex::agent::ConfigureExecutionInventory(
        MakeInventory(), cpu_options);
    ok &= Expect(cpu_execution.accepts_tasks &&
                     cpu_execution.cpu_core_count == 3 &&
                     cpu_execution.cpu_core_ids ==
                         std::vector<std::uint32_t>({2, 3, 8}) &&
                     cpu_execution.memory_bytes == 16'384 &&
                     cpu_execution.compute_resources.size() == 1 &&
                     cpu_execution.compute_resources.front().kind ==
                         drex::resource::ComputeKind::kCpu &&
                     cpu_execution.network_channels.empty(),
                 "CPU execution inventory must not advertise unenforced resources");

    drex::agent::ExecutionInventoryOptions gpu_options = cpu_options;
    drex::agent::SchedulingBackendCapabilities up_control;
    up_control.backend = "xsched-cuda-up";
    up_control.policy = "up";
    up_control.domain = "node";
    up_control.granularity =
        drex::agent::SchedulingControlGranularity::kCommandQueue;
    up_control.weighted_sharing = true;
    up_control.work_conserving = true;
    up_control.preemptive = true;
    up_control.maximum_accelerators_per_node = 1;
    gpu_options.accelerator_control = up_control;
    const auto gpu_execution = drex::agent::ConfigureExecutionInventory(
        MakeInventory(), gpu_options);
    ok &= Expect(gpu_execution.accepts_tasks &&
                     gpu_execution.compute_resources.size() == 2 &&
                     gpu_execution.compute_resources.back().kind ==
                         drex::resource::ComputeKind::kGpu &&
                     gpu_execution.compute_resources.back().labels.at(
                         "drex.control.backend") == "xsched-cuda-up" &&
                     gpu_execution.compute_resources.back().labels.at(
                         "drex.control.granularity") == "command-queue" &&
                     gpu_execution.compute_resources.back().labels.at(
                         "drex.control.share") == "weighted" &&
                     gpu_execution.compute_resources.back().labels.at(
                         "drex.control.work_conserving") == "true" &&
                     gpu_execution.compute_resources.back().labels.at(
                         "drex.isolation.compute") == "false" &&
                     gpu_execution.compute_resources.back().labels.at(
                         "drex.isolation.memory") == "false" &&
                     gpu_execution.compute_resources.back().labels.at(
                         "drex.isolation.device") == "false" &&
                     gpu_execution.network_channels.empty(),
                 "GPU execution inventory should publish weighted UP control without isolation claims");

    auto multi_gpu_inventory = MakeInventory();
    auto second_gpu = multi_gpu_inventory.compute_resources.back();
    second_gpu.resource_id = "gpu-1";
    multi_gpu_inventory.compute_resources.push_back(std::move(second_gpu));
    const auto unsupported_domain =
        drex::agent::ConfigureExecutionInventory(
            std::move(multi_gpu_inventory), gpu_options);
    ok &= Expect(!unsupported_domain.accepts_tasks,
                 "node-global UP should fail closed when a node publishes multiple GPUs");

    auto inventory_without_gpu = MakeInventory();
    inventory_without_gpu.compute_resources.pop_back();
    const auto missing_gpu = drex::agent::ConfigureExecutionInventory(
        std::move(inventory_without_gpu), gpu_options);
    ok &= Expect(!missing_gpu.accepts_tasks,
                 "GPU execution should fail closed without a discovered GPU");

    drex::agent::ExecutionInventoryOptions missing_cpu_options;
    missing_cpu_options.execution_enabled = true;
    const auto without_delegation =
        drex::agent::ConfigureExecutionInventory(MakeInventory(),
                                                 missing_cpu_options);
    ok &= Expect(!without_delegation.accepts_tasks &&
                     without_delegation.cpu_core_count == 0 &&
                     without_delegation.cpu_core_ids.empty(),
                 "CPU execution must fail closed without delegated CPUs");
    return ok;
}

} // namespace

int main() {
    if (TestExecutionAdmissionInventory()) {
        std::cout << "execution_inventory_test: PASS\n";
        return 0;
    }
    return 1;
}
