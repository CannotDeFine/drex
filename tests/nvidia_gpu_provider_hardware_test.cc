#include "agent/providers/nvidia_gpu_provider.h"

#include <iostream>
#include <string>

namespace {

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

} // namespace

int main() {
    const auto result = drex::agent::NvidiaGpuProvider().Discover();
    if (!result.ok()) {
        std::cout << "SKIP: NVIDIA hardware inventory is unavailable: " << result.error << '\n';
        return 77;
    }
    if (result.inventory.compute_resources.empty()) {
        std::cout << "SKIP: NVIDIA hardware inventory contains no accessible GPUs\n";
        return 77;
    }

    bool ok = true;
    for (const auto &gpu : result.inventory.compute_resources) {
        ok &= Expect(gpu.kind == drex::resource::ComputeKind::kGpu,
                     "hardware provider should publish only GPU resources");
        ok &= Expect(!gpu.resource_id.empty() && !gpu.model.empty() && gpu.capacity.memory_bytes > 0,
                     "hardware GPU inventory should include stable identity, model, and memory");
        const auto hardware_backed = gpu.labels.find("hardware_backed");
        ok &= Expect(hardware_backed != gpu.labels.end() && hardware_backed->second == "true",
                     "hardware GPU inventory should preserve validation evidence");
    }
    if (ok) {
        std::cout << "nvidia_gpu_provider_hardware_test: PASS ("
                  << result.inventory.compute_resources.size() << " GPU(s))\n";
        return 0;
    }
    return 1;
}
