#include "agent/inventory_collector.h"

#include "common/control_limits.h"

#include <set>
#include <utility>

namespace drex::agent {
namespace {

InventoryCollectionResult Failure(std::string error) {
    InventoryCollectionResult result;
    result.error = std::move(error);
    return result;
}

std::string ProviderError(std::string_view provider_name, const std::string &error) {
    return "resource provider '" + std::string(provider_name) + "': " + error;
}

} // namespace

bool InventoryCollectionResult::ok() const { return error.empty() && node.has_value(); }

InventoryCollector::InventoryCollector(std::string node_id, std::string endpoint)
    : node_id_(std::move(node_id)), endpoint_(std::move(endpoint)) {}

void InventoryCollector::AddProvider(std::unique_ptr<ResourceProvider> provider, ProviderFailurePolicy failure_policy) {
    if (provider != nullptr) {
        providers_.push_back(ProviderRegistration{std::move(provider), failure_policy});
    }
}

InventoryCollectionResult InventoryCollector::Collect() const {
    if (!control_limits::IsStableIdentifier(node_id_)) {
        return Failure("node_id must contain 1 to 255 bytes");
    }
    if (!control_limits::IsEndpoint(endpoint_)) {
        return Failure("node endpoint must contain 1 to 1024 bytes");
    }

    resource::NodeDescriptor node;
    node.node_id = node_id_;
    node.endpoint = endpoint_;

    bool has_cpu_capacity = false;
    bool has_memory_capacity = false;
    std::set<std::string> compute_resource_ids;
    std::set<std::string> network_channel_ids;
    InventoryCollectionResult collection;

    for (const auto &registration : providers_) {
        const ProviderResult discovered = registration.provider->Discover();
        if (!discovered.ok()) {
            const std::string error = ProviderError(registration.provider->Name(), discovered.error);
            if (registration.failure_policy == ProviderFailurePolicy::kOptional) {
                collection.warnings.push_back(error);
                continue;
            }
            return Failure(error);
        }

        const ProviderInventory &inventory = discovered.inventory;
        if (inventory.cpu_core_count.has_value()) {
            if (has_cpu_capacity) {
                return Failure(ProviderError(registration.provider->Name(), "CPU capacity has more than one provider"));
            }
            node.cpu_core_count = *inventory.cpu_core_count;
            node.cpu_core_ids = inventory.cpu_core_ids;
            const std::set<std::uint32_t> unique_cpu_ids(
                node.cpu_core_ids.begin(), node.cpu_core_ids.end());
            if (!node.cpu_core_ids.empty() &&
                (unique_cpu_ids.size() != node.cpu_core_ids.size() ||
                 unique_cpu_ids.size() != node.cpu_core_count)) {
                return Failure(ProviderError(
                    registration.provider->Name(),
                    "CPU core IDs must be unique and match CPU capacity"));
            }
            has_cpu_capacity = true;
        }
        if (inventory.memory_bytes.has_value()) {
            if (has_memory_capacity) {
                return Failure(ProviderError(registration.provider->Name(), "memory capacity has more than one provider"));
            }
            node.memory_bytes = *inventory.memory_bytes;
            has_memory_capacity = true;
        }

        for (const auto &compute : inventory.compute_resources) {
            if (compute.resource_id.empty()) {
                return Failure(ProviderError(registration.provider->Name(), "compute resource ID must not be empty"));
            }
            if (!compute_resource_ids.insert(compute.resource_id).second) {
                return Failure(ProviderError(registration.provider->Name(),
                                             "duplicate compute resource ID: " + compute.resource_id));
            }
            node.compute_resources.push_back(compute);
        }
        for (const auto &channel : inventory.network_channels) {
            if (channel.channel_id.empty()) {
                return Failure(ProviderError(registration.provider->Name(), "network channel ID must not be empty"));
            }
            if (!network_channel_ids.insert(channel.channel_id).second) {
                return Failure(ProviderError(registration.provider->Name(),
                                             "duplicate network channel ID: " + channel.channel_id));
            }
            node.network_channels.push_back(channel);
        }
    }

    if (node.cpu_core_count == 0 && node.memory_bytes == 0 && node.compute_resources.empty() &&
        node.network_channels.empty()) {
        return Failure("resource providers discovered no allocatable resources");
    }

    collection.node = std::move(node);
    return collection;
}

} // namespace drex::agent
