#pragma once

#include "controller/resource_controller.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace drex::controller {

struct PlacementCandidate {
    NodeSnapshot node;
    Allocation proposed_allocation;
};

class PlacementPolicy {
  public:
    virtual ~PlacementPolicy() = default;

    // Candidates have already passed all hard resource requirements. The
    // returned index must refer to the supplied vector.
    [[nodiscard]] virtual std::optional<std::size_t> Select(
        const TaskSpec &task,
        const std::vector<PlacementCandidate> &candidates) const = 0;
};

class FirstFitPlacementPolicy final : public PlacementPolicy {
  public:
    [[nodiscard]] std::optional<std::size_t> Select(
        const TaskSpec &task,
        const std::vector<PlacementCandidate> &candidates) const override;
};

[[nodiscard]] std::shared_ptr<const PlacementPolicy>
MakeFirstFitPlacementPolicy();

} // namespace drex::controller
