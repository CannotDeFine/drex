#pragma once

#include "common/resource_model.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drex::agent {

struct ProviderInventory {
    std::optional<std::uint32_t> cpu_core_count;
    std::vector<std::uint32_t> cpu_core_ids;
    std::optional<std::uint64_t> memory_bytes;
    std::vector<resource::ComputeResourceDescriptor> compute_resources;
    std::vector<resource::NetworkChannelDescriptor> network_channels;
};

struct ProviderResult {
    ProviderInventory inventory;
    std::string error;

    [[nodiscard]] bool ok() const;

    static ProviderResult Success(ProviderInventory inventory = {});
    static ProviderResult Failure(std::string error);
};

// Read-only discovery boundary for optional device/runtime integrations.
// Providers return inventory or a diagnostic, never create allocations.
class ResourceProvider {
  public:
    virtual ~ResourceProvider() = default;

    [[nodiscard]] virtual std::string_view Name() const = 0;
    // Discover a self-consistent provider snapshot; do not mutate host settings.
    [[nodiscard]] virtual ProviderResult Discover() const = 0;
};

} // namespace drex::agent
