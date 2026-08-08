#include "agent/scheduling/scheduling_backend.h"
#include "agent/scheduling/xsched_cuda_backend.h"

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>

namespace {

using drex::agent::AssignedComputeResource;
using drex::agent::NodeSchedulingRequest;
using drex::agent::SchedulingBackend;
using drex::agent::XschedCudaBackend;
using drex::agent::XschedCudaBackendOptions;
using drex::agent::XschedSchedulerMode;
using drex::resource::ComputeKind;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

NodeSchedulingRequest MakeRequest() {
    NodeSchedulingRequest request;
    request.task_id = "task-a";
    request.allocation_id = "allocation-1";
    request.lease_generation = 1;
    request.compute_resources.push_back(AssignedComputeResource{"gpu:GPU-a", ComputeKind::kGpu});
    return request;
}

XschedCudaBackendOptions MakeOptions() {
    XschedCudaBackendOptions options;
    options.library_directory = "/opt/xsched/lib";
    options.scheduler_mode = XschedSchedulerMode::kNodeServer;
    options.default_priority = 3;
    options.default_utilization_percent = 80;
    options.preemption_level = 2;
    options.command_threshold = 12;
    options.command_batch_size = 6;
    return options;
}

bool TestTransparentCudaLaunchPreparation() {
    std::unique_ptr<SchedulingBackend> backend = std::make_unique<XschedCudaBackend>(MakeOptions());
    const auto result = backend->Prepare(MakeRequest());
    bool ok = true;
    ok &= Expect(backend->Name() == "xsched-cuda", "adapter should expose a stable DReX backend name");
    if (!Expect(result.ok(), "valid leased GPU allocation should prepare an XSched launch: " + result.error)) {
        return false;
    }

    const auto &launch = *result.launch_config;
    ok &= Expect(launch.environment.at("XSCHED_SCHEDULER") == "GLB",
                 "node-server mode should select the node-local XSched server");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE") == "ON",
                 "transparent scheduling should enable automatic XQueue creation");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE_PRIORITY") == "3" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_UTILIZATION") == "80",
                 "adapter defaults should become per-process XSched hints");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE_LEVEL") == "2" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_THRESHOLD") == "12" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_BATCH_SIZE") == "6",
                 "adapter should preserve validated preemption and batching configuration");
    ok &= Expect(launch.prepend_library_paths.size() == 1 &&
                     launch.prepend_library_paths.front() == std::filesystem::path("/opt/xsched/lib"),
                 "CUDA shim directory should be prepended without constructing a shell command");
    return ok;
}

bool TestPerAllocationHintsAndLocalMode() {
    XschedCudaBackendOptions options = MakeOptions();
    options.scheduler_mode = XschedSchedulerMode::kProcessLocal;
    XschedCudaBackend backend(options);
    NodeSchedulingRequest request = MakeRequest();
    request.priority = -5;
    request.utilization_percent = 25;

    const auto result = backend.Prepare(request);
    if (!Expect(result.ok(), "valid request-specific hints should override adapter defaults")) {
        return false;
    }
    const auto &environment = result.launch_config->environment;
    return Expect(environment.at("XSCHED_SCHEDULER") == "LCL" &&
                      environment.at("XSCHED_AUTO_XQUEUE_PRIORITY") == "-5" &&
                      environment.at("XSCHED_AUTO_XQUEUE_UTILIZATION") == "25",
                  "request hints and process-local mode should map exactly to XSched settings");
}

bool TestInvalidLeaseResourceAndConfiguration() {
    bool ok = true;
    XschedCudaBackend backend(MakeOptions());

    NodeSchedulingRequest missing_lease = MakeRequest();
    missing_lease.lease_generation = 0;
    ok &= Expect(!backend.Prepare(missing_lease).ok(),
                 "backend must reject work that is not bound to a Controller lease");

    NodeSchedulingRequest cpu_request = MakeRequest();
    cpu_request.compute_resources.front().kind = ComputeKind::kCpu;
    ok &= Expect(!backend.Prepare(cpu_request).ok(),
                 "CUDA adapter must reject a non-GPU allocation");

    NodeSchedulingRequest invalid_hint = MakeRequest();
    invalid_hint.utilization_percent = 101;
    ok &= Expect(!backend.Prepare(invalid_hint).ok(),
                 "adapter must reject an invalid per-allocation utilization hint");

    XschedCudaBackendOptions relative_path = MakeOptions();
    relative_path.library_directory = "xsched/lib";
    ok &= Expect(!XschedCudaBackend(relative_path).Prepare(MakeRequest()).ok(),
                 "machine-specific library configuration must use an explicit absolute path");

    XschedCudaBackendOptions invalid_batch = MakeOptions();
    invalid_batch.command_batch_size = invalid_batch.command_threshold + 1;
    ok &= Expect(!XschedCudaBackend(invalid_batch).Prepare(MakeRequest()).ok(),
                 "command batch size must not exceed the launch threshold");
    return ok;
}

} // namespace

int main() {
    const bool ok = TestTransparentCudaLaunchPreparation() && TestPerAllocationHintsAndLocalMode() &&
                    TestInvalidLeaseResourceAndConfiguration();
    if (ok) {
        std::cout << "xsched_cuda_backend_test: PASS\n";
        return 0;
    }
    return 1;
}
