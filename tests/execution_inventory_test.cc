#include "agent/execution_inventory.h"

#include <cstdint>
#include <iostream>
#include <string>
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
    const auto status_only =
        drex::agent::ConfigureCpuExecutionInventory(MakeInventory(), false, {},
                                                    0);
    bool ok = true;
    ok &= Expect(!status_only.accepts_tasks &&
                     status_only.compute_resources.size() == 2 &&
                     status_only.network_channels.size() == 1,
                 "status-only inventory should remain visible but unschedulable");

    const auto cpu_execution =
        drex::agent::ConfigureCpuExecutionInventory(MakeInventory(), true,
                                                    {2, 3, 4, 8}, 16'384);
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

    const auto without_delegation =
        drex::agent::ConfigureCpuExecutionInventory(MakeInventory(), true, {},
                                                    0);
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
