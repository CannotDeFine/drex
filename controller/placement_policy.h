#pragma once

#include "controller/resource_controller.h"

#include <cstdint>
#include <memory>

namespace drex::controller {

struct PlacementCandidate {
    NodeSnapshot node;
    Allocation proposed_allocation;
};

enum class PlacementDecision : std::uint8_t {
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
    // Calls run outside the Controller state lock and may be concurrent;
    // implementations must be immutable or synchronize their own state.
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

// Preserve deterministic process placement; spread compute sessions across
// compatible devices using the Controller's current reservations.
[[nodiscard]] std::shared_ptr<const PlacementPolicy> MakeDefaultPlacementPolicy();

} // namespace drex::controller
