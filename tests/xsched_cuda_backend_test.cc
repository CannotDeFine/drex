#include "agent/scheduling/allocation_validator.h"
#include "agent/scheduling/scheduling_backend.h"
#include "agent/scheduling/scheduling_backend_factory.h"
#include "agent/scheduling/scheduling_backend_health.h"
#include "agent/scheduling/xsched_cuda_backend.h"

#include "drex/control/v1/controller.pb.h"
#include "drex/agent/v1/agent.pb.h"

#include "common/resource_model.h"

#include <brpc/closure_guard.h>
#include <brpc/controller.h>
#include <brpc/server.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace {

namespace api = ::drex::control::v1;
namespace agent_api = ::drex::agent::v1;
using drex::agent::AssignedComputeResource;
using drex::agent::NodeAllocationValidator;
using drex::agent::SchedulingBackend;
using drex::agent::SchedulingBackendConfiguration;
using drex::agent::SchedulingBackendHealthMonitor;
using drex::agent::SchedulingBackendHealthMonitorOptions;
using drex::agent::SchedulingPreparationResult;
using drex::agent::SchedulingRuntimeUpdate;
using drex::agent::SchedulingRuntimeWorkload;
using drex::agent::XschedCudaUpBackend;
using drex::agent::XschedCudaUpBackendOptions;
using drex::agent::XschedNodeServerProbe;
using drex::agent::XschedXQueueIdentity;
using drex::agent::XschedXQueueQueryResult;
using drex::agent::XschedXQueueUtilizationHint;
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
        std::filesystem::create_symlink("libshimcuda.so", directory_ / "libcuda.so.1");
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

class CountingNodeServerProbe final : public XschedNodeServerProbe {
  public:
    [[nodiscard]] std::string ReadinessError() const override {
        ++calls_;
        return {};
    }

    [[nodiscard]] std::uint32_t calls() const { return calls_.load(); }

  private:
    mutable std::atomic<std::uint32_t> calls_{0};
};

class RuntimeNodeServerProbe final : public XschedNodeServerProbe {
  public:
    [[nodiscard]] std::string ReadinessError() const override { return {}; }

    [[nodiscard]] XschedXQueueQueryResult QueryXQueues() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        ++query_calls_;
        return {queues_, query_error_};
    }

    [[nodiscard]] std::string SetXQueueUtilization(
        const XschedXQueueUtilizationHint &hint) const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!update_error_.empty()) {
            return update_error_;
        }
        updates_.emplace_back(hint.handle, hint.utilization_percent);
        return {};
    }

    void SetQueues(std::vector<XschedXQueueIdentity> queues) {
        std::lock_guard<std::mutex> lock(mutex_);
        queues_ = std::move(queues);
    }

    void SetQueryError(std::string error) {
        std::lock_guard<std::mutex> lock(mutex_);
        query_error_ = std::move(error);
    }

    [[nodiscard]] std::vector<std::tuple<std::uint64_t, std::uint32_t>>
    updates() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return updates_;
    }

    [[nodiscard]] std::size_t query_calls() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return query_calls_;
    }

  private:
    mutable std::mutex mutex_;
    std::vector<XschedXQueueIdentity> queues_;
    std::string query_error_;
    std::string update_error_;
    mutable std::vector<std::tuple<std::uint64_t, std::uint32_t>> updates_;
    mutable std::size_t query_calls_{0};
};

class BlockingRuntimeNodeServerProbe final : public XschedNodeServerProbe {
  public:
    [[nodiscard]] std::string ReadinessError() const override { return {}; }

    [[nodiscard]] XschedXQueueQueryResult QueryXQueues() const override {
        std::unique_lock<std::mutex> lock(mutex_);
        query_started_ = true;
        wakeup_.notify_all();
        wakeup_.wait(lock, [this]() { return release_query_; });
        return {};
    }

    [[nodiscard]] bool WaitForQuery() const {
        std::unique_lock<std::mutex> lock(mutex_);
        return wakeup_.wait_for(lock, std::chrono::seconds(1),
                                [this]() { return query_started_; });
    }

    void ReleaseQuery() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            release_query_ = true;
        }
        wakeup_.notify_all();
    }

  private:
    mutable std::mutex mutex_;
    mutable std::condition_variable wakeup_;
    mutable bool query_started_{false};
    mutable bool release_query_{false};
};

class MutableNodeServerProbe final : public XschedNodeServerProbe {
  public:
    explicit MutableNodeServerProbe(std::string error = {})
        : error_(std::move(error)) {}

    [[nodiscard]] std::string ReadinessError() const override {
        std::lock_guard<std::mutex> lock(mutex_);
        if (throws_) {
            throw std::runtime_error("probe failure");
        }
        return error_;
    }

    void SetError(std::string error) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = std::move(error);
    }

    void SetThrows(bool throws) {
        std::lock_guard<std::mutex> lock(mutex_);
        throws_ = throws;
    }

  private:
    mutable std::mutex mutex_;
    std::string error_;
    bool throws_{false};
};

class MutableHealthBackend final : public SchedulingBackend {
  public:
    [[nodiscard]] std::string_view Name() const override {
        return "mutable-health";
    }

    SchedulingPreparationResult Prepare(
        const drex::agent::ValidatedSchedulingRequest &) const override {
        return SchedulingPreparationResult::Failure("not used by this test");
    }

    void SetError(std::string error) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = std::move(error);
    }

  protected:
    [[nodiscard]] std::string ProbeReadiness() override {
        std::lock_guard<std::mutex> lock(mutex_);
        return error_;
    }

  private:
    mutable std::mutex mutex_;
    std::string error_;
};

class BlockingHealthBackend final : public SchedulingBackend {
  public:
    [[nodiscard]] std::string_view Name() const override {
        return "blocking-health";
    }

    SchedulingPreparationResult Prepare(
        const drex::agent::ValidatedSchedulingRequest &) const override {
        return SchedulingPreparationResult::Failure("not used by this test");
    }

    [[nodiscard]] bool WaitForProbe() {
        std::unique_lock<std::mutex> lock(mutex_);
        return wakeup_.wait_for(lock, std::chrono::seconds(1),
                                [this]() { return probe_started_; });
    }

    void ReleaseProbe() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            release_probe_ = true;
        }
        wakeup_.notify_all();
    }

  protected:
    [[nodiscard]] std::string ProbeReadiness() override {
        std::unique_lock<std::mutex> lock(mutex_);
        probe_started_ = true;
        wakeup_.notify_all();
        wakeup_.wait(lock, [this]() { return release_probe_; });
        return {};
    }

  private:
    std::mutex mutex_;
    std::condition_variable wakeup_;
    bool probe_started_{false};
    bool release_probe_{false};
};

class PolicyService final : public api::ControllerService {
  public:
    void SetResponse(int status_code, std::string body) {
        std::lock_guard<std::mutex> lock(mutex_);
        status_code_ = status_code;
        body_ = std::move(body);
    }

    void SetXQueuesResponse(int status_code, std::string body) {
        std::lock_guard<std::mutex> lock(mutex_);
        xqueues_status_code_ = status_code;
        xqueues_body_ = std::move(body);
    }

    void ListNodes(google::protobuf::RpcController *controller,
                   const api::ListNodesRequest *, api::ListNodesResponse *,
                   google::protobuf::Closure *done) override {
        brpc::ClosureGuard done_guard(done);
        std::lock_guard<std::mutex> lock(mutex_);
        auto *rpc = static_cast<brpc::Controller *>(controller);
        rpc->http_response().set_status_code(status_code_);
        rpc->response_attachment().append(body_);
    }

    void ListTasks(google::protobuf::RpcController *controller,
                   const api::ListTasksRequest *, api::ListTasksResponse *,
                   google::protobuf::Closure *done) override {
        brpc::ClosureGuard done_guard(done);
        std::lock_guard<std::mutex> lock(mutex_);
        auto *rpc = static_cast<brpc::Controller *>(controller);
        rpc->http_response().set_status_code(xqueues_status_code_);
        rpc->response_attachment().append(xqueues_body_);
    }

  private:
    mutable std::mutex mutex_;
    int status_code_{200};
    std::string body_{"{\"policy\":4}"};
    int xqueues_status_code_{200};
    std::string xqueues_body_{"{\"xqueues\":[]}"};
};

class HintService final : public agent_api::AgentService {
  public:
    [[nodiscard]] std::vector<std::string> requests() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return requests_;
    }

    [[nodiscard]] bool received_json_post() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return received_json_post_;
    }

    void GetStatus(google::protobuf::RpcController *controller,
                   const agent_api::GetStatusRequest *,
                   agent_api::GetStatusResponse *,
                   google::protobuf::Closure *done) override {
        brpc::ClosureGuard done_guard(done);
        std::lock_guard<std::mutex> lock(mutex_);
        auto *rpc = static_cast<brpc::Controller *>(controller);
        requests_.push_back(rpc->request_attachment().to_string());
        received_json_post_ =
            rpc->http_request().method() == brpc::HTTP_METHOD_POST &&
            rpc->http_request().content_type() == "application/json";
        rpc->http_response().set_status_code(200);
    }

  private:
    mutable std::mutex mutex_;
    std::vector<std::string> requests_;
    bool received_json_post_{false};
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

XschedCudaUpBackendOptions MakeOptions(
    const std::filesystem::path &library_directory) {
    XschedCudaUpBackendOptions options;
    options.library_directory = library_directory;
    options.node_server_probe = std::make_shared<StaticNodeServerProbe>();
    options.preemption_level = 2;
    options.command_threshold = 12;
    options.command_batch_size = 6;
    options.timeslice_us = 7'500;
    return options;
}

SchedulingPreparationResult PrepareAfterRefresh(
    XschedCudaUpBackendOptions options,
    const drex::agent::ValidatedSchedulingRequest &request) {
    XschedCudaUpBackend backend(std::move(options));
    (void)backend.RefreshReadiness();
    return backend.Prepare(request);
}

bool BuildAndProbeReady(
    const SchedulingBackendConfiguration &configuration) {
    auto composition = drex::agent::BuildSchedulingBackend(configuration);
    return composition.ok() && composition.backend != nullptr &&
           composition.backend->RefreshReadiness().empty();
}

bool TestValidatedTransparentCudaLaunchPreparation() {
    TemporaryXschedInstall install;
    NodeAllocationValidator validator(MakeInventory());
    const auto validation = validator.Validate(MakeAllocation(), 1'000);
    if (!Expect(validation.ok(), "valid Controller allocation should pass node and lease validation: " +
                                     validation.error) ||
        !validation.request) {
        return false;
    }

    auto probe = std::make_shared<CountingNodeServerProbe>();
    XschedCudaUpBackendOptions options = MakeOptions(install.directory());
    options.node_server_probe = probe;
    std::unique_ptr<SchedulingBackend> backend =
        std::make_unique<XschedCudaUpBackend>(std::move(options));
    (void)backend->RefreshReadiness();
    const auto result = backend->Prepare(*validation.request);
    bool ok = true;
    ok &= Expect(backend->Name() == "xsched-cuda-up",
                 "adapter should expose an explicitly UP-scoped backend name");
    const auto capabilities = backend->Capabilities();
    ok &= Expect(capabilities.backend == "xsched-cuda-up" &&
                     capabilities.policy == "up" &&
                     capabilities.domain == "node" &&
                     capabilities.granularity ==
                         drex::agent::SchedulingControlGranularity::kCommandQueue &&
                     capabilities.weighted_sharing &&
                     capabilities.work_conserving && capabilities.preemptive &&
                     !capabilities.compute_isolation &&
                     !capabilities.memory_isolation &&
                     !capabilities.device_isolation &&
                     capabilities.maximum_accelerators_per_node == 1,
                 "UP capabilities should disclose weighted queue control without hardware isolation");
    ok &= Expect(probe->calls() == 1,
                 "launch preparation should consume cached readiness without probing XSched");
    const auto &prepared = result.launch_config();
    if (!Expect(result.ok(),
                "validated GPU allocation should prepare an XSched launch: " +
                    result.error()) ||
        !prepared) {
        return false;
    }

    const auto &launch = *prepared;
    ok &= Expect(launch.environment.at("XSCHED_SCHEDULER") == "GLB",
                 "node-server mode should select the node-local XSched server");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE") == "ON",
                 "transparent scheduling should enable automatic XQueue creation");
    ok &= Expect(launch.environment.count("XSCHED_AUTO_XQUEUE_PRIORITY") == 0 &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_UTILIZATION") == "80" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_TIMESLICE") == "7500",
                 "Controller share and node timeslice should become UP hints without unrelated priority hints");
    ok &= Expect(launch.environment.at("XSCHED_AUTO_XQUEUE_LEVEL") == "2" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_THRESHOLD") == "12" &&
                     launch.environment.at("XSCHED_AUTO_XQUEUE_BATCH_SIZE") == "6",
                 "adapter should preserve validated preemption and batching configuration");
    ok &= Expect(launch.environment.at("CUDA_VISIBLE_DEVICES") == "GPU-a",
                 "adapter should bind CUDA visibility to the allocated GPU UUID");
    ok &= Expect(launch.prepend_library_paths.size() == 1 &&
                     launch.prepend_library_paths.front() == install.directory(),
                 "validated CUDA shim directory should be prepended without constructing a shell command");

    api::Allocation mixed_allocation = MakeAllocation();
    auto *cpu = mixed_allocation.add_compute_resources();
    cpu->set_resource_id("cpu:package-0");
    cpu->set_kind(api::COMPUTE_KIND_CPU);
    cpu->set_profile("cpu-profile");
    cpu->set_tier(api::COMPUTE_TIER_MEDIUM);
    cpu->set_utilization_percent(50);
    const auto mixed_validation = validator.Validate(mixed_allocation, 1'000);
    if (!Expect(mixed_validation.ok(),
                "mixed CPU and GPU allocation should pass node validation: " +
                    mixed_validation.error) ||
        !mixed_validation.request) {
        return false;
    }
    const auto mixed_result = backend->Prepare(*mixed_validation.request);
    const auto &mixed_config = mixed_result.launch_config();
    ok &= Expect(mixed_result.ok() && mixed_config &&
                     mixed_config->environment.at(
                         "CUDA_VISIBLE_DEVICES") == "GPU-a",
                 "CUDA backend should ignore CPU compute descriptors in a mixed allocation");

    NodeDescriptor multi_gpu_inventory = MakeInventory();
    ComputeResourceDescriptor second_gpu =
        multi_gpu_inventory.compute_resources.front();
    second_gpu.resource_id = "gpu:GPU-b";
    multi_gpu_inventory.compute_resources.push_back(std::move(second_gpu));
    NodeAllocationValidator multi_gpu_validator(
        std::move(multi_gpu_inventory));
    api::Allocation multi_gpu_allocation = MakeAllocation();
    auto *gpu_b = multi_gpu_allocation.add_compute_resources();
    *gpu_b = multi_gpu_allocation.compute_resources(0);
    gpu_b->set_resource_id("gpu:GPU-b");
    const auto multi_gpu_validation =
        multi_gpu_validator.Validate(multi_gpu_allocation, 1'000);
    ok &= Expect(multi_gpu_validation.ok() && multi_gpu_validation.request &&
                     !backend->Prepare(*multi_gpu_validation.request).ok(),
                 "node-global UP should reject a multi-GPU allocation rather than misstate per-device shares");

    return ok;
}

bool TestRuntimeXQueueShareReconciliation() {
    TemporaryXschedInstall install;
    auto probe = std::make_shared<RuntimeNodeServerProbe>();
    probe->SetQueues({{101, getpid()}, {999, 1}});
    XschedCudaUpBackendOptions options = MakeOptions(install.directory());
    options.node_server_probe = probe;
    XschedCudaUpBackend backend(std::move(options));
    bool ok = Expect(backend.RefreshReadiness().empty(),
                     "runtime-share backend should start ready");

    SchedulingRuntimeWorkload workload;
    workload.task_id = "task-a";
    workload.allocation_id = "allocation-1";
    workload.process_id = getpid();
    workload.compute_resources.push_back(
        AssignedComputeResource{"gpu:GPU-a", ComputeKind::kGpu, 80});
    backend.TrackRuntimeWorkload(workload);

    const SchedulingRuntimeUpdate first_update{
        "task-a", "allocation-1", 1, "gpu:GPU-a", 60};
    ok &= Expect(backend.UpdateRuntimeShare(first_update).ok(),
                 "runtime share should update the workload's existing XQueue");
    auto updates = probe->updates();
    ok &= Expect(updates ==
                     std::vector<std::tuple<std::uint64_t, std::uint32_t>>{
                         {101, 60}},
                 "runtime update should target only queues owned by the workload process group");

    ok &= Expect(backend.UpdateRuntimeShare(first_update).ok() &&
                     probe->updates().size() == 1,
                 "repeated revision should not send a duplicate XSched hint");

    probe->SetQueues({{101, getpid()}, {102, getpid()}, {999, 1}});
    ok &= Expect(backend.RefreshReadiness().empty(),
                 "health reconciliation should discover a later XQueue");
    updates = probe->updates();
    ok &= Expect(updates.size() == 2 && updates.back() ==
                                            std::tuple<std::uint64_t,
                                                       std::uint32_t>{102,
                                                                      60},
                 "new XQueue should inherit the latest desired share without a client retry");

    probe->SetQueryError("queue inventory unavailable");
    const SchedulingRuntimeUpdate second_update{
        "task-a", "allocation-1", 2, "gpu:GPU-a", 40};
    const auto unavailable = backend.UpdateRuntimeShare(second_update);
    ok &= Expect(!unavailable.ok() && unavailable.retryable(),
                 "temporary XQueue query failure should keep the command retryable");
    probe->SetQueryError({});
    ok &= Expect(backend.RefreshReadiness().empty(),
                 "health reconciliation should apply the retained desired share after recovery");
    updates = probe->updates();
    ok &= Expect(updates.size() == 4 &&
                     updates.at(2) ==
                         std::tuple<std::uint64_t, std::uint32_t>{101, 40} &&
                     updates.at(3) ==
                         std::tuple<std::uint64_t, std::uint32_t>{102, 40},
                 "recovery should converge every workload XQueue to the new revision");

    const SchedulingRuntimeUpdate stale_update{
        "task-a", "allocation-1", 1, "gpu:GPU-a", 60};
    ok &= Expect(!backend.UpdateRuntimeShare(stale_update).ok(),
                 "backend should reject a stale runtime-share revision");
    const SchedulingRuntimeUpdate mismatched_update{
        "other-task", "allocation-1", 3, "gpu:GPU-a", 50};
    ok &= Expect(!backend.UpdateRuntimeShare(mismatched_update).ok(),
                 "backend should fence updates to the tracked task identity");

    backend.ForgetRuntimeWorkload("allocation-1");
    const std::size_t queries_before_refresh = probe->query_calls();
    ok &= Expect(backend.RefreshReadiness().empty() &&
                     probe->query_calls() == queries_before_refresh,
                 "forgotten workloads should no longer trigger XQueue reconciliation");
    return ok;
}

bool TestRuntimeTrackingDoesNotWaitForXschedIo() {
    TemporaryXschedInstall install;
    auto probe = std::make_shared<BlockingRuntimeNodeServerProbe>();
    XschedCudaUpBackendOptions options = MakeOptions(install.directory());
    options.node_server_probe = probe;
    XschedCudaUpBackend backend(std::move(options));

    SchedulingRuntimeWorkload first;
    first.task_id = "blocking-task";
    first.allocation_id = "blocking-allocation";
    first.process_id = getpid();
    first.compute_resources.push_back(
        AssignedComputeResource{"gpu:GPU-a", ComputeKind::kGpu, 50});
    backend.TrackRuntimeWorkload(first);

    std::thread reconciliation([&backend]() {
        (void)backend.RefreshReadiness();
    });
    if (!Expect(probe->WaitForQuery(),
                "runtime reconciliation should enter its XSched query")) {
        probe->ReleaseQuery();
        reconciliation.join();
        return false;
    }

    std::atomic<bool> mutation_completed{false};
    std::thread mutation([&]() {
        SchedulingRuntimeWorkload second;
        second.task_id = "second-task";
        second.allocation_id = "second-allocation";
        second.process_id = getpid();
        second.compute_resources.push_back(
            AssignedComputeResource{"gpu:GPU-a", ComputeKind::kGpu, 50});
        backend.TrackRuntimeWorkload(second);
        backend.ForgetRuntimeWorkload(first.allocation_id);
        mutation_completed.store(true);
    });
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (!mutation_completed.load() &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool completed_without_io = mutation_completed.load();
    probe->ReleaseQuery();
    mutation.join();
    reconciliation.join();
    backend.ForgetRuntimeWorkload("second-allocation");
    return Expect(
        completed_without_io,
        "runtime tracking and cleanup must not wait for XSched HTTP I/O");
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
                 "allocated scheduling share must be a positive percentage");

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
    if (!gpu.ok() || !cpu.ok() || !gpu.request || !cpu.request) {
        return Expect(false, "test allocations should pass generic node validation");
    }

    bool ok = true;
    ok &= Expect(!PrepareAfterRefresh(MakeOptions(install.directory()),
                                      *cpu.request)
                      .ok(),
                 "CUDA adapter must reject a validated non-GPU allocation");

    XschedCudaUpBackendOptions missing_install =
        MakeOptions(install.directory() / "missing");
    ok &= Expect(!PrepareAfterRefresh(std::move(missing_install), *gpu.request).ok(),
                 "adapter must reject a missing XSched installation directory");

    XschedCudaUpBackendOptions relative_install =
        MakeOptions("relative/xsched/lib");
    ok &= Expect(!PrepareAfterRefresh(std::move(relative_install), *gpu.request).ok(),
                 "adapter must reject a relative XSched installation path");

    XschedCudaUpBackendOptions invalid_batch = MakeOptions(install.directory());
    invalid_batch.command_batch_size = invalid_batch.command_threshold + 1;
    ok &= Expect(!PrepareAfterRefresh(std::move(invalid_batch), *gpu.request).ok(),
                 "adapter must reject a command batch larger than its threshold");

    XschedCudaUpBackendOptions invalid_timeslice = MakeOptions(install.directory());
    invalid_timeslice.timeslice_us = 99;
    ok &= Expect(!PrepareAfterRefresh(std::move(invalid_timeslice),
                                      *gpu.request)
                      .ok(),
                 "adapter should reject an UP timeslice below XSched's range");

    XschedCudaUpBackendOptions excessive_timeslice =
        MakeOptions(install.directory());
    excessive_timeslice.timeslice_us = 100'001;
    ok &= Expect(!PrepareAfterRefresh(std::move(excessive_timeslice),
                                      *gpu.request)
                      .ok(),
                 "adapter should reject an UP timeslice above XSched's range");

    XschedCudaUpBackendOptions negative_threshold = MakeOptions(install.directory());
    negative_threshold.command_threshold = -1;
    ok &= Expect(!PrepareAfterRefresh(std::move(negative_threshold), *gpu.request).ok(),
                 "adapter must reject a negative command threshold");

    XschedCudaUpBackendOptions unavailable_server = MakeOptions(install.directory());
    unavailable_server.node_server_probe =
        std::make_shared<StaticNodeServerProbe>("node service is not running");
    const auto unavailable_result = PrepareAfterRefresh(
        std::move(unavailable_server), *gpu.request);
    ok &= Expect(!unavailable_result.ok() && unavailable_result.retryable(),
                 "node-server mode must reject an unavailable xserver");

    auto throwing_probe = std::make_shared<MutableNodeServerProbe>();
    XschedCudaUpBackendOptions throwing_options = MakeOptions(install.directory());
    throwing_options.node_server_probe = throwing_probe;
    XschedCudaUpBackend throwing_backend(std::move(throwing_options));
    ok &= Expect(throwing_backend.RefreshReadiness().empty(),
                 "throwing-probe test backend should start ready");
    throwing_probe->SetThrows(true);
    const std::string probe_error = throwing_backend.RefreshReadiness();
    const auto throwing_result = throwing_backend.Prepare(*gpu.request);
    ok &= Expect(!probe_error.empty() &&
                     throwing_backend.ReadinessError() == probe_error &&
                     !throwing_result.ok() && throwing_result.retryable(),
                 "probe exceptions must atomically drain launch preparation");

    XschedCudaUpBackendOptions missing_probe = MakeOptions(install.directory());
    missing_probe.node_server_probe.reset();
    ok &= Expect(!PrepareAfterRefresh(std::move(missing_probe), *gpu.request).ok(),
                 "node-server mode must require an explicit readiness probe");

    std::filesystem::remove(install.directory() / "libcuda.so.1");
    ok &= Expect(!PrepareAfterRefresh(MakeOptions(install.directory()),
                                      *gpu.request)
                      .ok(),
                 "adapter must require the CUDA runtime interception alias");

    std::filesystem::create_symlink("libshimcuda.so", install.directory() / "libcuda.so.1");
    std::filesystem::remove(install.directory() / "libcuda.so");
    ok &= Expect(!PrepareAfterRefresh(MakeOptions(install.directory()),
                                      *gpu.request)
                      .ok(),
                 "adapter must require the CUDA linker interception alias");
    std::filesystem::create_symlink("libshimcuda.so", install.directory() / "libcuda.so");
    std::filesystem::remove(install.directory() / "libshimcuda.so");
    ok &= Expect(!PrepareAfterRefresh(MakeOptions(install.directory()),
                                      *gpu.request)
                      .ok(),
                 "adapter must reject an installation without the CUDA shim");
    return ok;
}

bool TestProductionBackendComposition() {
    TemporaryXschedInstall install;
    bool ok = true;

    const auto disabled =
        drex::agent::BuildSchedulingBackend(SchedulingBackendConfiguration{});
    ok &= Expect(disabled.ok() && disabled.backend == nullptr &&
                     !disabled.enables_gpu_execution,
                 "the production scheduling backend should be disabled by default");

    SchedulingBackendConfiguration node;
    node.backend = "xsched-cuda-up";
    node.xsched_library_directory = install.directory();
    node.xsched_node_server_probe =
        std::make_shared<StaticNodeServerProbe>();
    auto node_backend = drex::agent::BuildSchedulingBackend(node);
    ok &= Expect(node_backend.ok() && node_backend.backend != nullptr &&
                     node_backend.enables_gpu_execution &&
                     node_backend.backend->Name() == "xsched-cuda-up",
                 "node-server XSched UP should compose after static validation");

    node.xsched_node_server_probe.reset();
    node.xsched_server_address.clear();
    ok &= Expect(!drex::agent::BuildSchedulingBackend(node).ok(),
                 "production bRPC probe should reject an empty xserver address");

    node.xsched_server_address = "10.0.0.20:50000";
    ok &= Expect(!drex::agent::BuildSchedulingBackend(node).ok(),
                 "production bRPC probe should reject a remote xserver address");

    auto recovering_probe =
        std::make_shared<MutableNodeServerProbe>("not ready");
    node.xsched_node_server_probe = recovering_probe;
    auto cold_start = drex::agent::BuildSchedulingBackend(node);
    ok &= Expect(cold_start.ok() && cold_start.backend != nullptr &&
                     !cold_start.backend->RefreshReadiness().empty(),
                 "production composition should remain available but drain when xserver is offline");
    recovering_probe->SetError({});
    ok &= Expect(cold_start.backend != nullptr &&
                     cold_start.backend->RefreshReadiness().empty(),
                 "cold-start backend should recover without reconstructing the Agent");

    node.xsched_node_server_probe = std::make_shared<StaticNodeServerProbe>();
    node.xsched_up_timeslice_us = 99;
    ok &= Expect(!drex::agent::BuildSchedulingBackend(node).ok(),
                 "production composition should reject an invalid UP timeslice");
    node.xsched_up_timeslice_us = 5'000;
    node.xsched_probe_timeout_ms = 0;
    ok &= Expect(!drex::agent::BuildSchedulingBackend(node).ok(),
                 "production composition should reject a zero probe timeout");
    node.xsched_probe_timeout_ms = 30'001;
    ok &= Expect(!drex::agent::BuildSchedulingBackend(node).ok(),
                 "production composition should bound the probe timeout");

    SchedulingBackendConfiguration unknown;
    unknown.backend = "unknown";
    ok &= Expect(!drex::agent::BuildSchedulingBackend(unknown).ok(),
                 "production composition should reject an unknown backend");
    SchedulingBackendConfiguration legacy;
    legacy.backend = "xsched-cuda";
    ok &= Expect(!drex::agent::BuildSchedulingBackend(legacy).ok(),
                 "the ambiguous legacy backend name should be rejected");
    return ok;
}

bool TestProductionBrpcProbe() {
    TemporaryXschedInstall install;
    PolicyService service;
    HintService hint_service;
    brpc::Server server;
    bool ok = Expect(server.AddService(&service,
                                       brpc::SERVER_DOESNT_OWN_SERVICE,
                                       "/policy => ListNodes,"
                                       "/xqueues => ListTasks") == 0,
                     "test XSched policy service should register");
    ok &= Expect(server.AddService(&hint_service,
                                   brpc::SERVER_DOESNT_OWN_SERVICE,
                                   "/hint => GetStatus") == 0,
                 "test XSched hint service should register");
    brpc::ServerOptions server_options;
    ok &= Expect(server.Start("127.0.0.1", brpc::PortRange(64'001, 65'000),
                              &server_options) == 0,
                 "test XSched policy service should listen on loopback");
    if (!ok) {
        server.Stop(0);
        server.Join();
        return false;
    }

    SchedulingBackendConfiguration configuration;
    configuration.backend = "xsched-cuda-up";
    configuration.xsched_library_directory = install.directory();
    configuration.xsched_server_address =
        "127.0.0.1:" + std::to_string(server.listen_address().port);
    configuration.xsched_probe_timeout_ms = 1'000;

    auto ready = drex::agent::BuildSchedulingBackend(configuration);
    ok &= Expect(ready.ok() && ready.backend != nullptr &&
                     ready.backend->RefreshReadiness().empty(),
                 "production bRPC probe should accept a valid XSched policy response");

    constexpr std::uint64_t kLargeXQueueHandle =
        0xfedcba9876543210ULL;
    service.SetXQueuesResponse(
        200, "{\"xqueues\":[{\"handle\":" +
                 std::to_string(kLargeXQueueHandle) + ",\"pid\":" +
                 std::to_string(getpid()) + "}],\"processes\":[]}");
    SchedulingRuntimeWorkload workload;
    workload.task_id = "production-task";
    workload.allocation_id = "production-allocation";
    workload.process_id = getpid();
    workload.compute_resources.push_back(
        AssignedComputeResource{"gpu:GPU-a", ComputeKind::kGpu, 80});
    ready.backend->TrackRuntimeWorkload(workload);
    ok &= Expect(
        ready.backend
            ->UpdateRuntimeShare({"production-task", "production-allocation",
                                  1, "gpu:GPU-a", 55})
            .ok(),
        "production bRPC probe should query XQueues and post an UP hint");
    const auto hint_requests = hint_service.requests();
    ok &= Expect(
        hint_requests.size() == 1 && hint_service.received_json_post() &&
            hint_requests.front().find(
                "\"handle\":" + std::to_string(kLargeXQueueHandle)) !=
                std::string::npos,
        "production bRPC probe should preserve a 64-bit XQueue handle in its JSON hint");
    ready.backend->ForgetRuntimeWorkload("production-allocation");

    service.SetResponse(503, "{\"error\":\"not ready\"}");
    ok &= Expect(ready.backend != nullptr &&
                     !ready.backend->RefreshReadiness().empty() &&
                     !ready.backend->ReadinessError().empty(),
                 "a running backend should observe an XSched outage");

    service.SetResponse(200, "{\"policy\":4}");
    ok &= Expect(ready.backend != nullptr &&
                     ready.backend->RefreshReadiness().empty() &&
                     ready.backend->ReadinessError().empty(),
                 "a running backend should recover when XSched is ready again");

    service.SetResponse(200, "{\"policy\":1}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject HPF for an UP backend");

    service.SetResponse(200, "{\"policy\":5}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject PUP for an UP backend");

    service.SetResponse(200, "{\"policy\":11}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject every non-UP policy");

    service.SetResponse(200, "{\"policy\":12}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject an unsupported XSched policy");

    service.SetResponse(200, "{\"policy\":\"invalid\"}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject a nonnumeric policy");

    service.SetResponse(200, "{\"policy\":1.5}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject a fractional policy");

    service.SetResponse(200, "{\"policy\":1garbage}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject malformed JSON");

    service.SetResponse(503, "{\"error\":\"not ready\"}");
    ok &= Expect(!BuildAndProbeReady(configuration),
                 "production bRPC probe should reject a non-success HTTP status");

    server.Stop(0);
    server.Join();
    return ok;
}

bool WaitForHealth(SchedulingBackendHealthMonitor *monitor, bool ready,
                   std::uint64_t after_generation) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto snapshot = monitor->Snapshot();
        if (snapshot.generation > after_generation &&
            snapshot.ready == ready) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

bool TestBackendHealthMonitorCachesReadiness() {
    MutableHealthBackend backend;
    SchedulingBackendHealthMonitorOptions options;
    options.check_interval = std::chrono::milliseconds(10);
    SchedulingBackendHealthMonitor monitor(backend, options);
    bool ok = Expect(monitor.Start(), "backend health monitor should start");
    const auto initial = monitor.Snapshot();
    ok &= Expect(initial.ready && initial.generation != 0,
                 "backend health monitor should publish its first probe before returning");

    backend.SetError("scheduler unavailable");
    ok &= Expect(WaitForHealth(&monitor, false, initial.generation),
                 "background health check should publish an outage");
    const auto unavailable = monitor.Snapshot();
    ok &= Expect(unavailable.error == "scheduler unavailable",
                 "cached health should retain the backend diagnostic");

    backend.SetError({});
    ok &= Expect(WaitForHealth(&monitor, true, unavailable.generation),
                 "background health check should publish recovery");
    monitor.Stop();
    return ok;
}

bool TestBackendHealthMonitorStopsDuringInitialProbe() {
    BlockingHealthBackend backend;
    SchedulingBackendHealthMonitor monitor(backend);
    bool start_result = true;
    std::thread starter([&]() { start_result = monitor.Start(); });
    if (!Expect(backend.WaitForProbe(),
                "health monitor should begin its initial readiness probe")) {
        backend.ReleaseProbe();
        starter.join();
        return false;
    }

    std::thread releaser([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        backend.ReleaseProbe();
    });
    monitor.Stop();
    starter.join();
    releaser.join();

    bool ok = Expect(!start_result &&
                         monitor.Snapshot().generation == 0,
                     "a concurrent stop should cancel monitor startup without publishing stale readiness");
    ok &= Expect(monitor.Start(),
                 "health monitor should restart after a canceled startup");
    monitor.Stop();
    return ok;
}

} // namespace

int main() {
    const bool ok = TestValidatedTransparentCudaLaunchPreparation() &&
                    TestRuntimeXQueueShareReconciliation() &&
                    TestRuntimeTrackingDoesNotWaitForXschedIo() &&
                    TestAllocationValidationRejectsWrongOrExpiredLease() &&
                    TestBackendFailsClosedWithoutXschedRuntime() &&
                    TestProductionBackendComposition() &&
                    TestProductionBrpcProbe() &&
                    TestBackendHealthMonitorCachesReadiness() &&
                    TestBackendHealthMonitorStopsDuringInitialProbe();
    if (ok) {
        std::cout << "xsched_cuda_backend_test: PASS\n";
        return 0;
    }
    return 1;
}
