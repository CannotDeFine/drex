#include "agent/scheduling/xsched_cuda_backend.h"

#include <algorithm>
#include <filesystem>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <sys/types.h>
#include <unistd.h>

namespace drex::agent {
namespace {

constexpr std::int64_t kMinimumUpTimesliceMicroseconds = 100;
constexpr std::int64_t kMaximumUpTimesliceMicroseconds = 100'000;

bool BelongsToWorkloadProcessGroup(std::int64_t process_id,
                                   std::int64_t root_process_id) {
    if (process_id <= 0 || root_process_id <= 0 ||
        process_id > std::numeric_limits<pid_t>::max() ||
        root_process_id > std::numeric_limits<pid_t>::max()) {
        return false;
    }
    if (process_id == root_process_id) {
        return true;
    }
    return getpgid(static_cast<pid_t>(process_id)) ==
           static_cast<pid_t>(root_process_id);
}

std::string ValidateRequest(const ValidatedSchedulingRequest &request,
                            std::uint32_t *share_weight,
                            std::string *visible_devices) {
    if (request.compute_resources().empty()) {
        return "XSched CUDA UP backend requires at least one assigned compute resource";
    }
    std::optional<std::uint32_t> common_share;
    std::size_t gpu_count = 0;
    constexpr std::string_view kGpuResourcePrefix = "gpu:";
    for (const auto &resource : request.compute_resources()) {
        if (resource.kind == resource::ComputeKind::kCpu) {
            continue;
        }
        if (resource.kind != resource::ComputeKind::kGpu) {
            return "XSched CUDA UP backend accepts only CPU and GPU compute resources";
        }
        if (common_share.has_value() &&
            *common_share != resource.utilization_percent) {
            return "XSched CUDA UP backend requires one scheduling-share weight for all assigned GPUs";
        }
        if (resource.resource_id.size() <= kGpuResourcePrefix.size() ||
            resource.resource_id.compare(0, kGpuResourcePrefix.size(),
                                         kGpuResourcePrefix) != 0) {
            return "XSched CUDA UP backend requires gpu:<UUID> resource IDs";
        }
        if (!visible_devices->empty()) {
            visible_devices->push_back(',');
        }
        visible_devices->append(resource.resource_id,
                                kGpuResourcePrefix.size(),
                                std::string::npos);
        common_share = resource.utilization_percent;
        ++gpu_count;
    }
    if (!common_share.has_value()) {
        return "XSched CUDA UP backend requires one assigned GPU compute resource";
    }
    if (gpu_count != 1) {
        return "XSched CUDA UP backend currently requires exactly one assigned GPU because UP is node-global";
    }
    *share_weight = *common_share;
    return {};
}

std::string ValidateCudaInstallation(const std::filesystem::path &library_directory) {
    std::error_code error;
    if (!std::filesystem::is_directory(library_directory, error) || error) {
        return "XSched library directory does not exist or is not a directory";
    }
    const std::filesystem::path shim = library_directory / "libshimcuda.so";
    if (!std::filesystem::is_regular_file(shim, error) || error) {
        return "XSched CUDA shim libshimcuda.so is missing";
    }

    const std::filesystem::path aliases[] = {
        library_directory / "libcuda.so",
        library_directory / "libcuda.so.1",
    };
    for (const auto &alias : aliases) {
        error.clear();
        if (!std::filesystem::exists(alias, error) || error ||
            !std::filesystem::equivalent(alias, shim, error) || error) {
            return "XSched CUDA interception aliases libcuda.so and "
                   "libcuda.so.1 must both resolve to libshimcuda.so";
        }
    }
    return {};
}

std::string ValidateOptions(const XschedCudaUpBackendOptions &options) {
    if (options.library_directory.empty() || !options.library_directory.is_absolute()) {
        return "XSched CUDA UP library directory must be an absolute path";
    }
    if (options.preemption_level < 1 || options.preemption_level > 3) {
        return "XSched preemption level must be between 1 and 3";
    }
    if (options.command_threshold <= 0 || options.command_batch_size <= 0 ||
        options.command_batch_size > options.command_threshold) {
        return "XSched command batch size must be positive and no larger than the threshold";
    }
    if (options.timeslice_us < kMinimumUpTimesliceMicroseconds ||
        options.timeslice_us > kMaximumUpTimesliceMicroseconds) {
        return "XSched UP timeslice must be between 100 and 100000 microseconds";
    }
    return {};
}

} // namespace

XschedXQueueQueryResult XschedNodeServerProbe::QueryXQueues() const {
    return {{}, "XSched node-server queue queries are unavailable"};
}

std::string XschedNodeServerProbe::SetXQueueUtilization(
    const XschedXQueueUtilizationHint &hint) const {
    (void)hint;
    return "XSched node-server runtime hints are unavailable";
}

XschedCudaUpBackend::XschedCudaUpBackend(XschedCudaUpBackendOptions options)
    : options_(std::move(options)) {}

std::string_view XschedCudaUpBackend::Name() const { return "xsched-cuda-up"; }

SchedulingBackendCapabilities XschedCudaUpBackend::Capabilities() const {
    SchedulingBackendCapabilities capabilities;
    capabilities.backend = "xsched-cuda-up";
    capabilities.policy = "up";
    capabilities.domain = "node";
    capabilities.granularity =
        SchedulingControlGranularity::kCommandQueue;
    capabilities.weighted_sharing = true;
    capabilities.work_conserving = true;
    capabilities.preemptive = true;
    capabilities.maximum_accelerators_per_node = 1;
    return capabilities;
}

std::string XschedCudaUpBackend::ConfigurationError() const {
    std::string option_error = ValidateOptions(options_);
    if (!option_error.empty()) {
        return option_error;
    }
    std::string installation_error =
        ValidateCudaInstallation(options_.library_directory);
    if (!installation_error.empty()) {
        return installation_error;
    }
    if (options_.node_server_probe == nullptr) {
        return "XSched CUDA UP backend requires an xserver readiness probe";
    }
    return {};
}

std::string XschedCudaUpBackend::ProbeReadiness() {
    std::string configuration_error = ConfigurationError();
    if (!configuration_error.empty()) {
        return configuration_error;
    }
    const std::string readiness_error =
        options_.node_server_probe->ReadinessError();
    if (!readiness_error.empty()) {
        return "XSched xserver is unavailable: " + readiness_error;
    }
    return ReconcileRuntimeWorkloads();
}

SchedulingPreparationResult XschedCudaUpBackend::Prepare(
    const ValidatedSchedulingRequest &request) const {
    std::uint32_t share_weight = 0;
    std::string visible_devices;
    const std::string request_error =
        ValidateRequest(request, &share_weight, &visible_devices);
    if (!request_error.empty()) {
        return SchedulingPreparationResult::Failure(request_error);
    }
    const std::string readiness_error = ReadinessError();
    if (!readiness_error.empty()) {
        return SchedulingPreparationResult::Unavailable(readiness_error);
    }

    SchedulingLaunchConfig launch;
    launch.environment.emplace("XSCHED_SCHEDULER", "GLB");
    launch.environment.emplace("XSCHED_AUTO_XQUEUE", "ON");
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_LEVEL", std::to_string(options_.preemption_level));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_THRESHOLD", std::to_string(options_.command_threshold));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_BATCH_SIZE", std::to_string(options_.command_batch_size));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_UTILIZATION",
                               std::to_string(share_weight));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_TIMESLICE",
                               std::to_string(options_.timeslice_us));
    launch.environment.emplace("CUDA_VISIBLE_DEVICES",
                               std::move(visible_devices));
    launch.prepend_library_paths.push_back(options_.library_directory.lexically_normal());
    return SchedulingPreparationResult::Success(std::move(launch));
}

void XschedCudaUpBackend::TrackRuntimeWorkload(
    const SchedulingRuntimeWorkload &workload) const {
    const auto gpu = std::find_if(
        workload.compute_resources.begin(),
        workload.compute_resources.end(), [](const auto &resource) {
            return resource.kind == resource::ComputeKind::kGpu;
        });
    if (gpu == workload.compute_resources.end() ||
        workload.allocation_id.empty() || workload.task_id.empty() ||
        workload.process_id <= 0) {
        return;
    }

    RuntimeWorkloadState state;
    state.task_id = workload.task_id;
    state.process_id = workload.process_id;
    state.resource_id = gpu->resource_id;
    state.utilization_percent = gpu->utilization_percent;
    std::lock_guard<std::mutex> lock(runtime_mutex_);
    runtime_workloads_.insert_or_assign(workload.allocation_id,
                                        std::move(state));
}

void XschedCudaUpBackend::ForgetRuntimeWorkload(
    std::string_view allocation_id) const {
    std::lock_guard<std::mutex> lock(runtime_mutex_);
    runtime_workloads_.erase(std::string(allocation_id));
}

SchedulingRuntimeUpdateResult XschedCudaUpBackend::UpdateRuntimeShare(
    const SchedulingRuntimeUpdate &update) const {
    if (update.task_id.empty() || update.allocation_id.empty() ||
        update.resource_id.empty() || update.revision == 0 ||
        update.utilization_percent == 0 ||
        update.utilization_percent > 100) {
        return SchedulingRuntimeUpdateResult::Rejected(
            "runtime scheduling-share update is invalid");
    }
    const std::string readiness_error = ReadinessError();
    if (!readiness_error.empty()) {
        return SchedulingRuntimeUpdateResult::Unavailable(readiness_error);
    }

    {
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        const auto workload = runtime_workloads_.find(update.allocation_id);
        if (workload == runtime_workloads_.end()) {
            return SchedulingRuntimeUpdateResult::Rejected(
                "runtime workload is not tracked by the XSched CUDA UP backend");
        }
        if (workload->second.task_id != update.task_id ||
            workload->second.resource_id != update.resource_id) {
            return SchedulingRuntimeUpdateResult::Rejected(
                "runtime scheduling-share update does not match the tracked workload");
        }
        if (update.revision < workload->second.revision ||
            (update.revision == workload->second.revision &&
             update.utilization_percent !=
                 workload->second.utilization_percent)) {
            return SchedulingRuntimeUpdateResult::Rejected(
                "runtime scheduling-share revision is stale or conflicting");
        }
        workload->second.revision = update.revision;
        workload->second.utilization_percent =
            update.utilization_percent;
    }

    const std::string reconciliation_error = ReconcileRuntimeWorkloads();
    if (!reconciliation_error.empty()) {
        return SchedulingRuntimeUpdateResult::Unavailable(
            reconciliation_error);
    }
    return SchedulingRuntimeUpdateResult::Applied();
}

std::string XschedCudaUpBackend::ReconcileRuntimeWorkloads() const {
    std::lock_guard<std::mutex> reconciliation_lock(
        reconciliation_mutex_);
    {
        std::lock_guard<std::mutex> runtime_lock(runtime_mutex_);
        if (runtime_workloads_.empty()) {
            return {};
        }
    }

    const XschedXQueueQueryResult query =
        options_.node_server_probe->QueryXQueues();
    if (!query.ok()) {
        return "failed to query XSched XQueues: " + query.error;
    }

    std::map<std::string, RuntimeWorkloadState> workloads;
    {
        std::lock_guard<std::mutex> runtime_lock(runtime_mutex_);
        workloads = runtime_workloads_;
    }
    for (const auto &[allocation_id, workload] : workloads) {
        std::set<std::uint64_t> observed_handles;
        for (const XschedXQueueIdentity &queue : query.queues) {
            if (!BelongsToWorkloadProcessGroup(queue.process_id,
                                               workload.process_id)) {
                continue;
            }
            observed_handles.insert(queue.handle);
            std::uint32_t desired_utilization = 0;
            {
                std::lock_guard<std::mutex> runtime_lock(runtime_mutex_);
                const auto current =
                    runtime_workloads_.find(allocation_id);
                if (current == runtime_workloads_.end() ||
                    current->second.task_id != workload.task_id ||
                    current->second.process_id != workload.process_id ||
                    current->second.resource_id != workload.resource_id) {
                    break;
                }
                const auto applied =
                    current->second.applied_revisions.find(queue.handle);
                if (applied !=
                        current->second.applied_revisions.end() &&
                    applied->second == current->second.revision) {
                    continue;
                }
                desired_utilization =
                    current->second.utilization_percent;
            }
            const std::string error =
                options_.node_server_probe->SetXQueueUtilization(
                    {queue.handle, desired_utilization});
            if (!error.empty()) {
                return "failed to update XSched XQueue " +
                       std::to_string(queue.handle) + ": " + error;
            }
            std::lock_guard<std::mutex> runtime_lock(runtime_mutex_);
            const auto current = runtime_workloads_.find(allocation_id);
            if (current != runtime_workloads_.end() &&
                current->second.task_id == workload.task_id &&
                current->second.process_id == workload.process_id &&
                current->second.resource_id == workload.resource_id &&
                current->second.utilization_percent ==
                    desired_utilization) {
                current->second.applied_revisions.insert_or_assign(
                    queue.handle, current->second.revision);
            }
        }
        std::lock_guard<std::mutex> runtime_lock(runtime_mutex_);
        const auto current = runtime_workloads_.find(allocation_id);
        if (current == runtime_workloads_.end() ||
            current->second.task_id != workload.task_id ||
            current->second.process_id != workload.process_id ||
            current->second.resource_id != workload.resource_id) {
            continue;
        }
        for (auto applied = current->second.applied_revisions.begin();
             applied != current->second.applied_revisions.end();) {
            if (observed_handles.find(applied->first) ==
                observed_handles.end()) {
                applied = current->second.applied_revisions.erase(applied);
            } else {
                ++applied;
            }
        }
    }
    return {};
}

} // namespace drex::agent
