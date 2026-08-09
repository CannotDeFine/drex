#include "agent/scheduling/xsched_cuda_backend.h"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace drex::agent {
namespace {

std::string ValidateRequest(const ValidatedSchedulingRequest &request,
                            std::uint32_t *utilization_percent,
                            std::string *visible_devices) {
    if (request.compute_resources().empty()) {
        return "XSched CUDA backend requires at least one assigned compute resource";
    }
    std::optional<std::uint32_t> common_utilization;
    constexpr std::string_view kGpuResourcePrefix = "gpu:";
    for (const auto &resource : request.compute_resources()) {
        if (resource.kind == resource::ComputeKind::kCpu) {
            continue;
        }
        if (resource.kind != resource::ComputeKind::kGpu) {
            return "XSched CUDA backend accepts only CPU and GPU compute resources";
        }
        if (common_utilization.has_value() && *common_utilization != resource.utilization_percent) {
            return "XSched CUDA backend requires one utilization value for all assigned GPUs";
        }
        if (resource.resource_id.size() <= kGpuResourcePrefix.size() ||
            resource.resource_id.compare(0, kGpuResourcePrefix.size(),
                                         kGpuResourcePrefix) != 0) {
            return "XSched CUDA backend requires gpu:<UUID> resource IDs";
        }
        if (!visible_devices->empty()) {
            visible_devices->push_back(',');
        }
        visible_devices->append(resource.resource_id,
                                kGpuResourcePrefix.size(),
                                std::string::npos);
        common_utilization = resource.utilization_percent;
    }
    if (!common_utilization.has_value()) {
        return "XSched CUDA backend requires at least one assigned GPU compute resource";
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
        if (!std::filesystem::exists(alias, error) || error ||
            !std::filesystem::equivalent(alias, shim, error) || error) {
            return "XSched CUDA interception aliases libcuda.so and "
                   "libcuda.so.1 must both resolve to libshimcuda.so";
        }
    }
    return {};
}

std::string ValidateOptions(const XschedCudaBackendOptions &options) {
    if (options.library_directory.empty() || !options.library_directory.is_absolute()) {
        return "XSched library directory must be an absolute path";
    }
    if (options.default_priority < -256 || options.default_priority > 255) {
        return "default XSched priority must be between -256 and 255";
    }
    if (options.preemption_level < 1 || options.preemption_level > 3) {
        return "XSched preemption level must be between 1 and 3";
    }
    if (options.command_threshold <= 0 || options.command_batch_size <= 0 ||
        options.command_batch_size > options.command_threshold) {
        return "XSched command batch size must be positive and no larger than the threshold";
    }
    return {};
}

} // namespace

XschedCudaBackend::XschedCudaBackend(XschedCudaBackendOptions options) : options_(std::move(options)) {}

std::string_view XschedCudaBackend::Name() const { return "xsched-cuda"; }

std::string XschedCudaBackend::ConfigurationError() const {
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
        return "XSched CUDA backend requires an xserver readiness probe";
    }
    return {};
}

std::string XschedCudaBackend::ProbeReadiness() {
    std::string configuration_error = ConfigurationError();
    if (!configuration_error.empty()) {
        return configuration_error;
    }
    const std::string readiness_error =
        options_.node_server_probe->ReadinessError();
    if (!readiness_error.empty()) {
        return "XSched xserver is unavailable: " + readiness_error;
    }
    return {};
}

SchedulingPreparationResult XschedCudaBackend::Prepare(const ValidatedSchedulingRequest &request) const {
    std::uint32_t utilization = 0;
    std::string visible_devices;
    const std::string request_error =
        ValidateRequest(request, &utilization, &visible_devices);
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
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_PRIORITY", std::to_string(options_.default_priority));
    launch.environment.emplace("XSCHED_AUTO_XQUEUE_UTILIZATION", std::to_string(utilization));
    launch.environment.emplace("CUDA_VISIBLE_DEVICES",
                               std::move(visible_devices));
    launch.prepend_library_paths.push_back(options_.library_directory.lexically_normal());
    return SchedulingPreparationResult::Success(std::move(launch));
}

} // namespace drex::agent
