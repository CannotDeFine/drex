#include "controller/placement_policy.h"

#include <memory>
#include <stdexcept>
#include <utility>

namespace drex::controller {
namespace {

using Pressure = std::pair<double, double>;

Pressure ReservedFraction(const PlacementCandidate &candidate) {
    const auto &id = candidate.proposed_allocation.compute_resources.at(0).resource_id;
    for (const auto &resource : candidate.node.compute_resources) {
        if (resource.descriptor.resource_id == id) {
            const auto &capacity = resource.descriptor.capacity;
            const double share = static_cast<double>(resource.used.utilization_percent) /
                                 capacity.utilization_percent;
            const double slots = capacity.compute_units == 0 ? 0.0 : static_cast<double>(resource.used.compute_units) / capacity.compute_units;
            return {share, slots};
        }
    }
    throw std::logic_error("placement candidate is missing its proposed compute device");
}

class DefaultPlacementPolicy final : public PlacementPolicy {
  public:
    PlacementDecision Consider(const TaskSpec &task, const PlacementCandidate &candidate,
                               const PlacementCandidate *current) const override {
        if (task.process.compute_session_digest.empty()) {
            return FirstFitPlacementPolicy{}.Consider(task, candidate, current);
        }
        // Hard matching and capacity checks have already run. Prefer idle
        // devices and preserve node-ID scan order on an exact tie.
        const auto load = ReservedFraction(candidate);
        const auto minimum = task.compute_resources.at(0).minimum_tier;
        const auto tier = candidate.proposed_allocation.compute_resources.at(0).tier;
        if (load == Pressure{} && (!minimum || *minimum == tier)) {
            return PlacementDecision::kSelectCandidateAndStop;
        }
        if (current == nullptr) {
            return PlacementDecision::kSelectCandidate;
        }
        const auto previous = ReservedFraction(*current);
        const bool closer_tier = minimum && tier < current->proposed_allocation.compute_resources.at(0).tier;
        if (load < previous || (load == previous && closer_tier)) {
            return PlacementDecision::kSelectCandidate;
        }
        return PlacementDecision::kKeepCurrent;
    }
};
} // namespace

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

std::shared_ptr<const PlacementPolicy> MakeDefaultPlacementPolicy() {
    return std::make_shared<DefaultPlacementPolicy>();
}

} // namespace drex::controller
