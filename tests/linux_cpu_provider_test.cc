#include "agent/providers/linux_cpu_provider.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

using drex::agent::LinuxCpuProvider;
using drex::agent::LinuxCpuProviderOptions;
using drex::resource::ComputeKind;
using drex::resource::ComputeTier;

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                ("drex-linux-cpu-provider-test-" + std::to_string(getpid()) + "-" + std::to_string(nonce));
        fs::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path_, error);
    }

    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;

    [[nodiscard]] const fs::path &path() const { return path_; }

  private:
    fs::path path_;
};

bool WriteFile(const fs::path &path, const std::string &contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << contents;
    return output.good();
}

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

LinuxCpuProviderOptions MakeOptions(const fs::path &root) {
    LinuxCpuProviderOptions options;
    options.cpu_online_path = root / "online";
    options.cpu_info_path = root / "cpuinfo";
    options.memory_info_path = root / "meminfo";
    options.profile = "cpu-medium";
    options.tier = ComputeTier::kMedium;
    return options;
}

bool TestDiscoversLinuxCpuInventory() {
    TemporaryDirectory fixture;
    if (!WriteFile(fixture.path() / "online", "0-3,8,10-11\n") ||
        !WriteFile(fixture.path() / "cpuinfo",
                   "processor : 0\nvendor_id : GenuineTest\nmodel name : DReX Test CPU\n\nprocessor : 1\n") ||
        !WriteFile(fixture.path() / "meminfo", "MemTotal:       32768 kB\nMemFree: 1024 kB\n")) {
        return Expect(false, "CPU fixture files should be writable");
    }

    const auto result = LinuxCpuProvider(MakeOptions(fixture.path())).Discover();
    bool ok = true;
    ok &= Expect(result.ok(), "valid Linux CPU fixture should be discovered");
    ok &= Expect(result.inventory.cpu_core_count == 7, "CPU ranges should count online logical CPUs exactly");
    ok &= Expect(result.inventory.cpu_core_ids ==
                     std::vector<std::uint32_t>({0, 1, 2, 3, 8, 10, 11}),
                 "CPU provider should preserve non-contiguous logical CPU IDs");
    ok &= Expect(result.inventory.memory_bytes == 32ULL * 1024 * 1024,
                 "MemTotal should convert from KiB to bytes");
    ok &= Expect(result.inventory.compute_resources.size() == 1,
                 "CPU provider should publish one aggregate host CPU resource");
    if (result.inventory.compute_resources.empty()) {
        return false;
    }
    const auto &cpu = result.inventory.compute_resources.front();
    ok &= Expect(cpu.resource_id == "cpu:host" && cpu.kind == ComputeKind::kCpu,
                 "CPU resource should use a stable host-local identity");
    ok &= Expect(cpu.vendor == "GenuineTest" && cpu.model == "DReX Test CPU",
                 "CPU identity should come from cpuinfo");
    ok &= Expect(cpu.profile == "cpu-medium" && cpu.tier == ComputeTier::kMedium,
                 "CPU profile and tier should come from explicit provider options");
    ok &= Expect(cpu.capacity.compute_units == 7 && cpu.capacity.memory_bytes == 0,
                 "CPU resource should expose logical compute units while node memory remains a scalar capacity");
    ok &= Expect(cpu.labels.at("hardware_backed") == "true" && cpu.labels.at("provider") == "linux",
                 "CPU resource should identify its real provider boundary");
    return ok;
}

bool TestRejectsMalformedCpuSet() {
    TemporaryDirectory fixture;
    if (!WriteFile(fixture.path() / "online", "0-3,7-4\n") ||
        !WriteFile(fixture.path() / "cpuinfo", "vendor_id: test\nmodel name: test\n") ||
        !WriteFile(fixture.path() / "meminfo", "MemTotal: 1024 kB\n")) {
        return Expect(false, "CPU fixture files should be writable");
    }

    const auto result = LinuxCpuProvider(MakeOptions(fixture.path())).Discover();
    return Expect(!result.ok() && result.error.find("invalid CPU range") != std::string::npos,
                  "malformed CPU ranges should fail discovery");
}

} // namespace

int main() {
    const bool ok = TestDiscoversLinuxCpuInventory() && TestRejectsMalformedCpuSet();
    if (ok) {
        std::cout << "linux_cpu_provider_test: PASS\n";
        return 0;
    }
    return 1;
}
