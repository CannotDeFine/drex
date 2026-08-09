#include "agent/scheduling/allocation_validator.h"
#include "agent/scheduling/scheduling_backend.h"
#include "agent/scheduling/xsched_cuda_backend.h"

#include "drex/control/v1/controller.pb.h"

#include "common/resource_model.h"

#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

namespace {

namespace api = ::drex::control::v1;
using drex::agent::NodeAllocationValidator;
using drex::agent::SchedulingBackend;
using drex::agent::XschedCudaBackend;
using drex::agent::XschedCudaBackendOptions;
using drex::agent::XschedNodeServerProbe;
using drex::agent::XschedSchedulerMode;
using drex::resource::ComputeCapacity;
using drex::resource::ComputeKind;
using drex::resource::ComputeResourceDescriptor;
using drex::resource::ComputeTier;
using drex::resource::NetworkChannelDescriptor;
using drex::resource::NetworkKind;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

class TemporaryXschedInstall {
  public:
    TemporaryXschedInstall()
        : directory_(std::filesystem::temp_directory_path() /
                     ("drex-xsched-test-" + std::to_string(getpid()))) {
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
        std::filesystem::create_directories(directory_);
        std::ofstream shim(directory_ / "libshimcuda.so");
        shim << "test shim";
        shim.close();
        std::filesystem::create_symlink("libshimcuda.so", directory_ / "libcuda.so");
    }

    ~TemporaryXschedInstall() {
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
    }

    TemporaryXschedInstall(const TemporaryXschedInstall &) = delete;
    TemporaryXschedInstall &operator=(const TemporaryXschedInstall &) = delete;

    [[nodiscard]] const std::filesystem::path &directory() const { return directory_; }

  private:
    std::filesystem::path directory_;
};

class StaticNodeServerProbe final : public XschedNodeServerProbe {
  public:
    explicit StaticNodeServerProbe(std::string error = {}) : error_(std::move(error)) {}

    [[nodiscard]] std::string ReadinessError() const override { return error_; }

  private:
    std::string error_;
};

NodeDescriptor MakeInventory() {
    NodeDescriptor inventory;
    inventory.node_id = "node-a";
    inventory.cpu_core_count = 8;
    inventory.memory_bytes = 64ULL * 1024 * 1024 * 1024;
    inventory.compute_resources.push_back(
        ComputeResourceDescriptor{"gpu:GPU-a", ComputeKind::kGpu, {}, "NVIDIA", "test-gpu", "gpu-profile", ComputeTier::kHigh, {}, ComputeCapacity{16ULL * 1024 * 1024 * 1024, 80, 100}});
    inventory.compute_resources.push_back(
        ComputeResourceDescriptor{"cpu:package-0", ComputeKind::kCpu, {}, "generic", "test-cpu", "cpu-profile", ComputeTier::kMedium, {}, ComputeCapacity{0, 32, 100}});
    inventory.network_channels.push_back(
        NetworkChannelDescriptor{"eth0", NetworkKind::kEthernet, {}, "fabric-a", 10'000, 10, {}});
    return inventory;
}

api::Allocation MakeAllocation(api::ComputeKind kind = api::COMPUTE_KIND_GPU,
                               std::uint32_t utilization_percent = 80) {
    api::Allocation allocation;
    allocation.set_allocation_id("allocation-1");
    allocation.set_task_id("task-a");
    allocation.set_node_id("node-a");
    allocation.add_cpu_core_ids(0);
    allocation.set_memory_bytes(1'024);
    allocation.mutable_lease()->set_lease_id("lease-1");
    allocation.mutable_lease()->set_generation(1);
    allocation.mutable_lease()->set_expires_at_unix_ms(2'000);
    auto *compute = allocation.add_compute_resources();
    const bool is_cpu = kind == api::COMPUTE_KIND_CPU;
    compute->set_resource_id(is_cpu ? "cpu:package-0" : "gpu:GPU-a");
    compute->set_kind(kind);
    compute->set_profile(is_cpu ? "cpu-profile" : "gpu-profile");
    compute->set_tier(is_cpu ? api::COMPUTE_TIER_MEDIUM : api::COMPUTE_TIER_HIGH);
    compute->set_utilization_percent(utilization_percent);
    return allocation;
}

XschedCudaBackendOptions MakeOptions(const std::filesystem::path &library_directory) {
    XschedCudaBackendOptions options;
    options.library_directory = library_directory;
    options.scheduler_mode = XschedSchedulerMode::kNodeServer;
    options.node_server_probe = std::make_shared<StaticNodeServerProbe>();
    options.default_priority = 3;
    options.preemption_level = 2;
    options.command_threshold = 12;
    options.command_batch_size = 6;
    return options;
}

bool TestValidatedTransparentCudaLaunchPreparation() {
    TemporaryXschedInstall install;
    NodeAllocationValidator validator(MakeInventory());
    const auto validation = validator.Validate(MakeAllocation(), 1'000);
    if (!Expect(validation.ok(), "valid Controller allocation should pass node and lease validation: " +
                                     validation.error)) {
        return false;
    }

    std::unique_ptr<SchedulingBackend> backend =
        std::make_unique<XschedCudaBackend>(MakeOptions(install.directory()));
    const auto result = backend->Prepare(*validation.request);
    bool ok = true;
    ok &= Expect(backend->Name() == "xsched-cuda", "adapter should expose a stable DReX backend name");
    if (!Expect(result.ok(), "validated GPU allocation should prepare an XSched launch: " + result.error)) {
        return false;
    }

    const auto &launch = *result.launch_config;
    ok &= Expect(launch.environment.at("XSCHED_SCHEDULER") == "GLB",
                 "node-server mode should select the node-local XSched server");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE") == "ON",
                 "transparent scheduling should enable automatic XQueue creation");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE_PRIORITY") == "3" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_UTILIZATION") == "80",
                 "adapter priority and Controller allocation utilization should become XSched hints");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE_LEVEL") == "2" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_THRESHOLD") == "12" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_BATCH_SIZE") == "6",
                 "adapter should preserve validated preemption and batching configuration");
    ok &= Expect(launch.prepend_library_paths.size() == 1 &&
                     launch.prepend_library_paths.front() == install.directory(),
                 "validated CUDA shim directory should be prepended without constructing a shell command");

    XschedCudaBackendOptions local_options = MakeOptions(install.directory());
    local_options.scheduler_mode = XschedSchedulerMode::kProcessLocal;
    local_options.node_server_probe.reset();
    const auto local_result = XschedCudaBackend(local_options).Prepare(*validation.request);
    ok &= Expect(local_result.ok() &&
                     local_result.launch_config->environment.at("XSCHED_SCHEDULER") == "LCL",
                 "process-local mode should not require a node-server readiness probe");
    return ok;
}

bool TestAllocationValidationRejectsWrongOrExpiredLease() {
    NodeAllocationValidator validator(MakeInventory());
    bool ok = true;

    api::Allocation wrong_node = MakeAllocation();
    wrong_node.set_node_id("node-b");
    ok &= Expect(!validator.Validate(wrong_node, 1'000).ok(),
                 "allocation for another device node must be rejected");

    ok &= Expect(!validator.Validate(MakeAllocation(), 2'000).ok(),
                 "allocation must be rejected at its exact lease deadline");

    api::Allocation skew_tolerant = MakeAllocation();
    skew_tolerant.mutable_lease()->set_remaining_duration_ms(1'000);
    ok &= Expect(validator.Validate(skew_tolerant, 20'000).ok(),
                 "relative lease duration should avoid comparing node clocks");

    api::Allocation missing_generation = MakeAllocation();
    missing_generation.mutable_lease()->set_generation(0);
    ok &= Expect(!validator.Validate(missing_generation, 1'000).ok(),
                 "allocation without a lease generation must be rejected");

    api::Allocation invalid_custom_kind = MakeAllocation();
    invalid_custom_kind.mutable_compute_resources(0)->set_custom_kind("not-a-gpu-kind");
    ok &= Expect(!validator.Validate(invalid_custom_kind, 1'000).ok(),
                 "built-in allocation kinds must reject a custom kind name");

    api::Allocation duplicate_resource = MakeAllocation();
    *duplicate_resource.add_compute_resources() = duplicate_resource.compute_resources(0);
    ok &= Expect(!validator.Validate(duplicate_resource, 1'000).ok(),
                 "allocated compute resource IDs must be unique");

    ok &= Expect(!validator.Validate(MakeAllocation(api::COMPUTE_KIND_GPU, 0), 1'000).ok(),
                 "allocated utilization must be a positive percentage");

    api::Allocation unknown_resource = MakeAllocation();
    unknown_resource.mutable_compute_resources(0)->set_resource_id("gpu:unknown");
    ok &= Expect(!validator.Validate(unknown_resource, 1'000).ok(),
                 "allocation must reference a compute resource in local inventory");

    api::Allocation invalid_cpu_core = MakeAllocation();
    invalid_cpu_core.add_cpu_core_ids(8);
    ok &= Expect(!validator.Validate(invalid_cpu_core, 1'000).ok(),
                 "allocation must reference CPU cores in local inventory");

    api::Allocation excessive_memory = MakeAllocation();
    excessive_memory.set_memory_bytes(MakeInventory().memory_bytes + 1);
    ok &= Expect(!validator.Validate(excessive_memory, 1'000).ok(),
                 "allocation must not exceed node memory inventory");

    api::Allocation unknown_network = MakeAllocation();
    auto *network = unknown_network.mutable_network();
    network->set_channel_id("eth-unknown");
    network->set_kind(api::NETWORK_KIND_ETHERNET);
    network->set_fabric_id("fabric-a");
    network->set_bandwidth_mbps(1'000);
    ok &= Expect(!validator.Validate(unknown_network, 1'000).ok(),
                 "allocation must reference a network channel in local inventory");
    return ok;
}

bool TestBackendFailsClosedWithoutXschedRuntime() {
    TemporaryXschedInstall install;
    NodeAllocationValidator validator(MakeInventory());
    const auto gpu = validator.Validate(MakeAllocation(), 1'000);
    const auto cpu = validator.Validate(MakeAllocation(api::COMPUTE_KIND_CPU), 1'000);
    if (!gpu.ok() || !cpu.ok()) {
        return Expect(false, "test allocations should pass generic node validation");
    }

    bool ok = true;
    ok &= Expect(!XschedCudaBackend(MakeOptions(install.directory())).Prepare(*cpu.request).ok(),
                 "CUDA adapter must reject a validated non-GPU allocation");

    XschedCudaBackendOptions missing_install = MakeOptions(install.directory() / "missing");
    ok &= Expect(!XschedCudaBackend(missing_install).Prepare(*gpu.request).ok(),
                 "adapter must reject a missing XSched installation directory");

    XschedCudaBackendOptions relative_install = MakeOptions("relative/xsched/lib");
    ok &= Expect(!XschedCudaBackend(relative_install).Prepare(*gpu.request).ok(),
                 "adapter must reject a relative XSched installation path");

    XschedCudaBackendOptions invalid_batch = MakeOptions(install.directory());
    invalid_batch.command_batch_size = invalid_batch.command_threshold + 1;
    ok &= Expect(!XschedCudaBackend(invalid_batch).Prepare(*gpu.request).ok(),
                 "adapter must reject a command batch larger than its threshold");

    XschedCudaBackendOptions unavailable_server = MakeOptions(install.directory());
    unavailable_server.node_server_probe =
        std::make_shared<StaticNodeServerProbe>("node service is not running");
    ok &= Expect(!XschedCudaBackend(unavailable_server).Prepare(*gpu.request).ok(),
                 "node-server mode must reject an unavailable xserver");

    XschedCudaBackendOptions missing_probe = MakeOptions(install.directory());
    missing_probe.node_server_probe.reset();
    ok &= Expect(!XschedCudaBackend(missing_probe).Prepare(*gpu.request).ok(),
                 "node-server mode must require an explicit readiness probe");

    std::filesystem::remove(install.directory() / "libcuda.so");
    ok &= Expect(!XschedCudaBackend(MakeOptions(install.directory())).Prepare(*gpu.request).ok(),
                 "adapter must reject an installation without a CUDA interception alias");

    std::filesystem::create_symlink("libshimcuda.so", install.directory() / "libcuda.so");
    std::filesystem::remove(install.directory() / "libshimcuda.so");
    ok &= Expect(!XschedCudaBackend(MakeOptions(install.directory())).Prepare(*gpu.request).ok(),
                 "adapter must reject an installation without the CUDA shim");
    return ok;
}

} // namespace

int main() {
    const bool ok = TestValidatedTransparentCudaLaunchPreparation() &&
                    TestAllocationValidationRejectsWrongOrExpiredLease() &&
                    TestBackendFailsClosedWithoutXschedRuntime();
    if (ok) {
        std::cout << "xsched_cuda_backend_test: PASS\n";
        return 0;
    }
    return 1;
}
