#include "agent/scheduling/scheduling_backend.h"

#include <utility>

namespace drex::agent {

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
