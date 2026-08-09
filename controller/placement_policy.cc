#include "controller/placement_policy.h"

#include <memory>

namespace drex::controller {

std::optional<std::size_t> FirstFitPlacementPolicy::Select(
    const TaskSpec &task,
    const std::vector<PlacementCandidate> &candidates) const {
    (void)task;
    if (candidates.empty()) {
        return std::nullopt;
    }
    return 0;
}

std::shared_ptr<const PlacementPolicy> MakeFirstFitPlacementPolicy() {
    return std::make_shared<FirstFitPlacementPolicy>();
}

} // namespace drex::controller
