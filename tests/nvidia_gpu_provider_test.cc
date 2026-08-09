#include "agent/providers/nvidia_gpu_provider.h"

#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using drex::agent::NvidiaDeviceInfo;
using drex::agent::NvidiaDeviceQueryResult;
using drex::agent::NvidiaDeviceSource;
using drex::agent::NvidiaGpuProvider;
using drex::agent::NvidiaGpuProviderOptions;
using drex::resource::ComputeKind;
using drex::resource::ComputeTier;

class StaticNvidiaDeviceSource final : public NvidiaDeviceSource {
  public:
    explicit StaticNvidiaDeviceSource(NvidiaDeviceQueryResult result) : result_(std::move(result)) {}

    [[nodiscard]] NvidiaDeviceQueryResult Query() const override { return result_; }

  private:
    NvidiaDeviceQueryResult result_;
};

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

struct TestDeviceCapacity {
    std::uint64_t memory_bytes;
    std::uint32_t multiprocessors;
};

NvidiaDeviceInfo MakeDevice(std::string uuid, std::string name,
                            TestDeviceCapacity capacity) {
    NvidiaDeviceInfo device;
    device.uuid = std::move(uuid);
    device.name = std::move(name);
    device.pci_bus_id = "00000000:3b:00.0";
    device.memory_bytes = capacity.memory_bytes;
    device.compute_units = capacity.multiprocessors;
    device.compute_capability_major = 7;
    device.compute_capability_minor = 0;
    return device;
}

bool TestMapsNvidiaDevicesToGpuResources() {
    std::vector<NvidiaDeviceInfo> devices;
    devices.push_back(MakeDevice(
        "GPU-stable-one", "Test GPU 1", {16ULL * 1024 * 1024 * 1024, 80}));
    devices.push_back(MakeDevice(
        "GPU-stable-two", "Test GPU 2", {32ULL * 1024 * 1024 * 1024, 120}));

    NvidiaGpuProviderOptions options;
    options.profile = "gpu-high";
    options.tier = ComputeTier::kHigh;
    const auto source = std::make_shared<StaticNvidiaDeviceSource>(NvidiaDeviceQueryResult::Success(std::move(devices)));
    const auto result = NvidiaGpuProvider(source, options).Discover();

    bool ok = true;
    ok &= Expect(result.ok(), "valid NVIDIA inventory should be discovered");
    ok &= Expect(result.inventory.compute_resources.size() == 2,
                 "each physical NVIDIA GPU should become one compute resource");
    if (result.inventory.compute_resources.size() != 2) {
        return false;
    }
    const auto &first = result.inventory.compute_resources[0];
    ok &= Expect(first.resource_id == "gpu:GPU-stable-one" && first.kind == ComputeKind::kGpu,
                 "GPU UUID should define the stable node-local resource ID");
    ok &= Expect(first.vendor == "NVIDIA" && first.model == "Test GPU 1",
                 "GPU vendor and model should preserve NVML identity");
    ok &= Expect(first.profile == "gpu-high" && first.tier == ComputeTier::kHigh,
                 "GPU profile and tier should come from explicit provider options");
    ok &= Expect(first.capacity.memory_bytes == 16ULL * 1024 * 1024 * 1024 && first.capacity.compute_units == 80,
                 "GPU capacity should preserve memory and streaming multiprocessor count");
    ok &= Expect(first.labels.at("pci_bus_id") == "00000000:3b:00.0" &&
                     first.labels.at("compute_capability") == "7.0" && first.labels.at("hardware_backed") == "true",
                 "GPU labels should preserve binding and hardware evidence");
    return ok;
}

bool TestPropagatesDeviceSourceFailure() {
    const auto source = std::make_shared<StaticNvidiaDeviceSource>(
        NvidiaDeviceQueryResult::Failure("driver is unavailable"));
    const auto result = NvidiaGpuProvider(source).Discover();
    return Expect(!result.ok() && result.error == "driver is unavailable",
                  "NVML initialization failures should remain visible to the collector");
}

bool TestRejectsDuplicateGpuUuid() {
    std::vector<NvidiaDeviceInfo> devices;
    devices.push_back(MakeDevice("GPU-duplicate", "Test GPU", {1024, 1}));
    devices.push_back(MakeDevice("GPU-duplicate", "Test GPU", {1024, 1}));
    const auto source = std::make_shared<StaticNvidiaDeviceSource>(NvidiaDeviceQueryResult::Success(std::move(devices)));
    const auto result = NvidiaGpuProvider(source).Discover();
    return Expect(!result.ok() && result.error.find("duplicate GPU UUID") != std::string::npos,
                  "duplicate GPU UUIDs should reject provider inventory atomically");
}

} // namespace

int main() {
    const bool ok = TestMapsNvidiaDevicesToGpuResources() && TestPropagatesDeviceSourceFailure() &&
                    TestRejectsDuplicateGpuUuid();
    if (ok) {
        std::cout << "nvidia_gpu_provider_test: PASS\n";
        return 0;
    }
    return 1;
}
