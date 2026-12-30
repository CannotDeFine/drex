#include "agent/scheduling/scheduling_backend.h"

#include <exception>
#include <stdexcept>
#include <utility>

namespace drex::agent {

const std::string &ValidatedSchedulingRequest::task_id() const { return task_id_; }

const std::string &ValidatedSchedulingRequest::allocation_id() const { return allocation_id_; }

std::uint64_t ValidatedSchedulingRequest::lease_generation() const { return lease_generation_; }

const std::vector<AssignedComputeResource> &ValidatedSchedulingRequest::compute_resources() const {
    return compute_resources_;
}

bool SchedulingPreparationResult::ok() const {
    return disposition_ == SchedulingPreparationDisposition::kPrepared &&
           error_.empty() && launch_config_.has_value();
}

bool SchedulingPreparationResult::retryable() const {
    return disposition_ == SchedulingPreparationDisposition::kUnavailable;
}

SchedulingPreparationDisposition
SchedulingPreparationResult::disposition() const {
    return disposition_;
}

const std::optional<SchedulingLaunchConfig> &
SchedulingPreparationResult::launch_config() const {
    return launch_config_;
}

const std::string &SchedulingPreparationResult::error() const {
    return error_;
}

SchedulingLaunchConfig SchedulingPreparationResult::TakeLaunchConfig() && {
    if (!launch_config_) {
        throw std::logic_error("no prepared scheduling configuration to consume");
    }
    auto config = std::move(*launch_config_);
    launch_config_.reset();
    return config;
}

SchedulingPreparationResult SchedulingPreparationResult::Success(SchedulingLaunchConfig launch_config) {
    SchedulingPreparationResult result;
    result.disposition_ = SchedulingPreparationDisposition::kPrepared;
    result.launch_config_ = std::move(launch_config);
    return result;
}

SchedulingPreparationResult SchedulingPreparationResult::Failure(std::string error) {
    SchedulingPreparationResult result;
    result.error_ = std::move(error);
    return result;
}

SchedulingPreparationResult SchedulingPreparationResult::Unavailable(
    std::string error) {
    SchedulingPreparationResult result;
    result.disposition_ = SchedulingPreparationDisposition::kUnavailable;
    result.error_ = std::move(error);
    return result;
}

bool SchedulingRuntimeUpdateResult::ok() const {
    return disposition == SchedulingRuntimeUpdateDisposition::kApplied &&
           error.empty();
}

bool SchedulingRuntimeUpdateResult::retryable() const {
    return disposition == SchedulingRuntimeUpdateDisposition::kUnavailable;
}

SchedulingRuntimeUpdateResult SchedulingRuntimeUpdateResult::Applied() {
    return {SchedulingRuntimeUpdateDisposition::kApplied, {}};
}

SchedulingRuntimeUpdateResult SchedulingRuntimeUpdateResult::Rejected(
    std::string error) {
    return {SchedulingRuntimeUpdateDisposition::kRejected, std::move(error)};
}

SchedulingRuntimeUpdateResult SchedulingRuntimeUpdateResult::Unavailable(
    std::string error) {
    return {SchedulingRuntimeUpdateDisposition::kUnavailable,
            std::move(error)};
}

void SchedulingBackend::TrackRuntimeWorkload(
    const SchedulingRuntimeWorkload &workload) const {
    (void)workload;
}

void SchedulingBackend::ForgetRuntimeWorkload(
    std::string_view allocation_id) const {
    (void)allocation_id;
}

SchedulingRuntimeUpdateResult SchedulingBackend::UpdateRuntimeShare(
    const SchedulingRuntimeUpdate &update) const {
    (void)update;
    return SchedulingRuntimeUpdateResult::Rejected(
        "scheduling backend does not support runtime share updates");
}

std::string SchedulingBackend::RefreshReadiness() {
    std::string error;
    try {
        error = ProbeReadiness();
    } catch (const std::exception &exception) {
        error = "scheduling backend readiness probe threw an exception: " +
                std::string(exception.what());
    } catch (...) {
        error = "scheduling backend readiness probe threw an unknown exception";
    }

    std::lock_guard<std::mutex> lock(readiness_mutex_);
    readiness_error_ = std::move(error);
    return readiness_error_;
}

std::string SchedulingBackend::ReadinessError() const {
    std::lock_guard<std::mutex> lock(readiness_mutex_);
    return readiness_error_;
}

} // namespace drex::agent
