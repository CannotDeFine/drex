#pragma once

#include "agent/resource_provider.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace drex::agent {

enum class ProviderFailurePolicy : std::uint8_t {
    kRequired,
    kOptional,
};

struct InventoryCollectionResult {
    std::optional<resource::NodeDescriptor> node;
    std::vector<std::string> warnings;
    std::string error;

    [[nodiscard]] bool ok() const;
};

class InventoryCollector {
  public:
    InventoryCollector(std::string node_id, std::string endpoint);

    // Transfer ownership before Collect; do not register providers concurrently
    // with collection. Optional failures become warnings, required failures abort.
    void AddProvider(std::unique_ptr<ResourceProvider> provider, ProviderFailurePolicy failure_policy);
    // Merge snapshots atomically: invalid or conflicting provider inventory
    // cannot leave a partially valid NodeDescriptor in the result.
    [[nodiscard]] InventoryCollectionResult Collect() const;

  private:
    struct ProviderRegistration {
        std::unique_ptr<ResourceProvider> provider;
        ProviderFailurePolicy failure_policy{ProviderFailurePolicy::kRequired};
    };

    std::string node_id_;
    std::string endpoint_;
    std::vector<ProviderRegistration> providers_;
};

} // namespace drex::agent
