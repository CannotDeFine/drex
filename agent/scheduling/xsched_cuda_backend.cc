#include "agent/scheduling/xsched_cuda_backend.h"

#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace drex::agent {
namespace {

std::string ValidateRequest(const ValidatedSchedulingRequest &request, std::uint32_t *utilization_percent) {
    if (request.compute_resources().empty()) {
        return "XSched CUDA backend requires at least one assigned compute resource";
    }
    std::optional<std::uint32_t> common_utilization;
    for (const auto &resource : request.compute_resources()) {
        if (resource.kind != resource::ComputeKind::kGpu) {
            return "XSched CUDA backend accepts only GPU compute resources";
        }
        if (common_utilization.has_value() && *common_utilization != resource.utilization_percent) {
            return "XSched CUDA backend requires one utilization value for all assigned GPUs";
        }
        common_utilization = resource.utilization_percent;
    }
    *utilization_percent = *common_utilization;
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
        if (std::filesystem::exists(alias, error) && !error && std::filesystem::equivalent(alias, shim, error) &&
            !error) {
            return {};
        }
    }
    return "XSched CUDA interception alias libcuda.so or libcuda.so.1 is missing";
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

SchedulingPreparationResult XschedCudaBackend::Prepare(const ValidatedSchedulingRequest &request) const {
    std::uint32_t utilization = 0;
    const std::string request_error = ValidateRequest(request, &utilization);
    if (!request_error.empty()) {
        return SchedulingPreparationResult::Failure(request_error);
    }
    const std::string option_error = ValidateOptions(options_);
    if (!option_error.empty()) {
        return SchedulingPreparationResult::Failure(option_error);
    }
    const std::string installation_error = ValidateCudaInstallation(options_.library_directory);
    if (!installation_error.empty()) {
        return SchedulingPreparationResult::Failure(installation_error);
    }
    if (options_.scheduler_mode == XschedSchedulerMode::kNodeServer) {
        if (options_.node_server_probe == nullptr) {
            return SchedulingPreparationResult::Failure(
                "node-server mode requires an XSched xserver readiness probe");
        }
        const std::string readiness_error = options_.node_server_probe->ReadinessError();
        if (!readiness_error.empty()) {
            return SchedulingPreparationResult::Failure("XSched xserver is unavailable: " + readiness_error);
        }
    }

    SchedulingLaunchConfig launch;
    launch.environment.emplace("XSCHED_SCHEDULER",
                               options_.scheduler_mode == XschedSchedulerMode::kNodeServer ? "GLB" : "LCL");
    launch.environment.emplace("XSCHED_AUTO_XQUEUE", "ON");
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_LEVEL", std::to_string(options_.preemption_level));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_THRESHOLD", std::to_string(options_.command_threshold));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_BATCH_SIZE", std::to_string(options_.command_batch_size));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_PRIORITY", std::to_string(options_.default_priority));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_UTILIZATION", std::to_string(utilization));
    launch.prepend_library_paths.push_back(options_.library_directory.lexically_normal());
    return SchedulingPreparationResult::Success(std::move(launch));
}

} // namespace drex::agent
