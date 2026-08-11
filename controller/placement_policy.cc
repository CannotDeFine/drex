#include "controller/placement_policy.h"

#include <memory>

namespace drex::controller {

PlacementDecision FirstFitPlacementPolicy::Consider(
    const TaskSpec &task, const PlacementCandidate &candidate,
    const PlacementCandidate *current) const {
    (void)task;
    (void)candidate;
    return current == nullptr ? PlacementDecision::kSelectCandidateAndStop
                              : PlacementDecision::kKeepCurrent;
}

std::shared_ptr<const PlacementPolicy> MakeFirstFitPlacementPolicy() {
    return std::make_shared<FirstFitPlacementPolicy>();
}

} // namespace drex::controller
