#include "agent/scheduling/allocation_validator.h"

#include <algorithm>
#include <set>
#include <utility>

namespace drex::agent {
namespace {

namespace api = ::drex::control::v1;

bool ParseComputeKind(api::ComputeKind input, resource::ComputeKind *output) {
    switch (input) {
    case api::COMPUTE_KIND_CPU:
        *output = resource::ComputeKind::kCpu;
        return true;
    case api::COMPUTE_KIND_GPU:
        *output = resource::ComputeKind::kGpu;
        return true;
    case api::COMPUTE_KIND_NPU:
        *output = resource::ComputeKind::kNpu;
        return true;
    case api::COMPUTE_KIND_FPGA:
        *output = resource::ComputeKind::kFpga;
        return true;
    case api::COMPUTE_KIND_DPU:
        *output = resource::ComputeKind::kDpu;
        return true;
    case api::COMPUTE_KIND_ASIC:
        *output = resource::ComputeKind::kAsic;
        return true;
    case api::COMPUTE_KIND_CUSTOM:
        *output = resource::ComputeKind::kCustom;
        return true;
    case api::COMPUTE_KIND_UNSPECIFIED:
    default:
        return false;
    }
}

bool ParseComputeTier(api::ComputeTier input, resource::ComputeTier *output) {
    switch (input) {
    case api::COMPUTE_TIER_LOW:
        *output = resource::ComputeTier::kLow;
        return true;
    case api::COMPUTE_TIER_MEDIUM:
        *output = resource::ComputeTier::kMedium;
        return true;
    case api::COMPUTE_TIER_HIGH:
        *output = resource::ComputeTier::kHigh;
        return true;
    case api::COMPUTE_TIER_UNSPECIFIED:
    default:
        return false;
    }
}

bool ParseNetworkKind(api::NetworkKind input, resource::NetworkKind *output) {
    switch (input) {
    case api::NETWORK_KIND_ETHERNET:
        *output = resource::NetworkKind::kEthernet;
        return true;
    case api::NETWORK_KIND_INFINIBAND:
        *output = resource::NetworkKind::kInfiniBand;
        return true;
    case api::NETWORK_KIND_ROCE:
        *output = resource::NetworkKind::kRoce;
        return true;
    case api::NETWORK_KIND_PCIE:
        *output = resource::NetworkKind::kPcie;
        return true;
    case api::NETWORK_KIND_CXL:
        *output = resource::NetworkKind::kCxl;
        return true;
    case api::NETWORK_KIND_CUSTOM:
        *output = resource::NetworkKind::kCustom;
        return true;
    case api::NETWORK_KIND_UNSPECIFIED:
    default:
        return false;
    }
}

} // namespace

bool AllocationValidationResult::ok() const { return error.empty() && request.has_value(); }

AllocationValidationResult AllocationValidationResult::Success(ValidatedSchedulingRequest request) {
    AllocationValidationResult result;
    result.request = std::move(request);
    return result;
}

AllocationValidationResult AllocationValidationResult::Failure(std::string error) {
    AllocationValidationResult result;
    result.error = std::move(error);
    return result;
}

NodeAllocationValidator::NodeAllocationValidator(resource::NodeDescriptor inventory)
    : inventory_(std::move(inventory)) {}

AllocationValidationResult NodeAllocationValidator::Validate(const api::Allocation &allocation,
                                                             std::int64_t current_unix_ms) const {
    if (inventory_.node_id.empty()) {
        return AllocationValidationResult::Failure("local node_id must not be empty");
    }
    if (allocation.allocation_id().empty() || allocation.task_id().empty() || allocation.node_id().empty()) {
        return AllocationValidationResult::Failure("allocation_id, task_id, and node_id are required");
    }
    if (allocation.node_id() != inventory_.node_id) {
        return AllocationValidationResult::Failure("allocation belongs to a different device node");
    }
    if (!allocation.has_lease() || allocation.lease().lease_id().empty() ||
        allocation.lease().generation() == 0) {
        return AllocationValidationResult::Failure("allocation must contain a valid lease identity");
    }
    if (allocation.lease().remaining_duration_ms() == 0 &&
        allocation.lease().expires_at_unix_ms() <= current_unix_ms) {
        return AllocationValidationResult::Failure("allocation lease has expired");
    }
    const bool accelerator_only = allocation.cpu_core_ids().empty() &&
                                  allocation.memory_bytes() == 0 && !allocation.compute_resources().empty() &&
                                  std::all_of(allocation.compute_resources().begin(), allocation.compute_resources().end(),
                                              [](const auto &device) { return device.kind() != api::COMPUTE_KIND_CPU; });
    if (!accelerator_only &&
        (allocation.cpu_core_ids().empty() || allocation.memory_bytes() == 0)) {
        return AllocationValidationResult::Failure(
            "executable allocation requires host CPU and memory resources");
    }
    if (allocation.memory_bytes() > inventory_.memory_bytes) {
        return AllocationValidationResult::Failure("allocated node memory exceeds local inventory");
    }
    if (allocation.cpu_utilization_percent() > 100 ||
        (allocation.cpu_core_ids().empty() && allocation.cpu_utilization_percent() != 0)) {
        return AllocationValidationResult::Failure("CPU utilization requires host CPU resources and a percentage from 1 through 100");
    }
    if (allocation.cpu_utilization_percent() > 0 && allocation.cpu_utilization_percent() < 100) {
        const bool supported = std::any_of(
            inventory_.compute_resources.begin(), inventory_.compute_resources.end(),
            [](const auto &device) {
                const auto label = device.labels.find("drex.control.cpu-utilization");
                return device.kind == resource::ComputeKind::kCpu && label != device.labels.end() && label->second == "cpu.max";
            });
        if (!supported) {
            return AllocationValidationResult::Failure("CPU utilization is not supported by the local execution inventory");
        }
    }

    std::set<std::uint32_t> cpu_core_ids;
    const std::set<std::uint32_t> inventory_cpu_core_ids(
        inventory_.cpu_core_ids.begin(), inventory_.cpu_core_ids.end());
    for (const std::uint32_t core_id : allocation.cpu_core_ids()) {
        const bool present = inventory_cpu_core_ids.empty()
                                 ? core_id < inventory_.cpu_core_count
                                 : inventory_cpu_core_ids.find(core_id) !=
                                       inventory_cpu_core_ids.end();
        if (!present || !cpu_core_ids.insert(core_id).second) {
            return AllocationValidationResult::Failure(
                "allocated CPU core IDs must be unique and present in local inventory");
        }
    }

    ValidatedSchedulingRequest request;
    request.task_id_ = allocation.task_id();
    request.allocation_id_ = allocation.allocation_id();
    request.lease_generation_ = allocation.lease().generation();

    std::set<std::string> resource_ids;
    for (const auto &input : allocation.compute_resources()) {
        if (input.resource_id().empty() || !resource_ids.insert(input.resource_id()).second) {
            return AllocationValidationResult::Failure(
                "allocated compute resource IDs must be non-empty and unique");
        }
        resource::ComputeKind kind;
        if (!ParseComputeKind(input.kind(), &kind)) {
            return AllocationValidationResult::Failure("allocated compute resource kind is invalid");
        }
        if ((kind == resource::ComputeKind::kCustom && input.custom_kind().empty()) ||
            (kind != resource::ComputeKind::kCustom && !input.custom_kind().empty())) {
            return AllocationValidationResult::Failure(
                "allocated custom compute kind must be set only for custom resources");
        }
        if (input.utilization_percent() == 0 || input.utilization_percent() > 100) {
            return AllocationValidationResult::Failure(
                "allocated compute scheduling share must be between 1 and 100");
        }
        resource::ComputeTier tier;
        if (!ParseComputeTier(input.tier(), &tier)) {
            return AllocationValidationResult::Failure("allocated compute resource tier is invalid");
        }
        const auto descriptor = std::find_if(
            inventory_.compute_resources.begin(), inventory_.compute_resources.end(),
            [&input](const resource::ComputeResourceDescriptor &candidate) {
                return candidate.resource_id == input.resource_id();
            });
        if (descriptor == inventory_.compute_resources.end() || descriptor->kind != kind ||
            descriptor->custom_kind != input.custom_kind() || descriptor->profile != input.profile() ||
            descriptor->tier != tier) {
            return AllocationValidationResult::Failure(
                "allocated compute resource does not match local inventory");
        }
        if (input.memory_bytes() > descriptor->capacity.memory_bytes ||
            input.compute_units() > descriptor->capacity.compute_units ||
            input.utilization_percent() > descriptor->capacity.utilization_percent) {
            return AllocationValidationResult::Failure(
                "allocated compute capacity exceeds local inventory");
        }
        request.compute_resources_.push_back(
            AssignedComputeResource{input.resource_id(), kind, input.utilization_percent()});
    }

    if (allocation.has_network()) {
        const auto &input = allocation.network();
        resource::NetworkKind kind;
        if (input.channel_id().empty() || !ParseNetworkKind(input.kind(), &kind) ||
            (kind == resource::NetworkKind::kCustom && input.custom_kind().empty()) ||
            (kind != resource::NetworkKind::kCustom && !input.custom_kind().empty()) ||
            input.bandwidth_mbps() == 0) {
            return AllocationValidationResult::Failure("allocated network channel is invalid");
        }
        const auto descriptor = std::find_if(
            inventory_.network_channels.begin(), inventory_.network_channels.end(),
            [&input](const resource::NetworkChannelDescriptor &candidate) {
                return candidate.channel_id == input.channel_id();
            });
        if (descriptor == inventory_.network_channels.end() || descriptor->kind != kind ||
            descriptor->custom_kind != input.custom_kind() || descriptor->fabric_id != input.fabric_id() ||
            input.bandwidth_mbps() > descriptor->bandwidth_mbps) {
            return AllocationValidationResult::Failure(
                "allocated network channel does not match local inventory or capacity");
        }
    }
    return AllocationValidationResult::Success(std::move(request));
}

} // namespace drex::agent
