#include "agent/execution_inventory.h"

#include <iostream>
#include <string>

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
        drex::agent::ConfigureCpuExecutionInventory(MakeInventory(), false);
    bool ok = true;
    ok &= Expect(!status_only.accepts_tasks &&
                     status_only.compute_resources.size() == 2 &&
                     status_only.network_channels.size() == 1,
                 "status-only inventory should remain visible but unschedulable");

    const auto cpu_execution =
        drex::agent::ConfigureCpuExecutionInventory(MakeInventory(), true);
    ok &= Expect(cpu_execution.accepts_tasks &&
                     cpu_execution.compute_resources.size() == 1 &&
                     cpu_execution.compute_resources.front().kind ==
                         drex::resource::ComputeKind::kCpu &&
                     cpu_execution.network_channels.empty(),
                 "CPU execution inventory must not advertise unenforced resources");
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
