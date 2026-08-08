#pragma once

#include "agent/scheduling/scheduling_backend.h"
#include "drex/control/v1/controller.pb.h"

#include <cstdint>
#include <optional>
#include <string>

namespace drex::agent {

struct AllocationValidationResult {
    std::optional<ValidatedSchedulingRequest> request;
    std::string error;

    [[nodiscard]] bool ok() const;

    static AllocationValidationResult Success(ValidatedSchedulingRequest request);
    static AllocationValidationResult Failure(std::string error);
};

class NodeAllocationValidator {
  public:
    explicit NodeAllocationValidator(resource::NodeDescriptor inventory);

    [[nodiscard]] AllocationValidationResult Validate(
        const ::drex::control::v1::Allocation &allocation,
        std::int64_t current_unix_ms) const;

  private:
    resource::NodeDescriptor inventory_;
};

} // namespace drex::agent
