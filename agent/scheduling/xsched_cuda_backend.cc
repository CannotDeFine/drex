#include "agent/scheduling/xsched_cuda_backend.h"

#include <string>
#include <utility>

namespace drex::agent {
namespace {

std::string ValidateRequest(const NodeSchedulingRequest &request) {
    if (request.task_id.empty() || request.allocation_id.empty() || request.lease_generation == 0) {
        return "task_id, allocation_id, and lease_generation are required";
    }
    if (request.compute_resources.empty()) {
        return "XSched CUDA backend requires at least one assigned compute resource";
    }
    for (const auto &resource : request.compute_resources) {
        if (resource.resource_id.empty()) {
            return "assigned compute resource ID must not be empty";
        }
        if (resource.kind != resource::ComputeKind::kGpu) {
            return "XSched CUDA backend accepts only GPU compute resources";
        }
    }
    if (request.priority.has_value() && (*request.priority < -255 || *request.priority > 255)) {
        return "XSched priority must be between -255 and 255";
    }
    if (request.utilization_percent.has_value() &&
        (*request.utilization_percent == 0 || *request.utilization_percent > 100)) {
        return "XSched utilization must be between 1 and 100 percent";
    }
    return {};
}

std::string ValidateOptions(const XschedCudaBackendOptions &options) {
    if (options.library_directory.empty() || !options.library_directory.is_absolute()) {
        return "XSched library directory must be an absolute path";
    }
    switch (options.scheduler_mode) {
    case XschedSchedulerMode::kProcessLocal:
    case XschedSchedulerMode::kNodeServer:
        break;
    default:
        return "XSched scheduler mode is invalid";
    }
    if (options.default_priority < -255 || options.default_priority > 255) {
        return "default XSched priority must be between -255 and 255";
    }
    if (options.default_utilization_percent == 0 || options.default_utilization_percent > 100) {
        return "default XSched utilization must be between 1 and 100 percent";
    }
    if (options.preemption_level < 1 || options.preemption_level > 3) {
        return "XSched preemption level must be between 1 and 3";
    }
    if (options.command_threshold == 0 || options.command_batch_size == 0 ||
        options.command_batch_size > options.command_threshold) {
        return "XSched command batch size must be positive and no larger than the threshold";
    }
    return {};
}

} // namespace

XschedCudaBackend::XschedCudaBackend(XschedCudaBackendOptions options) : options_(std::move(options)) {}

std::string_view XschedCudaBackend::Name() const { return "xsched-cuda"; }

SchedulingPreparationResult XschedCudaBackend::Prepare(const NodeSchedulingRequest &request) const {
    const std::string request_error = ValidateRequest(request);
    if (!request_error.empty()) {
        return SchedulingPreparationResult::Failure(request_error);
    }
    const std::string option_error = ValidateOptions(options_);
    if (!option_error.empty()) {
        return SchedulingPreparationResult::Failure(option_error);
    }

    const std::int32_t priority = request.priority.value_or(options_.default_priority);
    const std::uint32_t utilization =
        request.utilization_percent.value_or(options_.default_utilization_percent);

    SchedulingLaunchConfig launch;
    launch.environment.emplace("XSCHED_SCHEDULER",
                               options_.scheduler_mode == XschedSchedulerMode::kNodeServer ? "GLB" : "LCL");
    launch.environment.emplace("XSCHED_AUTO_XQUEUE", "ON");
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_LEVEL", std::to_string(options_.preemption_level));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_THRESHOLD", std::to_string(options_.command_threshold));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_BATCH_SIZE", std::to_string(options_.command_batch_size));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_PRIORITY", std::to_string(priority));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_UTILIZATION", std::to_string(utilization));
    launch.prepend_library_paths.push_back(options_.library_directory.lexically_normal());
    return SchedulingPreparationResult::Success(std::move(launch));
}

} // namespace drex::agent
