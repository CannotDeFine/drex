#include "agent/scheduling/scheduling_backend.h"

#include <utility>

namespace drex::agent {

const std::string &ValidatedSchedulingRequest::task_id() const { return task_id_; }

const std::string &ValidatedSchedulingRequest::allocation_id() const { return allocation_id_; }

std::uint64_t ValidatedSchedulingRequest::lease_generation() const { return lease_generation_; }

const std::vector<AssignedComputeResource> &ValidatedSchedulingRequest::compute_resources() const {
    return compute_resources_;
}

bool SchedulingPreparationResult::ok() const { return error.empty() && launch_config.has_value(); }

SchedulingPreparationResult SchedulingPreparationResult::Success(SchedulingLaunchConfig launch_config) {
    SchedulingPreparationResult result;
    result.launch_config = std::move(launch_config);
    return result;
}

SchedulingPreparationResult SchedulingPreparationResult::Failure(std::string error) {
    SchedulingPreparationResult result;
    result.error = std::move(error);
    return result;
}

} // namespace drex::agent
