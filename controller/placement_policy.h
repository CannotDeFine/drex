#pragma once

#include "controller/resource_controller.h"

#include <memory>

namespace drex::controller {

struct PlacementCandidate {
    NodeSnapshot node;
    Allocation proposed_allocation;
};

enum class PlacementDecision {
    kKeepCurrent,
    kKeepCurrentAndStop,
    kSelectCandidate,
    kSelectCandidateAndStop,
};

class PlacementPolicy {
  public:
    virtual ~PlacementPolicy() = default;

    // The candidate has passed all hard resource requirements. The current
    // selection is null for the first feasible candidate. Implementations may
    // stop scanning once no later candidate can improve the decision.
    [[nodiscard]] virtual PlacementDecision Consider(
        const TaskSpec &task, const PlacementCandidate &candidate,
        const PlacementCandidate *current) const = 0;
};

class FirstFitPlacementPolicy final : public PlacementPolicy {
  public:
    [[nodiscard]] PlacementDecision Consider(
        const TaskSpec &task, const PlacementCandidate &candidate,
        const PlacementCandidate *current) const override;
};

[[nodiscard]] std::shared_ptr<const PlacementPolicy>
MakeFirstFitPlacementPolicy();

} // namespace drex::controller
