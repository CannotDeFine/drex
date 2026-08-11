#include "agent/inventory_collector.h"

#include "common/control_limits.h"

#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using drex::agent::InventoryCollector;
using drex::agent::ProviderFailurePolicy;
using drex::agent::ProviderInventory;
using drex::agent::ProviderResult;
using drex::agent::ResourceProvider;
using drex::resource::ComputeKind;
using drex::resource::ComputeResourceDescriptor;

class StaticProvider final : public ResourceProvider {
  public:
    StaticProvider(std::string name, ProviderResult result) : name_(std::move(name)), result_(std::move(result)) {}

    [[nodiscard]] std::string_view Name() const override { return name_; }
    [[nodiscard]] ProviderResult Discover() const override { return result_; }

  private:
    std::string name_;
    ProviderResult result_;
};

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

ComputeResourceDescriptor MakeComputeResource(std::string id, ComputeKind kind) {
    ComputeResourceDescriptor resource;
    resource.resource_id = std::move(id);
    resource.kind = kind;
    resource.profile = "test-profile";
    return resource;
}

bool TestMergesProviderInventory() {
    ProviderInventory host;
    host.cpu_core_count = 8;
    host.cpu_core_ids = {0, 1, 2, 3, 8, 9, 10, 11};
    host.memory_bytes = 32'768;
    host.compute_resources.push_back(MakeComputeResource("cpu:0", ComputeKind::kCpu));

    ProviderInventory accelerator;
    accelerator.compute_resources.push_back(MakeComputeResource("gpu:one", ComputeKind::kGpu));

    InventoryCollector collector("node-a", "127.0.0.1:8063");
    collector.AddProvider(std::make_unique<StaticProvider>("host", ProviderResult::Success(host)),
                          ProviderFailurePolicy::kRequired);
    collector.AddProvider(std::make_unique<StaticProvider>("accelerator", ProviderResult::Success(accelerator)),
                          ProviderFailurePolicy::kOptional);

    const auto result = collector.Collect();
    bool ok = true;
    ok &= Expect(result.ok(), "valid provider inventory should collect");
    if (!result.node.has_value()) {
        return false;
    }
    ok &= Expect(result.node->node_id == "node-a" && result.node->endpoint == "127.0.0.1:8063",
                 "collector should preserve node identity");
    ok &= Expect(result.node->cpu_core_count == 8 && result.node->memory_bytes == 32'768,
                 "collector should merge scalar host capacity");
    ok &= Expect(result.node->cpu_core_ids == host.cpu_core_ids,
                 "collector should preserve explicit host CPU IDs");
    ok &= Expect(result.node->compute_resources.size() == 2,
                 "collector should merge compute resources from multiple providers");
    return ok;
}

bool TestProviderFailurePolicies() {
    ProviderInventory host;
    host.cpu_core_count = 4;

    InventoryCollector optional("node-a", "127.0.0.1:8063");
    optional.AddProvider(std::make_unique<StaticProvider>("host", ProviderResult::Success(host)),
                         ProviderFailurePolicy::kRequired);
    optional.AddProvider(std::make_unique<StaticProvider>("gpu", ProviderResult::Failure("driver unavailable")),
                         ProviderFailurePolicy::kOptional);
    const auto optional_result = optional.Collect();

    InventoryCollector required("node-a", "127.0.0.1:8063");
    required.AddProvider(std::make_unique<StaticProvider>("host", ProviderResult::Success(host)),
                         ProviderFailurePolicy::kRequired);
    required.AddProvider(std::make_unique<StaticProvider>("gpu", ProviderResult::Failure("driver unavailable")),
                         ProviderFailurePolicy::kRequired);
    const auto required_result = required.Collect();

    bool ok = true;
    ok &= Expect(optional_result.ok() && optional_result.warnings.size() == 1,
                 "optional provider failure should preserve inventory and emit a warning");
    ok &= Expect(!required_result.ok() && !required_result.node.has_value(),
                 "required provider failure should reject inventory atomically");
    return ok;
}

bool TestRejectsDuplicateResourceIds() {
    ProviderInventory first;
    first.compute_resources.push_back(MakeComputeResource("shared-id", ComputeKind::kCpu));
    ProviderInventory second;
    second.compute_resources.push_back(MakeComputeResource("shared-id", ComputeKind::kGpu));

    InventoryCollector collector("node-a", "127.0.0.1:8063");
    collector.AddProvider(std::make_unique<StaticProvider>("first", ProviderResult::Success(first)),
                          ProviderFailurePolicy::kRequired);
    collector.AddProvider(std::make_unique<StaticProvider>("second", ProviderResult::Success(second)),
                          ProviderFailurePolicy::kRequired);

    const auto result = collector.Collect();
    return Expect(!result.ok() && !result.node.has_value() && result.error.find("duplicate compute resource ID") != std::string::npos,
                  "duplicate resource IDs should reject the complete inventory");
}

bool TestRejectsInvalidCpuIds() {
    ProviderInventory host;
    host.cpu_core_count = 4;
    host.cpu_core_ids = {0, 1, 1, 3};
    InventoryCollector collector("node-a", "127.0.0.1:8063");
    collector.AddProvider(
        std::make_unique<StaticProvider>("host", ProviderResult::Success(host)),
        ProviderFailurePolicy::kRequired);
    const auto result = collector.Collect();
    return Expect(!result.ok() &&
                      result.error.find("CPU core IDs") != std::string::npos,
                  "duplicate CPU IDs should reject provider inventory");
}

bool TestRejectsUnusableIdentityBeforeRegistration() {
    InventoryCollector invalid_node(
        std::string(drex::control_limits::kMaximumStableIdentifierBytes + 1,
                    'n'),
        "127.0.0.1:8063");
    InventoryCollector invalid_endpoint(
        "node-a",
        std::string(drex::control_limits::kMaximumEndpointBytes + 1, 'e'));
    const auto node_result = invalid_node.Collect();
    const auto endpoint_result = invalid_endpoint.Collect();
    return Expect(!node_result.ok() && !endpoint_result.ok(),
                  "Agent identity limits should fail before registration");
}

} // namespace

int main() {
    const bool ok = TestMergesProviderInventory() && TestProviderFailurePolicies() &&
                    TestRejectsDuplicateResourceIds() &&
                    TestRejectsInvalidCpuIds() &&
                    TestRejectsUnusableIdentityBeforeRegistration();
    if (ok) {
        std::cout << "inventory_collector_test: PASS\n";
        return 0;
    }
    return 1;
}
