#include "controller/resource_controller.h"

#include "common/control_limits.h"
#include "compute/shape.h"
#include "controller/placement_policy.h"
#include "controller/sequence.h"

#include <algorithm>
#include <cctype>
#include <limits>
#include <string_view>
#include <tuple>
#include <utility>

namespace drex::controller {
namespace {

std::string NormalizedUuid(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return value;
}

// The NVML provider uses both gpu:<UUID> and labels["uuid"]. Legacy
// process inventories may use local names alone, which are not global IDs.
std::string GpuUuid(const ComputeResourceDescriptor &resource) {
    if (resource.kind != ComputeKind::kGpu) {
        return {};
    }
    const auto label = resource.labels.find("uuid");
    if (label != resource.labels.end()) {
        return NormalizedUuid(label->second);
    }
    if (resource.resource_id.rfind("gpu:GPU-", 0) == 0) {
        return NormalizedUuid(resource.resource_id.substr(4));
    }
    return {};
}

using DeviceKey = std::tuple<ComputeKind, std::string, std::string>;

std::optional<DeviceKey> PhysicalIdentity(const ComputeResourceDescriptor &resource) {
    if (resource.kind == ComputeKind::kGpu) {
        const auto uuid = GpuUuid(resource);
        return uuid.empty() ? std::nullopt : std::optional<DeviceKey>{{resource.kind, {}, uuid}};
    }
    const auto physical = resource.labels.find("hardware_backed");
    const auto uid = resource.labels.find("drex.device.uid");
    if (resource.kind != ComputeKind::kCpu && !resource.vendor.empty() &&
        physical != resource.labels.end() && physical->second == "true" &&
        uid != resource.labels.end() && control_limits::IsStableIdentifier(uid->second)) {
        return DeviceKey{resource.kind, resource.vendor, uid->second};
    }
    return std::nullopt;
}

bool IsBoundedIdentifier(std::string_view value) {
    return control_limits::IsStableIdentifier(value);
}

bool IsBoundedOptionalIdentifier(std::string_view value) {
    return control_limits::IsOptionalStableIdentifier(value);
}

bool IsBoundedDiagnostic(std::string_view value) {
    return control_limits::IsDiagnostic(value);
}

bool ConsumeBytes(std::size_t amount, std::size_t maximum,
                  std::size_t *consumed) {
    if (*consumed > maximum || amount > maximum - *consumed) {
        return false;
    }
    *consumed += amount;
    return true;
}

bool ConsumeText(std::string_view value, std::size_t field_maximum,
                 std::size_t total_maximum, std::size_t *consumed) {
    return value.size() <= field_maximum &&
           ConsumeBytes(value.size(), total_maximum, consumed);
}

bool ConsumeLabels(const std::map<std::string, std::string> &labels,
                   std::size_t total_maximum, std::size_t *consumed) {
    if (labels.size() > control_limits::kMaximumLabelsPerResource) {
        return false;
    }
    for (const auto &[key, value] : labels) {
        if (!control_limits::IsLabelKey(key) ||
            !control_limits::IsLabelValue(value) ||
            !ConsumeBytes(key.size(), total_maximum, consumed) ||
            !ConsumeBytes(value.size(), total_maximum, consumed)) {
            return false;
        }
    }
    return true;
}

template <typename T>
bool WouldExceed(T capacity, T used, T requested) {
    return used > capacity || requested > capacity - used;
}

bool IsValidComputeKind(ComputeKind kind) {
    switch (kind) {
    case ComputeKind::kCpu:
    case ComputeKind::kGpu:
    case ComputeKind::kNpu:
    case ComputeKind::kFpga:
    case ComputeKind::kDpu:
    case ComputeKind::kAsic:
    case ComputeKind::kCustom:
        return true;
    }
    return false;
}

bool IsValidNetworkKind(NetworkKind kind) {
    switch (kind) {
    case NetworkKind::kEthernet:
    case NetworkKind::kInfiniBand:
    case NetworkKind::kRoce:
    case NetworkKind::kPcie:
    case NetworkKind::kCxl:
    case NetworkKind::kCustom:
        return true;
    }
    return false;
}

int TierRank(ComputeTier tier) {
    switch (tier) {
    case ComputeTier::kLow:
        return 1;
    case ComputeTier::kMedium:
        return 2;
    case ComputeTier::kHigh:
        return 3;
    }
    return 0;
}

bool HasRequiredLabels(const std::map<std::string, std::string> &available,
                       const std::map<std::string, std::string> &required) {
    return std::all_of(required.begin(), required.end(), [&available](const auto &label) {
        const auto found = available.find(label.first);
        return found != available.end() && found->second == label.second;
    });
}

bool IsReferenceProfile(const std::string &profile) {
    return profile == compute::kReferenceProfile || profile == compute::kOperatorReferenceProfile;
}

bool IsOperatorProfile(const std::string &profile) {
    return profile == compute::kOperatorProfile || profile == compute::kOperatorReferenceProfile;
}

bool IsSessionProfile(const std::string &profile) {
    return profile == compute::kProfile || IsReferenceProfile(profile) || IsOperatorProfile(profile);
}

// A request by capability: no profile, and at least one operator label.
bool RequestsOperator(const ComputeRequirement &requirement) {
    const std::string_view prefix = compute::kOperatorLabel;
    return requirement.profile.empty() &&
           std::any_of(requirement.required_labels.begin(), requirement.required_labels.end(), [prefix](const auto &label) {
               return label.first.size() > prefix.size() && label.first.compare(0, prefix.size(), prefix) == 0;
           });
}

// Simulated devices only ever serve requests that say so.
bool RequestsReference(const ComputeRequirement &requirement) {
    if (!RequestsOperator(requirement)) {
        return IsReferenceProfile(requirement.profile);
    }
    const auto simulated = requirement.required_labels.find("simulated");
    return simulated != requirement.required_labels.end() && simulated->second == "true";
}

bool HasConsistentSessionMode(const ComputeResourceDescriptor &descriptor) {
    const auto simulated = descriptor.labels.find("simulated");
    const auto physical = descriptor.labels.find("hardware_backed");
    const bool builtin = descriptor.kind == ComputeKind::kCpu || descriptor.kind == ComputeKind::kGpu;
    if (IsReferenceProfile(descriptor.profile)) {
        return !builtin && simulated != descriptor.labels.end() && simulated->second == "true" &&
               (physical == descriptor.labels.end() || physical->second == "false");
    }
    // Native CPU and CUDA Agents predate the explicit mode labels.
    return (simulated == descriptor.labels.end() || simulated->second == "false") &&
           (physical == descriptor.labels.end() ? builtin : physical->second == "true");
}

bool SupportsSessionSharing(const ComputeResourceDescriptor &descriptor) {
    const auto mode = descriptor.labels.find(compute::kSharingLabel);
    return IsSessionProfile(descriptor.profile) && mode != descriptor.labels.end() &&
           mode->second == compute::kSharingMode && descriptor.capacity.compute_units > 1;
}

bool MatchesSessionMode(const ComputeResourceDescriptor &descriptor, const ComputeRequirement &requirement) {
    const auto label = descriptor.labels.find("simulated");
    const bool simulated = label != descriptor.labels.end() && label->second == "true";
    const bool reference = RequestsReference(requirement);
    if (reference != simulated || reference != IsReferenceProfile(descriptor.profile)) {
        return false;
    }
    if (requirement.utilization_percent < 100 && !SupportsSessionSharing(descriptor)) {
        return false;
    }
    if (!reference && descriptor.kind != ComputeKind::kCpu && descriptor.kind != ComputeKind::kGpu) {
        const auto physical = descriptor.labels.find("hardware_backed");
        return physical != descriptor.labels.end() && physical->second == "true";
    }
    return true;
}

bool FitsComputeResource(const ComputeResourceDescriptor &descriptor, const ComputeUsage &used,
                         const ComputeRequirement &requirement) {
    return !WouldExceed(descriptor.capacity.memory_bytes, used.memory_bytes, requirement.memory_bytes) &&
           !WouldExceed(descriptor.capacity.compute_units, used.compute_units, requirement.compute_units) &&
           !WouldExceed(descriptor.capacity.utilization_percent, used.utilization_percent, requirement.utilization_percent);
}

bool MatchesComputeResource(const ComputeResourceDescriptor &descriptor, const ComputeUsage &used,
                            const ComputeRequirement &requirement) {
    if (descriptor.kind != requirement.kind ||
        (requirement.kind == ComputeKind::kCustom && descriptor.custom_kind != requirement.custom_kind) ||
        (!requirement.profile.empty() && descriptor.profile != requirement.profile) ||
        (requirement.minimum_tier.has_value() && TierRank(descriptor.tier) < TierRank(*requirement.minimum_tier)) ||
        !HasRequiredLabels(descriptor.labels, requirement.required_labels)) {
        return false;
    }
    return FitsComputeResource(descriptor, used, requirement);
}

// Retain the furthest point reached by any candidate in the actual scan.
// Do not expose arbitrary worker labels or trigger a second inventory RPC.
enum class SessionMatch : std::uint8_t { kNone,
                                         kKind,
                                         kTier,
                                         kSharing,
                                         kFeatures,
                                         kCompatible };

SessionMatch MatchDepth(const ComputeResourceDescriptor &slot, const ComputeRequirement &request) {
    const auto node = request.required_labels.find(compute::kNodeLabel);
    if (node != request.required_labels.end()) {
        const auto actual = slot.labels.find(compute::kNodeLabel);
        if (actual == slot.labels.end() || actual->second != node->second) {
            return SessionMatch::kNone;
        }
    }
    if (slot.kind != request.kind || (!request.profile.empty() && slot.profile != request.profile)) {
        return SessionMatch::kNone;
    }
    if (request.minimum_tier && TierRank(slot.tier) < TierRank(*request.minimum_tier)) {
        return SessionMatch::kKind;
    }
    if (!MatchesSessionMode(slot, request)) {
        return SessionMatch::kTier;
    }
    if (!HasRequiredLabels(slot.labels, request.required_labels)) {
        return SessionMatch::kSharing;
    }
    return FitsComputeResource(slot, {}, request) ? SessionMatch::kCompatible : SessionMatch::kFeatures;
}

std::string WaitingFor(SessionMatch depth, const ComputeRequirement &request) {
    switch (depth) {
    case SessionMatch::kNone:
        if (request.required_labels.count(compute::kNodeLabel)) {
            return "no ready Agent advertises the requested node, device and mode (check drex nodes)";
        }
        return "no ready Agent for the requested device and mode (check drex nodes)";
    case SessionMatch::kKind:
        return "no matching Agent meets the minimum tier (check drex capacity)";
    case SessionMatch::kTier:
        return "weighted sharing requires a compatible Agent with --max_sessions >= 2";
    case SessionMatch::kSharing: {
        std::string message = "no matching Agent advertises all required features";
        for (const auto *key : {compute::kIterateLabel, compute::kLeaseLabel, compute::kRankingLabel,
                                compute::kQueryBatchLabel}) {
            if (request.required_labels.count(key) != 0) {
                message += " " + std::string(key);
            }
        }
        for (const auto &label : request.required_labels) {
            if (label.first.rfind(compute::kOperatorLabel, 0) == 0) {
                message += " " + label.first + "=" + label.second;
            }
        }
        return message + " (check drex nodes --output=json)";
    }
    case SessionMatch::kFeatures:
        return "matching device too small for the requested compute session";
    case SessionMatch::kCompatible:
        return "waiting for a free slot or sufficient weight (check drex capacity)";
    }
    return "waiting for a compatible compute session";
}

std::string AcquisitionTimeout(const std::string &reason) {
    return reason.empty() ? "compute acquisition timed out" : "compute acquisition timed out: " + reason;
}

bool MatchesNetworkChannel(const NetworkChannelDescriptor &descriptor, std::uint64_t used_bandwidth_mbps,
                           const NetworkRequirement &requirement) {
    if ((requirement.kind.has_value() && descriptor.kind != *requirement.kind) ||
        (requirement.kind == NetworkKind::kCustom && descriptor.custom_kind != requirement.custom_kind) ||
        (!requirement.fabric_id.empty() && descriptor.fabric_id != requirement.fabric_id) ||
        (requirement.max_latency_us != 0 && descriptor.latency_us > requirement.max_latency_us) ||
        !HasRequiredLabels(descriptor.labels, requirement.required_labels)) {
        return false;
    }
    return !WouldExceed(descriptor.bandwidth_mbps, used_bandwidth_mbps, requirement.bandwidth_mbps);
}

bool ComputeDescriptorEqual(const ComputeResourceDescriptor &left, const ComputeResourceDescriptor &right) {
    return left.resource_id == right.resource_id && left.kind == right.kind && left.custom_kind == right.custom_kind &&
           left.vendor == right.vendor && left.model == right.model && left.profile == right.profile &&
           left.tier == right.tier && left.labels == right.labels &&
           left.capacity.memory_bytes == right.capacity.memory_bytes &&
           left.capacity.compute_units == right.capacity.compute_units &&
           left.capacity.utilization_percent == right.capacity.utilization_percent;
}

bool NetworkDescriptorEqual(const NetworkChannelDescriptor &left, const NetworkChannelDescriptor &right) {
    return left.channel_id == right.channel_id && left.kind == right.kind && left.custom_kind == right.custom_kind &&
           left.fabric_id == right.fabric_id && left.bandwidth_mbps == right.bandwidth_mbps &&
           left.latency_us == right.latency_us && left.labels == right.labels;
}

bool NodeInventoryEqual(const NodeDescriptor &left, const NodeDescriptor &right) {
    if (left.node_id != right.node_id || left.endpoint != right.endpoint ||
        left.execution_model_version != right.execution_model_version ||
        left.compute_sessions_only != right.compute_sessions_only ||
        left.cpu_core_count != right.cpu_core_count ||
        left.cpu_core_ids != right.cpu_core_ids ||
        left.memory_bytes != right.memory_bytes ||
        left.compute_resources.size() != right.compute_resources.size() ||
        left.network_channels.size() != right.network_channels.size()) {
        return false;
    }
    for (const auto &resource : left.compute_resources) {
        const auto found = std::find_if(right.compute_resources.begin(), right.compute_resources.end(),
                                        [&resource](const auto &candidate) {
                                            return candidate.resource_id == resource.resource_id;
                                        });
        if (found == right.compute_resources.end() || !ComputeDescriptorEqual(resource, *found)) {
            return false;
        }
    }
    for (const auto &channel : left.network_channels) {
        const auto found = std::find_if(right.network_channels.begin(), right.network_channels.end(),
                                        [&channel](const auto &candidate) {
                                            return candidate.channel_id == channel.channel_id;
                                        });
        if (found == right.network_channels.end() || !NetworkDescriptorEqual(channel, *found)) {
            return false;
        }
    }
    return true;
}

Status ValidateDeviceStatus(
    const NodeDescriptor &node,
    const std::vector<resource::ComputeResourceStatus> &statuses) {
    if (node.execution_model_version == 0 && statuses.empty()) {
        return Status::Ok();
    }
    if (node.execution_model_version != 1 ||
        statuses.size() != node.compute_resources.size()) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "device admission requires a complete version 1 status snapshot");
    }
    std::set<std::string> seen;
    std::size_t bytes = 0;
    for (const auto &status : statuses) {
        if (!seen.insert(status.resource_id).second ||
            !IsBoundedDiagnostic(status.health_error) ||
            !ConsumeBytes(status.health_error.size(),
                          control_limits::kMaximumNodeDescriptorBytes, &bytes) ||
            std::none_of(node.compute_resources.begin(), node.compute_resources.end(),
                         [&status](const auto &device) {
                             return device.resource_id == status.resource_id;
                         })) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "invalid, duplicate, or oversized device status");
        }
    }
    return Status::Ok();
}

bool DeviceAcceptsTasks(
    const NodeDescriptor &node,
    const std::vector<resource::ComputeResourceStatus> &statuses,
    const std::string &resource_id) {
    return node.execution_model_version == 0 ||
           std::any_of(statuses.begin(), statuses.end(),
                       [&resource_id](const auto &status) {
                           return status.resource_id == resource_id && status.accepts_tasks;
                       });
}

std::uint32_t ReservedShare(const ComputeAllocation &slot, const std::optional<TaskComputeShareUpdate> &share) {
    if (share && share->state == TaskComputeShareUpdateState::kPending && share->resource_id == slot.resource_id &&
        share->target_utilization_percent > share->previous_utilization_percent) {
        return slot.utilization_percent + (share->target_utilization_percent - share->previous_utilization_percent);
    }
    return slot.utilization_percent;
}

struct YieldOffer {
    const Allocation *allocation;
    std::uint32_t share;
    std::uint32_t priority;
};

std::uint32_t SelectVolunteers(const std::vector<YieldOffer> &offers, std::uint32_t needed) {
    // At most 255 nonempty subsets on an eight-session Agent. Minimize
    // interruptions, then excess share, then the priority of affected jobs.
    static_assert(compute::kMaxSessions <= 8);
    if (offers.empty() || offers.size() > compute::kMaxSessions) {
        return 0;
    }
    std::uint32_t selected = 0;
    std::tuple<std::uint32_t, std::uint32_t, std::uint32_t> best{};
    for (std::uint32_t mask = 1; mask < (1U << offers.size()); ++mask) {
        std::uint32_t count = 0;
        std::uint32_t total = 0;
        std::uint32_t priority = 0;
        for (std::size_t i = 0; i < offers.size(); ++i) {
            if ((mask & (1U << i)) != 0) {
                ++count;
                total += offers[i].share;
                priority += offers[i].priority;
            }
        }
        const auto score = std::make_tuple(count, total, priority);
        if (total >= needed && (selected == 0 || score < best)) {
            selected = mask;
            best = score;
        }
    }
    return selected;
}

} // namespace

ResourceController::ResourceController(
    std::size_t max_terminal_tasks,
    std::shared_ptr<const PlacementPolicy> placement_policy)
    : max_terminal_tasks_(std::max<std::size_t>(max_terminal_tasks, 1)),
      placement_policy_(placement_policy == nullptr
                            ? MakeDefaultPlacementPolicy()
                            : std::move(placement_policy)),
      next_allocation_generation_(NewSequenceBase()) {}

Status::Status(StatusCode code, std::string message) : code_(code), message_(std::move(message)) {}

Status Status::Ok() { return {}; }

Status Status::Error(StatusCode code, std::string message) { return {code, std::move(message)}; }

bool Status::ok() const { return code_ == StatusCode::kOk; }

StatusCode Status::code() const { return code_; }

const std::string &Status::message() const { return message_; }

Status ResourceController::ValidateNode(const NodeDescriptor &node, const std::string &agent_instance_id,
                                        std::uint64_t heartbeat_generation) {
    if (!IsBoundedIdentifier(node.node_id)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "node_id must contain 1 to 255 bytes");
    }
    if (!control_limits::IsEndpoint(node.endpoint)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "node endpoint must contain 1 to 1024 bytes");
    }
    if (!IsBoundedIdentifier(agent_instance_id)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "agent_instance_id must contain 1 to 255 bytes");
    }
    if (heartbeat_generation == 0) {
        return Status::Error(StatusCode::kInvalidArgument, "heartbeat generation must be positive");
    }
    if (node.execution_model_version == 1 &&
        (node.cpu_core_count != 0 || node.memory_bytes != 0) &&
        ((node.cpu_core_count == 0) != (node.memory_bytes == 0) ||
         std::count_if(node.compute_resources.begin(), node.compute_resources.end(),
                       [](const auto &device) { return device.kind == ComputeKind::kCpu; }) != 1)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "device-aware host capacity requires one aggregate CPU resource and paired CPU/memory capacity");
    }
    if (node.cpu_core_count == 0 && node.memory_bytes == 0 && node.compute_resources.empty() && node.network_channels.empty()) {
        return Status::Error(StatusCode::kInvalidArgument, "node must advertise at least one resource");
    }
    if (node.cpu_core_count > control_limits::kMaximumCpuCoreIds ||
        node.cpu_core_ids.size() > control_limits::kMaximumCpuCoreIds ||
        node.compute_resources.size() >
            control_limits::kMaximumComputeResourcesPerNode ||
        node.network_channels.size() >
            control_limits::kMaximumNetworkChannelsPerNode) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "node resource inventory exceeds its allowed element counts");
    }

    std::size_t descriptor_bytes = 0;
    if (!ConsumeBytes(node.node_id.size(),
                      control_limits::kMaximumNodeDescriptorBytes,
                      &descriptor_bytes) ||
        !ConsumeBytes(node.endpoint.size(),
                      control_limits::kMaximumNodeDescriptorBytes,
                      &descriptor_bytes) ||
        !ConsumeBytes(node.cpu_core_ids.size() * sizeof(std::uint32_t),
                      control_limits::kMaximumNodeDescriptorBytes,
                      &descriptor_bytes)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "node resource inventory exceeds 1048576 bytes");
    }
    if (!node.cpu_core_ids.empty()) {
        const std::set<std::uint32_t> cpu_core_ids(node.cpu_core_ids.begin(),
                                                   node.cpu_core_ids.end());
        if (cpu_core_ids.size() != node.cpu_core_ids.size() ||
            cpu_core_ids.size() != node.cpu_core_count) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "explicit CPU core IDs must be unique and match cpu_core_count");
        }
    }

    std::set<std::string> resource_ids;
    std::set<DeviceKey> devices;
    for (const auto &resource : node.compute_resources) {
        if (!IsBoundedIdentifier(resource.resource_id)) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "compute resource_id must contain 1 to 255 bytes");
        }
        if (!IsValidComputeKind(resource.kind) ||
            (resource.kind == ComputeKind::kCustom &&
             !IsBoundedIdentifier(resource.custom_kind)) ||
            (resource.kind != ComputeKind::kCustom && !resource.custom_kind.empty())) {
            return Status::Error(StatusCode::kInvalidArgument, "compute resource kind is invalid");
        }
        if (!resource_ids.insert(resource.resource_id).second) {
            return Status::Error(StatusCode::kInvalidArgument, "compute resource_id must be unique within a node");
        }
        if (resource.kind == ComputeKind::kGpu) {
            const auto uuid = GpuUuid(resource);
            if ((node.compute_sessions_only && uuid.empty()) ||
                (resource.resource_id.rfind("gpu:GPU-", 0) == 0 &&
                 uuid != NormalizedUuid(resource.resource_id.substr(4)))) {
                return Status::Error(StatusCode::kInvalidArgument, "missing or inconsistent GPU UUID");
            }
        }
        const auto identity_label = resource.labels.find(compute::kNodeLabel);
        if (node.compute_sessions_only && identity_label != resource.labels.end() &&
            identity_label->second != node.node_id) {
            return Status::Error(StatusCode::kInvalidArgument, "compute node label must equal node_id");
        }
        if (node.compute_sessions_only && IsSessionProfile(resource.profile) &&
            ((resource.kind == ComputeKind::kCustom && !IsOperatorProfile(resource.profile)) ||
             !HasConsistentSessionMode(resource))) {
            return Status::Error(StatusCode::kInvalidArgument, "compute session profile and device mode disagree");
        }
        const auto identity = PhysicalIdentity(resource);
        if (identity && !devices.insert(*identity).second) {
            return Status::Error(StatusCode::kInvalidArgument, "duplicate physical device within a node");
        }
        if (node.compute_sessions_only && IsSessionProfile(resource.profile) && !IsReferenceProfile(resource.profile) &&
            resource.kind != ComputeKind::kCpu && !identity) {
            return Status::Error(StatusCode::kInvalidArgument, "physical accelerator session requires a device identity");
        }
        if (!IsBoundedIdentifier(resource.profile) ||
            TierRank(resource.tier) == 0) {
            return Status::Error(StatusCode::kInvalidArgument, "compute resource profile and tier are required");
        }
        if (!ConsumeBytes(resource.resource_id.size(),
                          control_limits::kMaximumNodeDescriptorBytes,
                          &descriptor_bytes) ||
            !ConsumeBytes(resource.custom_kind.size(),
                          control_limits::kMaximumNodeDescriptorBytes,
                          &descriptor_bytes) ||
            !ConsumeText(resource.vendor,
                         control_limits::kMaximumVendorBytes,
                         control_limits::kMaximumNodeDescriptorBytes,
                         &descriptor_bytes) ||
            !ConsumeText(resource.model, control_limits::kMaximumModelBytes,
                         control_limits::kMaximumNodeDescriptorBytes,
                         &descriptor_bytes) ||
            !ConsumeBytes(resource.profile.size(),
                          control_limits::kMaximumNodeDescriptorBytes,
                          &descriptor_bytes) ||
            !ConsumeLabels(resource.labels,
                           control_limits::kMaximumNodeDescriptorBytes,
                           &descriptor_bytes)) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "compute resource metadata exceeds its field or node budget");
        }
        if (resource.capacity.utilization_percent == 0 || resource.capacity.utilization_percent > 100) {
            return Status::Error(StatusCode::kInvalidArgument, "compute scheduling-share capacity must be between 1 and 100");
        }
    }

    std::set<std::string> channel_ids;
    for (const auto &channel : node.network_channels) {
        if (!IsBoundedIdentifier(channel.channel_id) ||
            !IsBoundedIdentifier(channel.fabric_id)) {
            return Status::Error(StatusCode::kInvalidArgument, "network channel_id and fabric_id are required");
        }
        if (!IsValidNetworkKind(channel.kind) ||
            (channel.kind == NetworkKind::kCustom &&
             !IsBoundedIdentifier(channel.custom_kind)) ||
            (channel.kind != NetworkKind::kCustom && !channel.custom_kind.empty())) {
            return Status::Error(StatusCode::kInvalidArgument, "network channel kind is invalid");
        }
        if (!channel_ids.insert(channel.channel_id).second) {
            return Status::Error(StatusCode::kInvalidArgument, "network channel_id must be unique within a node");
        }
        if (!ConsumeBytes(channel.channel_id.size(),
                          control_limits::kMaximumNodeDescriptorBytes,
                          &descriptor_bytes) ||
            !ConsumeBytes(channel.custom_kind.size(),
                          control_limits::kMaximumNodeDescriptorBytes,
                          &descriptor_bytes) ||
            !ConsumeBytes(channel.fabric_id.size(),
                          control_limits::kMaximumNodeDescriptorBytes,
                          &descriptor_bytes) ||
            !ConsumeLabels(channel.labels,
                           control_limits::kMaximumNodeDescriptorBytes,
                           &descriptor_bytes)) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "network channel metadata exceeds its field or node budget");
        }
        if (channel.bandwidth_mbps == 0 || channel.latency_us == 0) {
            return Status::Error(StatusCode::kInvalidArgument, "network channel bandwidth and latency must be positive");
        }
    }
    return Status::Ok();
}

static bool ValidSessionSlot(const TaskSpec &task) {
    const auto &slot = task.compute_resources.front();
    const bool by_operator = RequestsOperator(slot);
    if (slot.count != 1 || (slot.kind == ComputeKind::kCustom && !by_operator)) {
        return false;
    }
    const bool native = slot.kind == ComputeKind::kCpu || slot.kind == ComputeKind::kGpu;
    if (!by_operator && !IsSessionProfile(slot.profile)) {
        // Preserve exclusive legacy CPU/GPU sessions. They cannot target a
        // reference device, even using an empty profile as a wildcard.
        return native && slot.utilization_percent == 100;
    }
    if (IsReferenceProfile(slot.profile)) {
        const auto simulation = slot.required_labels.find("simulated");
        if (native || simulation == slot.required_labels.end() || simulation->second != "true") {
            return false;
        }
    }
    return slot.compute_units == 1 && slot.memory_bytes == compute::kSessionBytes &&
           task.cpu_core_count == 1 && task.memory_bytes == compute::kHostBytes;
}

static Status ValidateExecution(const TaskSpec &task) {
    if (!task.process.compute_session_digest.empty()) {
        if (task.process.compute_session_digest.size() != 32 ||
            !task.process.argv.empty() || !task.process.environment.empty() ||
            !task.process.working_directory.empty() ||
            task.compute_resources.size() != 1 || !ValidSessionSlot(task)) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "compute sessions require a 32-byte digest, one valid compute slot and no executable");
        }
        return Status::Ok();
    }
    if (task.process.argv.empty() ||
        task.process.argv.size() > control_limits::kMaximumArguments ||
        task.process.environment.size() >
            control_limits::kMaximumEnvironmentEntries) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "process argv and environment exceed their allowed counts");
    }
    std::size_t process_bytes = task.process.working_directory.size();
    for (const auto &argument : task.process.argv) {
        if (argument.size() > control_limits::kMaximumArgumentBytes ||
            argument.find('\0') != std::string::npos) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "process arguments must be bounded and contain no NUL bytes");
        }
        process_bytes += argument.size();
    }
    if (task.process.argv.front().empty() || task.process.argv.front().front() != '/') {
        return Status::Error(StatusCode::kInvalidArgument,
                             "process executable must be an absolute path");
    }
    if (task.process.working_directory.empty() ||
        task.process.working_directory.front() != '/' ||
        task.process.working_directory.size() >
            control_limits::kMaximumArgumentBytes ||
        task.process.working_directory.find('\0') != std::string::npos) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "process working directory must be a bounded absolute path");
    }
    for (const auto &[key, value] : task.process.environment) {
        if (key.empty() ||
            key.size() > control_limits::kMaximumEnvironmentKeyBytes ||
            key.find('=') != std::string::npos ||
            key.find('\0') != std::string::npos ||
            value.size() > control_limits::kMaximumEnvironmentValueBytes ||
            value.find('\0') != std::string::npos) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "process environment contains an invalid key or value");
        }
        process_bytes += key.size() + value.size();
    }
    if (process_bytes > control_limits::kMaximumProcessBytes) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "process specification exceeds 65536 bytes");
    }
    return Status::Ok();
}

Status ResourceController::ValidateTask(const TaskSpec &task) {
    if (task.compute_idle_only && (task.process.compute_session_digest.empty() || task.compute_queue_seconds != 0)) {
        return Status::Error(StatusCode::kInvalidArgument, "idle-only admission requires a compute session without a queue wait");
    }
    if (task.compute_priority > compute::kMaxAdmissionPriority ||
        (task.compute_priority != 0 && task.process.compute_session_digest.empty())) {
        return Status::Error(StatusCode::kInvalidArgument, "priority 1..9 is only available for compute sessions");
    }
    if (task.compute_queue_seconds > compute::kMaxQueueSeconds ||
        (task.compute_queue_seconds != 0 && task.process.compute_session_digest.empty())) {
        return Status::Error(StatusCode::kInvalidArgument, "queue wait 1..300 seconds is only available for compute sessions");
    }
    if (!IsBoundedIdentifier(task.task_id)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task_id must contain 1 to 255 bytes");
    }
    auto execution = ValidateExecution(task);
    if (!execution.ok()) {
        return execution;
    }
    const bool has_accelerator = std::any_of(
        task.compute_resources.begin(), task.compute_resources.end(),
        [](const auto &request) { return request.kind != ComputeKind::kCpu; });
    if (task.cpu_utilization_percent > 100 ||
        (task.cpu_core_count == 0 && task.cpu_utilization_percent != 0)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "CPU utilization requires allocated CPU cores and a percentage from 1 through 100");
    }
    const bool has_cpu_device = std::any_of(
        task.compute_resources.begin(), task.compute_resources.end(),
        [](const auto &request) { return request.kind == ComputeKind::kCpu; });
    if ((task.cpu_core_count == 0) != (task.memory_bytes == 0) ||
        task.cpu_core_count > control_limits::kMaximumCpuCoreIds ||
        (task.cpu_core_count == 0 && (!has_accelerator || has_cpu_device))) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "request CPU and host memory together, or accelerator resources without host limits");
    }

    if (task.compute_resources.size() >
        control_limits::kMaximumComputeRequirementsPerTask) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "task compute requirements exceed their allowed count");
    }
    std::size_t resource_bytes = task.task_id.size();

    for (const auto &resource : task.compute_resources) {
        if (!IsValidComputeKind(resource.kind) ||
            (resource.kind == ComputeKind::kCustom &&
             !IsBoundedIdentifier(resource.custom_kind)) ||
            (resource.kind != ComputeKind::kCustom && !resource.custom_kind.empty())) {
            return Status::Error(StatusCode::kInvalidArgument, "compute requirement kind is invalid");
        }
        if (resource.count == 0) {
            return Status::Error(StatusCode::kInvalidArgument, "compute requirement count must be positive");
        }
        if (!IsBoundedOptionalIdentifier(resource.profile) ||
            (resource.minimum_tier.has_value() &&
             TierRank(*resource.minimum_tier) == 0)) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "compute profile must not exceed 255 bytes and minimum tier must be valid");
        }
        if (!ConsumeBytes(resource.custom_kind.size(),
                          control_limits::kMaximumTaskResourceBytes,
                          &resource_bytes) ||
            !ConsumeBytes(resource.profile.size(),
                          control_limits::kMaximumTaskResourceBytes,
                          &resource_bytes) ||
            !ConsumeLabels(resource.required_labels,
                           control_limits::kMaximumTaskResourceBytes,
                           &resource_bytes)) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "compute requirement metadata exceeds its field or task budget");
        }
        if (resource.utilization_percent == 0 || resource.utilization_percent > 100) {
            return Status::Error(StatusCode::kInvalidArgument, "compute scheduling share must be between 1 and 100");
        }
    }

    if (task.network.has_value()) {
        const auto &network = *task.network;
        if (network.kind.has_value() &&
            (!IsValidNetworkKind(*network.kind) ||
             (*network.kind == NetworkKind::kCustom &&
              !IsBoundedIdentifier(network.custom_kind)) ||
             (*network.kind != NetworkKind::kCustom && !network.custom_kind.empty()))) {
            return Status::Error(StatusCode::kInvalidArgument, "network requirement kind is invalid");
        }
        if ((!network.kind.has_value() && !network.custom_kind.empty()) ||
            !IsBoundedOptionalIdentifier(network.fabric_id)) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "network kind and fabric identifier are invalid");
        }
        if (!ConsumeBytes(network.custom_kind.size(),
                          control_limits::kMaximumTaskResourceBytes,
                          &resource_bytes) ||
            !ConsumeBytes(network.fabric_id.size(),
                          control_limits::kMaximumTaskResourceBytes,
                          &resource_bytes) ||
            !ConsumeLabels(network.required_labels,
                           control_limits::kMaximumTaskResourceBytes,
                           &resource_bytes)) {
            return Status::Error(
                StatusCode::kInvalidArgument,
                "network requirement metadata exceeds its field or task budget");
        }
        if (network.bandwidth_mbps == 0) {
            return Status::Error(StatusCode::kInvalidArgument, "network bandwidth must be positive");
        }
    }
    return Status::Ok();
}

bool ResourceController::HasActiveAllocations(const NodeRecord &node) {
    if (!node.allocated_cpu_cores.empty() || node.used_memory_bytes != 0) {
        return true;
    }
    const bool compute_in_use = std::any_of(node.compute_resources.begin(), node.compute_resources.end(),
                                            [](const auto &entry) {
                                                const auto &used = entry.second.used;
                                                return used.memory_bytes != 0 || used.compute_units != 0 ||
                                                       used.utilization_percent != 0;
                                            });
    const bool network_in_use = std::any_of(node.network_channels.begin(), node.network_channels.end(),
                                            [](const auto &entry) {
                                                return entry.second.used_bandwidth_mbps != 0;
                                            });
    return compute_in_use || network_in_use;
}

bool ResourceController::IsTerminal(TaskState state) {
    return state == TaskState::kSucceeded || state == TaskState::kFailed || state == TaskState::kCanceled || state == TaskState::kExpired;
}

bool ResourceController::CanReportTransition(TaskStateTransition transition) {
    if (transition.from == TaskState::kAllocated) {
        return transition.to == TaskState::kRunning ||
               transition.to == TaskState::kSucceeded ||
               transition.to == TaskState::kFailed ||
               transition.to == TaskState::kCanceled;
    }
    if (transition.from == TaskState::kRunning) {
        return transition.to == TaskState::kSucceeded ||
               transition.to == TaskState::kFailed ||
               transition.to == TaskState::kCanceled;
    }
    if (transition.from == TaskState::kCanceling) {
        return transition.to == TaskState::kCanceled;
    }
    return false;
}

Status ResourceController::CheckDeviceOwnershipLocked(const NodeDescriptor &node) const {
    std::set<DeviceKey> requested;
    for (const auto &resource : node.compute_resources) {
        if (const auto identity = PhysicalIdentity(resource)) {
            requested.insert(*identity);
        }
    }
    if (requested.empty()) {
        return Status::Ok();
    }
    for (const auto &[id, owner] : nodes_) {
        if (id == node.node_id ||
            (owner.health == NodeHealth::kStale && !HasActiveAllocations(owner))) {
            continue;
        }
        for (const auto &resource : owner.descriptor.compute_resources) {
            const auto identity = PhysicalIdentity(resource);
            if (identity && requested.count(*identity) != 0) {
                return Status::Error(StatusCode::kFailedPrecondition, "physical device already owned by node " + id);
            }
        }
    }
    return Status::Ok();
}

Status ResourceController::RegisterNode(
    const NodeDescriptor &node, const std::string &agent_instance_id,
    std::uint64_t heartbeat_generation, TimePoint now,
    std::string workload_health_error,
    std::vector<resource::ComputeResourceStatus> device_status) {
    Status validation =
        ValidateNode(node, agent_instance_id, heartbeat_generation);
    if (!validation.ok()) {
        return validation;
    }
    validation = ValidateDeviceStatus(node, device_status);
    if (!validation.ok()) {
        return validation;
    }
    if (!IsBoundedDiagnostic(workload_health_error)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "workload health diagnostic exceeds 16384 bytes");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto ownership = CheckDeviceOwnershipLocked(node);
    if (!ownership.ok()) {
        return ownership;
    }
    auto existing = nodes_.find(node.node_id);
    if (existing != nodes_.end()) {
        NodeRecord &record = existing->second;
        const bool same_instance = record.agent_instance_id == agent_instance_id;
        if (record.compute_retired && same_instance) {
            return Status::Error(StatusCode::kFailedPrecondition, "compute instance already retired");
        }
        if (same_instance && heartbeat_generation < record.heartbeat_generation) {
            return Status::Error(StatusCode::kFailedPrecondition, "heartbeat generation moved backwards");
        }
        if (!same_instance && record.health == NodeHealth::kHealthy) {
            return Status::Error(StatusCode::kFailedPrecondition,
                                 "node is owned by another healthy agent instance");
        }
        const bool same_inventory = NodeInventoryEqual(record.descriptor, node);
        if (HasActiveAllocations(record) && (!same_instance || !same_inventory)) {
            return Status::Error(StatusCode::kFailedPrecondition,
                                 "node inventory cannot change while allocations are active");
        }

        if (!same_inventory) {
            record.descriptor = node;
            record.compute_resources.clear();
            record.network_channels.clear();
            for (const auto &resource : node.compute_resources) {
                record.compute_resources.emplace(resource.resource_id, ComputeResourceRecord{resource, {}});
            }
            for (const auto &channel : node.network_channels) {
                record.network_channels.emplace(channel.channel_id, NetworkChannelRecord{channel, 0});
            }
        }
        record.descriptor.accepts_tasks = node.accepts_tasks;
        record.compute_retired = false;
        if (!node.compute_sessions_only) {
            record.compute_drain_requested = false;
        }
        record.agent_instance_id = agent_instance_id;
        record.heartbeat_generation = heartbeat_generation;
        record.last_heartbeat = now;
        record.health = NodeHealth::kHealthy;
        record.workload_health_error = std::move(workload_health_error);
        record.device_status = std::move(device_status);
        return Status::Ok();
    }

    NodeRecord record;
    record.descriptor = node;
    record.agent_instance_id = agent_instance_id;
    record.heartbeat_generation = heartbeat_generation;
    record.last_heartbeat = now;
    record.workload_health_error = std::move(workload_health_error);
    record.device_status = std::move(device_status);
    for (const auto &resource : node.compute_resources) {
        record.compute_resources.emplace(resource.resource_id, ComputeResourceRecord{resource, {}});
    }
    for (const auto &channel : node.network_channels) {
        record.network_channels.emplace(channel.channel_id, NetworkChannelRecord{channel, 0});
    }
    nodes_.emplace(node.node_id, std::move(record));
    return Status::Ok();
}

Status ResourceController::Heartbeat(
    const std::string &node_id, const std::string &agent_instance_id,
    std::uint64_t heartbeat_generation, TimePoint now,
    std::optional<bool> accepts_tasks, std::string workload_health_error,
    std::vector<resource::ComputeResourceStatus> device_status) {
    if (!IsBoundedIdentifier(node_id) ||
        !IsBoundedIdentifier(agent_instance_id) ||
        heartbeat_generation == 0) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "node_id, agent_instance_id, and heartbeat generation are required");
    }
    if (!IsBoundedDiagnostic(workload_health_error)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "workload health diagnostic exceeds 16384 bytes");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto node = nodes_.find(node_id);
    if (node == nodes_.end()) {
        return Status::Error(StatusCode::kNotFound, "node is not registered");
    }
    if (agent_instance_id != node->second.agent_instance_id || node->second.compute_retired) {
        return Status::Error(StatusCode::kFailedPrecondition,
                             "heartbeat belongs to a different or retired agent instance");
    }
    if (heartbeat_generation < node->second.heartbeat_generation) {
        return Status::Error(StatusCode::kFailedPrecondition, "heartbeat generation moved backwards");
    }

    // A stale node may have lost its physical devices to a new owner.
    if (node->second.health == NodeHealth::kStale) {
        auto ownership = CheckDeviceOwnershipLocked(node->second.descriptor);
        if (!ownership.ok()) {
            return ownership;
        }
    }
    Status validation = ValidateDeviceStatus(node->second.descriptor, device_status);
    if (!validation.ok()) {
        return validation;
    }

    node->second.heartbeat_generation = heartbeat_generation;
    node->second.last_heartbeat = now;
    node->second.health = NodeHealth::kHealthy;
    node->second.device_status = std::move(device_status);
    if (accepts_tasks.has_value()) {
        node->second.descriptor.accepts_tasks = *accepts_tasks;
        node->second.workload_health_error = std::move(workload_health_error);
    }
    return Status::Ok();
}

ComputeAdmissionResult ResourceController::ComputeAdmission(const std::string &node_id, std::optional<bool> drain) {
    if (!IsBoundedIdentifier(node_id)) {
        return {Status::Error(StatusCode::kInvalidArgument, "a bounded node ID is required"), {}, false};
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto node = nodes_.find(node_id);
    if (node == nodes_.end()) {
        return {Status::Error(StatusCode::kNotFound, "node is not registered"), {}, false};
    }
    auto &record = node->second;
    if (!record.descriptor.compute_sessions_only) {
        return {Status::Error(StatusCode::kFailedPrecondition, "expected a dedicated compute node"), {}, false};
    }
    if (drain.has_value()) {
        record.compute_drain_requested = *drain;
    }
    return {Status::Ok(), MakeNodeSnapshot(record), !HasActiveAllocations(record)};
}

Status ResourceController::RetireComputeNode(const std::string &node_id,
                                             const std::string &agent_instance_id,
                                             std::uint64_t heartbeat_generation, TimePoint now) {
    if (!IsBoundedIdentifier(node_id) || !IsBoundedIdentifier(agent_instance_id) || heartbeat_generation == 0) {
        return Status::Error(StatusCode::kInvalidArgument, "invalid compute retirement identity or generation");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto node = nodes_.find(node_id);
    if (node == nodes_.end()) {
        return Status::Error(StatusCode::kNotFound, "node is not registered");
    }
    auto &record = node->second;
    if (!record.descriptor.compute_sessions_only || record.agent_instance_id != agent_instance_id) {
        return Status::Error(StatusCode::kFailedPrecondition, "not the owning compute instance");
    }
    if (record.compute_retired && heartbeat_generation == record.heartbeat_generation) {
        return Status::Ok();
    }
    if (record.compute_retired || heartbeat_generation <= record.heartbeat_generation) {
        return Status::Error(StatusCode::kFailedPrecondition, "invalid final heartbeat generation");
    }

    // The Agent has already stopped execution. Close all reservations under
    // the same lock that gates new placement and replacement registration.
    record.compute_retired = true;
    record.heartbeat_generation = heartbeat_generation;
    record.last_heartbeat = now;
    record.health = NodeHealth::kStale;
    record.descriptor.accepts_tasks = false;
    record.workload_health_error = "compute Agent stopped";
    for (auto &[id, task] : tasks_) {
        (void)id;
        if (!task.allocation || task.allocation->node_id != node_id) {
            continue;
        }
        if (task.allocation->lease.expires_at <= now) {
            FinishTask(&task, TaskState::kExpired, "allocation lease expired before compute Agent stopped");
        } else if (task.state == TaskState::kCanceling) {
            FinishTask(&task, TaskState::kCanceled, "compute Agent stopped during cancellation");
        } else {
            FinishTask(&task, TaskState::kFailed, "compute Agent stopped before session release");
        }
    }
    return Status::Ok();
}

Status ResourceController::ValidateAgentSession(const std::string &node_id,
                                                const std::string &agent_instance_id) const {
    if (!IsBoundedIdentifier(node_id) ||
        !IsBoundedIdentifier(agent_instance_id)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "node_id and agent_instance_id are required");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto node = nodes_.find(node_id);
    if (node == nodes_.end()) {
        return Status::Error(StatusCode::kNotFound, "node is not registered");
    }
    if (node->second.agent_instance_id != agent_instance_id) {
        return Status::Error(StatusCode::kFailedPrecondition,
                             "node command request belongs to a different agent instance");
    }
    if (node->second.health != NodeHealth::kHealthy) {
        return Status::Error(StatusCode::kFailedPrecondition,
                             "stale node cannot poll commands");
    }
    return Status::Ok();
}

std::size_t ResourceController::MarkStaleNodes(TimePoint now, std::chrono::milliseconds heartbeat_timeout) {
    if (heartbeat_timeout <= std::chrono::milliseconds::zero()) {
        return 0;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t stale_count = 0;
    for (auto &[node_id, node] : nodes_) {
        (void)node_id;
        if (node.health == NodeHealth::kHealthy && now - node.last_heartbeat >= heartbeat_timeout) {
            node.health = NodeHealth::kStale;
            ++stale_count;
        }
    }
    return stale_count;
}

Status ResourceController::SubmitTask(
    const TaskSpec &task, std::chrono::milliseconds lease_duration, TimePoint submitted_at) {
    Status validation = ValidateTask(task);
    if (!validation.ok()) {
        return validation;
    }

    if (lease_duration <= std::chrono::milliseconds::zero()) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task lease duration must be positive");
    }
    if (!task.process.compute_session_digest.empty() && lease_duration > compute::kMaxSessionLease) {
        return Status::Error(StatusCode::kInvalidArgument, "compute session lease exceeds 60 seconds");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (tasks_.find(task.task_id) != tasks_.end()) {
        return Status::Error(StatusCode::kAlreadyExists, "task is already submitted");
    }
    TaskRecord record;
    record.spec = task;
    record.lease_duration = lease_duration;
    if (!task.process.compute_session_digest.empty()) {
        const auto wait = task.compute_queue_seconds == 0
                              ? compute::kAcquisitionTimeout
                              : std::chrono::seconds(task.compute_queue_seconds);
        record.queue_limit = submitted_at + wait;
        record.queue_deadline = std::min(record.queue_limit, submitted_at + compute::kAcquisitionTimeout);
        pending_sessions_.insert(task.task_id);
    }
    tasks_.emplace(task.task_id, std::move(record));
    return Status::Ok();
}

bool ResourceController::TryCreateAllocation(const NodeRecord &node, const TaskSpec &task, Allocation *allocation) const {
    if (node.health != NodeHealth::kHealthy || !node.AcceptsTasks() ||
        node.descriptor.compute_sessions_only != !task.process.compute_session_digest.empty() ||
        allocation == nullptr) {
        return false;
    }
    if (task.cpu_core_count == 0 && node.descriptor.execution_model_version == 0) {
        return false;
    }
    if (task.cpu_core_count != 0 && node.descriptor.execution_model_version == 1 &&
        !std::any_of(node.descriptor.compute_resources.begin(),
                     node.descriptor.compute_resources.end(), [&node](const auto &device) {
                         return device.kind == ComputeKind::kCpu &&
                                DeviceAcceptsTasks(node.descriptor, node.device_status,
                                                   device.resource_id);
                     })) {
        return false;
    }
    if (node.allocated_cpu_cores.size() > node.descriptor.cpu_core_count ||
        task.cpu_core_count > node.descriptor.cpu_core_count - static_cast<std::uint32_t>(node.allocated_cpu_cores.size())) {
        return false;
    }
    if (WouldExceed(node.descriptor.memory_bytes, node.used_memory_bytes, task.memory_bytes)) {
        return false;
    }

    Allocation candidate;
    candidate.task_id = task.task_id;
    candidate.node_id = node.descriptor.node_id;
    candidate.memory_bytes = task.memory_bytes;
    candidate.cpu_utilization_percent = task.cpu_utilization_percent;
    if (task.cpu_utilization_percent > 0 && task.cpu_utilization_percent < 100) {
        const bool supported = std::any_of(
            node.descriptor.compute_resources.begin(), node.descriptor.compute_resources.end(),
            [](const auto &device) {
                const auto label = device.labels.find("drex.control.cpu-utilization");
                return device.kind == ComputeKind::kCpu && label != device.labels.end() &&
                       label->second == "cpu.max";
            });
        if (!supported) {
            return false;
        }
    }

    candidate.cpu_core_ids.reserve(task.cpu_core_count);
    const auto select_core = [&candidate, &node, &task](std::uint32_t core) {
        if (candidate.cpu_core_ids.size() >= task.cpu_core_count) {
            return false;
        }
        if (node.allocated_cpu_cores.find(core) ==
            node.allocated_cpu_cores.end()) {
            candidate.cpu_core_ids.push_back(core);
        }
        return candidate.cpu_core_ids.size() < task.cpu_core_count;
    };
    if (node.descriptor.cpu_core_ids.empty()) {
        for (std::uint32_t core = 0; core < node.descriptor.cpu_core_count;
             ++core) {
            if (!select_core(core)) {
                break;
            }
        }
    } else {
        for (const std::uint32_t core : node.descriptor.cpu_core_ids) {
            if (!select_core(core)) {
                break;
            }
        }
    }

    std::set<std::string> selected_resources;
    for (const auto &requirement : task.compute_resources) {
        std::uint32_t selected_count = 0;
        for (const auto &[resource_id, resource] : node.compute_resources) {
            if (selected_resources.find(resource_id) != selected_resources.end() ||
                !DeviceAcceptsTasks(node.descriptor, node.device_status, resource_id) ||
                (task.compute_idle_only && resource.used.compute_units != 0) ||
                (node.descriptor.compute_sessions_only && !MatchesSessionMode(resource.descriptor, requirement)) ||
                !MatchesComputeResource(resource.descriptor, resource.used, requirement)) {
                continue;
            }
            candidate.compute_resources.push_back(ComputeAllocation{resource_id,
                                                                    resource.descriptor.kind,
                                                                    resource.descriptor.custom_kind,
                                                                    resource.descriptor.profile,
                                                                    resource.descriptor.tier,
                                                                    requirement.memory_bytes,
                                                                    requirement.compute_units,
                                                                    requirement.utilization_percent});
            selected_resources.insert(resource_id);
            ++selected_count;
            if (selected_count == requirement.count) {
                break;
            }
        }
        if (selected_count != requirement.count) {
            return false;
        }
    }

    if (task.network.has_value()) {
        for (const auto &[channel_id, channel] : node.network_channels) {
            if (!MatchesNetworkChannel(channel.descriptor, channel.used_bandwidth_mbps, *task.network)) {
                continue;
            }
            candidate.network = NetworkAllocation{channel_id,
                                                  channel.descriptor.kind,
                                                  channel.descriptor.custom_kind,
                                                  channel.descriptor.fabric_id,
                                                  task.network->bandwidth_mbps};
            break;
        }
        if (!candidate.network.has_value()) {
            return false;
        }
    }

    *allocation = std::move(candidate);
    return true;
}

void ResourceController::ReserveAllocation(NodeRecord *node, const Allocation &allocation) {
    for (const std::uint32_t core : allocation.cpu_core_ids) {
        node->allocated_cpu_cores.insert(core);
    }
    node->used_memory_bytes += allocation.memory_bytes;
    for (const auto &allocation_resource : allocation.compute_resources) {
        auto &resource = node->compute_resources.at(allocation_resource.resource_id);
        resource.used.memory_bytes += allocation_resource.memory_bytes;
        resource.used.compute_units += allocation_resource.compute_units;
        resource.used.utilization_percent += allocation_resource.utilization_percent;
    }
    if (allocation.network.has_value()) {
        node->network_channels.at(allocation.network->channel_id).used_bandwidth_mbps += allocation.network->bandwidth_mbps;
    }
}

bool ResourceController::HasPriorClaimLocked(const NodeRecord &node, const TaskRecord &request, TimePoint now) const {
    if (!request.claim_until) {
        return false;
    }
    for (const auto &id : pending_sessions_) {
        const auto &other = tasks_.at(id);
        if (!other.claim_until || *other.claim_until <= now) {
            continue;
        }
        // Opportunistic admissions never jump ahead of regular claims,
        // even when the job that is borrowing has a higher priority.
        if (other.spec.compute_idle_only != request.spec.compute_idle_only) {
            if (other.spec.compute_idle_only) {
                continue;
            }
        } else if (other.spec.compute_priority < request.spec.compute_priority ||
                   (other.spec.compute_priority == request.spec.compute_priority && other.claim_order >= request.claim_order)) {
            continue;
        }
        // Protect partial releases only during a planned handoff. Without
        // this, lower-priority work could take the first volunteer's share.
        if (other.handoff && other.handoff->node_id == node.descriptor.node_id && other.handoff->until > now &&
            other.spec.compute_resources.front().kind == request.spec.compute_resources.front().kind &&
            other.spec.compute_resources.front().profile == request.spec.compute_resources.front().profile) {
            return true;
        }
        // An unavailable tier, an incompatible mode or a weight that does
        // not fit must not block another client from using this device.
        Allocation proposal;
        if (TryCreateAllocation(node, other.spec, &proposal)) {
            return true;
        }
    }
    return false;
}

AllocationResult ResourceController::Allocate(const std::string &task_id, std::chrono::milliseconds lease_duration, TimePoint now) {
    if (!IsBoundedIdentifier(task_id) ||
        lease_duration <= std::chrono::milliseconds::zero()) {
        return {Status::Error(StatusCode::kInvalidArgument, "task_id and a positive lease duration are required"), std::nullopt};
    }

    TaskSpec task_spec;
    std::shared_ptr<const PlacementPolicy> placement_policy;
    std::string scan_end_node_id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto task = tasks_.find(task_id);
        if (task == tasks_.end()) {
            return {Status::Error(StatusCode::kNotFound,
                                  "task is not submitted"),
                    std::nullopt};
        }
        if (task->second.state != TaskState::kPending) {
            return {Status::Error(StatusCode::kFailedPrecondition,
                                  "only a pending task can be allocated"),
                    std::nullopt};
        }
        if (now >= task->second.queue_deadline.value_or(TimePoint::max())) {
            const auto message = AcquisitionTimeout(task->second.status_message);
            FinishTask(&task->second, TaskState::kExpired, message);
            return {Status::Error(StatusCode::kFailedPrecondition, message),
                    std::nullopt};
        }
        auto &record = task->second;
        if (record.queue_deadline) {
            // Long waits require an active claimant. Retried allocation
            // attempts extend only the idle deadline, never the total limit.
            record.queue_deadline = std::min(record.queue_limit, now + compute::kAcquisitionTimeout);
            // Only a client attempting to acquire a slot can keep a place
            // in line. Neither status lookups nor reconciliation do so.
            if (!record.claim_until || *record.claim_until <= now) {
                record.claim_order = next_claim_order_++;
                record.handoff.reset();
            }
            record.claim_until = std::min(*record.queue_deadline, now + compute::kClaimWindow);
        }
        task_spec = record.spec;
        placement_policy = placement_policy_;
        if (!nodes_.empty()) {
            scan_end_node_id = nodes_.rbegin()->first;
        }
    }

    std::optional<PlacementCandidate> selected_candidate;
    const bool session = !task_spec.process.compute_session_digest.empty();
    auto match = SessionMatch::kNone;
    std::string after_node_id;
    bool scan_complete = scan_end_node_id.empty();
    while (!scan_complete) {
        PlacementCandidate candidate;
        bool feasible = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto task = tasks_.find(task_id);
            if (task == tasks_.end()) {
                return {Status::Error(StatusCode::kNotFound,
                                      "task is not submitted"),
                        std::nullopt};
            }
            if (task->second.state != TaskState::kPending) {
                return {Status::Error(
                            StatusCode::kFailedPrecondition,
                            "only a pending task can be allocated"),
                        std::nullopt};
            }

            auto node = after_node_id.empty()
                            ? nodes_.begin()
                            : nodes_.upper_bound(after_node_id);
            while (node != nodes_.end() &&
                   node->first <= scan_end_node_id) {
                after_node_id = node->first;
                Allocation proposed_allocation;
                if (TryCreateAllocation(node->second, task_spec, &proposed_allocation) &&
                    !HasPriorClaimLocked(node->second, task->second, now)) {
                    candidate = PlacementCandidate{
                        MakeNodeSnapshot(node->second),
                        std::move(proposed_allocation)};
                    feasible = true;
                    break;
                }
                const auto &record = node->second;
                if (session && match != SessionMatch::kCompatible && record.health == NodeHealth::kHealthy &&
                    record.AcceptsTasks() && record.descriptor.compute_sessions_only) {
                    for (const auto &slot : record.descriptor.compute_resources) {
                        match = std::max(match, MatchDepth(slot, task_spec.compute_resources.front()));
                    }
                }
                ++node;
            }
            scan_complete = node == nodes_.end() ||
                            after_node_id >= scan_end_node_id;
        }

        if (!feasible) {
            continue;
        }
        PlacementDecision decision{PlacementDecision::kKeepCurrent};
        try {
            decision = placement_policy->Consider(
                task_spec, candidate,
                selected_candidate.has_value() ? &*selected_candidate
                                               : nullptr);
        } catch (...) {
            return {Status::Error(
                        StatusCode::kFailedPrecondition,
                        "placement policy threw while considering a node"),
                    std::nullopt};
        }
        if (decision == PlacementDecision::kSelectCandidate ||
            decision == PlacementDecision::kSelectCandidateAndStop) {
            selected_candidate = std::move(candidate);
        }
        if (decision == PlacementDecision::kKeepCurrentAndStop ||
            decision == PlacementDecision::kSelectCandidateAndStop) {
            break;
        }
    }
    if (!selected_candidate.has_value()) {
        if (session) {
            const auto reason = WaitingFor(match, task_spec.compute_resources.front());
            std::lock_guard<std::mutex> lock(mutex_);
            const auto task = tasks_.find(task_id);
            if (task != tasks_.end() && task->second.state == TaskState::kPending) {
                task->second.status_message = reason;
            }
        }
        return {Status::Error(StatusCode::kResourceExhausted,
                              "no healthy node satisfies the task requirements"),
                std::nullopt};
    }

    const std::string selected_node_id =
        selected_candidate->node.descriptor.node_id;
    std::lock_guard<std::mutex> lock(mutex_);
    auto task = tasks_.find(task_id);
    if (task == tasks_.end()) {
        return {Status::Error(StatusCode::kNotFound,
                              "task is not submitted"),
                std::nullopt};
    }
    if (task->second.state != TaskState::kPending) {
        return {Status::Error(StatusCode::kFailedPrecondition,
                              "only a pending task can be allocated"),
                std::nullopt};
    }
    auto selected_node = nodes_.find(selected_node_id);
    Allocation allocation;
    if (selected_node == nodes_.end() ||
        !TryCreateAllocation(selected_node->second, task->second.spec, &allocation) ||
        HasPriorClaimLocked(selected_node->second, task->second, now)) {
        return {Status::Error(
                    StatusCode::kResourceExhausted,
                    "selected node changed before its allocation was reserved"),
                std::nullopt};
    }
    NodeRecord &node = selected_node->second;
    const std::uint64_t generation = next_allocation_generation_++;
    allocation.allocation_id = "allocation-" + std::to_string(generation);
    allocation.lease.lease_id = "lease-" + std::to_string(generation);
    allocation.lease.generation = generation;
    allocation.lease.expires_at = now + lease_duration;
    allocation.compute_session = !task->second.spec.process.compute_session_digest.empty();
    ReserveAllocation(&node, allocation);

    task->second.state = TaskState::kAllocated;
    pending_sessions_.erase(task_id);
    task->second.claim_until.reset();
    task->second.handoff.reset();
    task->second.queue_deadline.reset();
    task->second.allocation = allocation;
    task->second.last_allocation_generation = generation;
    task->second.status_message.clear();
    return {Status::Ok(), std::move(allocation)};
}

void ResourceController::SupersedePendingComputeShareUpdate(
    TaskRecord *task, std::string message) {
    if (!task->compute_share_update.has_value() ||
        task->compute_share_update->state !=
            TaskComputeShareUpdateState::kPending) {
        return;
    }
    task->compute_share_update->state =
        TaskComputeShareUpdateState::kSuperseded;
    task->compute_share_update->message = std::move(message);
}

void ResourceController::UnreserveAllocation(NodeRecord &node, const Allocation &allocation,
                                             const std::optional<TaskComputeShareUpdate> &share) {
    for (const std::uint32_t core : allocation.cpu_core_ids) {
        node.allocated_cpu_cores.erase(core);
    }
    node.used_memory_bytes -= allocation.memory_bytes;
    for (const auto &allocation_resource : allocation.compute_resources) {
        auto resource = node.compute_resources.find(allocation_resource.resource_id);
        if (resource == node.compute_resources.end()) {
            continue;
        }
        resource->second.used.memory_bytes -= allocation_resource.memory_bytes;
        resource->second.used.compute_units -= allocation_resource.compute_units;
        resource->second.used.utilization_percent -= ReservedShare(allocation_resource, share);
    }
    if (allocation.network.has_value()) {
        auto channel = node.network_channels.find(allocation.network->channel_id);
        if (channel != node.network_channels.end()) {
            channel->second.used_bandwidth_mbps -= allocation.network->bandwidth_mbps;
        }
    }
}

void ResourceController::ReleaseAllocation(TaskRecord *task) {
    if (!task->allocation.has_value()) {
        return;
    }

    const Allocation &allocation = *task->allocation;
    auto node = nodes_.find(allocation.node_id);
    if (node != nodes_.end()) {
        node->second.volunteers.erase(allocation.allocation_id);
        UnreserveAllocation(node->second, allocation, task->compute_share_update);
    }
    task->last_allocation = allocation;
    task->allocation.reset();
    SupersedePendingComputeShareUpdate(
        task, "allocation ended before compute-share update completed");
}

Status ResourceController::FinishTask(TaskRecord *task, TaskState state, std::string message) {
    if (!IsTerminal(state)) {
        return Status::Error(StatusCode::kInvalidArgument, "task finish state must be terminal");
    }
    if (IsTerminal(task->state)) {
        if (task->state == state) {
            return Status::Ok();
        }
        return Status::Error(StatusCode::kFailedPrecondition, "terminal task state cannot change");
    }

    ReleaseAllocation(task);
    pending_sessions_.erase(task->spec.task_id);
    task->queue_deadline.reset();
    task->claim_until.reset();
    task->handoff.reset();
    task->state = state;
    task->status_message = std::move(message);
    terminal_task_order_.push_back(task->spec.task_id);
    return Status::Ok();
}

void ResourceController::PruneTerminalTasks(
    const std::set<std::string> &protected_task_ids) {
    std::lock_guard<std::mutex> lock(mutex_);
    while (terminal_task_order_.size() > max_terminal_tasks_) {
        const auto candidate = std::find_if(
            terminal_task_order_.begin(), terminal_task_order_.end(),
            [&protected_task_ids](const std::string &task_id) {
                return protected_task_ids.find(task_id) ==
                       protected_task_ids.end();
            });
        if (candidate == terminal_task_order_.end()) {
            return;
        }
        const auto task = tasks_.find(*candidate);
        if (task != tasks_.end() && IsTerminal(task->second.state)) {
            tasks_.erase(task);
        }
        terminal_task_order_.erase(candidate);
    }
}

LeaseResult ResourceController::RenewLease(const std::string &task_id, std::uint64_t generation,
                                           std::chrono::milliseconds lease_duration, TimePoint now) {
    if (!IsBoundedIdentifier(task_id) || generation == 0 ||
        lease_duration <= std::chrono::milliseconds::zero()) {
        return {Status::Error(StatusCode::kInvalidArgument, "task_id, generation, and a positive lease duration are required"), std::nullopt};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto task = tasks_.find(task_id);
    if (task == tasks_.end()) {
        return {Status::Error(StatusCode::kNotFound, "task is not submitted"), std::nullopt};
    }
    auto &record = task->second;
    if (!record.allocation.has_value()) {
        return {Status::Error(StatusCode::kFailedPrecondition, "task has no active allocation"), std::nullopt};
    }
    if (record.allocation->lease.generation != generation) {
        return {Status::Error(StatusCode::kFailedPrecondition, "lease generation does not match"), std::nullopt};
    }
    if (now >= record.allocation->lease.expires_at) {
        FinishTask(&record, TaskState::kExpired, "allocation lease expired before renewal");
        return {Status::Error(StatusCode::kFailedPrecondition, "allocation lease has expired"), std::nullopt};
    }

    if (!record.spec.process.compute_session_digest.empty()) {
        return {Status::Error(StatusCode::kFailedPrecondition,
                              "compute sessions cannot use Agent lease renewal"),
                std::nullopt};
    }
    if (record.state == TaskState::kCanceling) {
        return {Status::Error(StatusCode::kFailedPrecondition,
                              "cannot renew a lease while cancellation is pending"),
                std::nullopt};
    }
    record.allocation->lease.expires_at = std::max(
        record.allocation->lease.expires_at, now + lease_duration);
    return {Status::Ok(), record.allocation->lease};
}

Status ResourceController::ReportTaskState(const std::string &task_id, std::uint64_t generation, TaskState state, TimePoint now,
                                           std::string message) {
    if (!IsBoundedIdentifier(task_id) || generation == 0) {
        return Status::Error(StatusCode::kInvalidArgument, "task_id and allocation generation are required");
    }
    if (!IsBoundedDiagnostic(message)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task status diagnostic exceeds 16384 bytes");
    }
    if (state != TaskState::kRunning && state != TaskState::kSucceeded &&
        state != TaskState::kFailed && state != TaskState::kCanceled &&
        state != TaskState::kExpired) {
        return Status::Error(StatusCode::kInvalidArgument, "reported task state is not agent-controlled");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto task = tasks_.find(task_id);
    if (task == tasks_.end()) {
        return Status::Error(StatusCode::kNotFound, "task is not submitted");
    }
    auto &record = task->second;
    if (record.last_allocation_generation != generation) {
        return Status::Error(StatusCode::kFailedPrecondition, "allocation generation does not match");
    }
    if (IsTerminal(record.state)) {
        if (record.state == state) {
            return Status::Ok();
        }
        return Status::Error(StatusCode::kFailedPrecondition, "terminal task state cannot change");
    }
    if (!record.allocation.has_value()) {
        return Status::Error(StatusCode::kFailedPrecondition, "task has no active allocation");
    }
    if (now >= record.allocation->lease.expires_at) {
        Status expiration = FinishTask(
            &record, TaskState::kExpired,
            state == TaskState::kExpired
                ? std::move(message)
                : "allocation lease expired before task state report");
        if (state == TaskState::kExpired) {
            return expiration;
        }
        return Status::Error(StatusCode::kFailedPrecondition, "allocation lease has expired");
    }
    if (state == TaskState::kExpired) {
        return Status::Error(StatusCode::kRetryLater,
                             "allocation lease has not expired");
    }
    if (record.state == state) {
        return Status::Ok();
    }
    if (!CanReportTransition({record.state, state})) {
        return Status::Error(StatusCode::kFailedPrecondition, "invalid task state transition");
    }

    if (IsTerminal(state)) {
        return FinishTask(&record, state, std::move(message));
    }
    record.state = state;
    record.status_message = std::move(message);
    return Status::Ok();
}

ResourceController::TaskRecord *ResourceController::ActiveSessionLocked(const Allocation &allocation, TimePoint now) {
    const auto task = tasks_.find(allocation.task_id);
    if (task == tasks_.end()) {
        return nullptr;
    }
    auto &record = task->second;
    const auto &active = record.allocation;
    if (record.state != TaskState::kRunning || record.spec.process.compute_session_digest.empty() ||
        !active || active->allocation_id != allocation.allocation_id ||
        active->lease.generation != allocation.lease.generation || now >= active->lease.expires_at) {
        return nullptr;
    }
    return &record;
}

std::optional<TimePoint> ResourceController::RefreshComputeLease(const Allocation &allocation, TimePoint now) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto *record = ActiveSessionLocked(allocation, now);
    if (record == nullptr || !record->allocation || record->lease_duration < compute::kMinRenewableLease) {
        return std::nullopt;
    }
    const auto &required = record->spec.compute_resources.front().required_labels;
    const auto mode = required.find(compute::kLeaseLabel);
    if (mode == required.end() || mode->second != compute::kLeaseMode) {
        return std::nullopt;
    }
    auto &expiry = record->allocation->lease.expires_at;
    expiry = std::max(expiry, now + record->lease_duration);
    return expiry;
}

const Allocation *ResourceController::FirstVolunteerLocked(const NodeRecord &node, const TaskRecord &waiter,
                                                           const Allocation &active, TimePoint now) const {
    Allocation proposal;
    if (TryCreateAllocation(node, waiter.spec, &proposal)) {
        return nullptr;
    }
    // Consider only currently running sessions on this particular node,
    // never its retained task history. Declaring willingness is opt-in.
    const auto &slot = node.compute_resources.at(active.compute_resources.front().resource_id);
    const auto &requirement = waiter.spec.compute_resources.front();
    if (MatchDepth(slot.descriptor, requirement) != SessionMatch::kCompatible) {
        return nullptr;
    }
    std::vector<YieldOffer> offers;
    for (const auto &[id, offer] : node.volunteers) {
        if (offer.until <= now) {
            continue;
        }
        const auto &owner = tasks_.at(offer.task_id);
        if (owner.state == TaskState::kRunning && owner.allocation && owner.allocation->allocation_id == id &&
            owner.allocation->compute_resources.front().resource_id == active.compute_resources.front().resource_id &&
            owner.allocation->lease.expires_at > now && owner.spec.compute_priority < waiter.spec.compute_priority) {
            const auto share = ReservedShare(owner.allocation->compute_resources.front(), owner.compute_share_update);
            offers.push_back({&*owner.allocation, share, owner.spec.compute_priority});
        }
    }

    const auto free = slot.descriptor.capacity.utilization_percent - slot.used.utilization_percent;
    const auto needed = requirement.utilization_percent - std::min(free, requirement.utilization_percent);
    const auto selected = SelectVolunteers(offers, needed);
    if (selected == 0) {
        return nullptr;
    }
    const YieldOffer *first = nullptr;
    auto released = node;
    for (std::size_t i = 0; i < offers.size(); ++i) {
        if ((selected & (1U << i)) == 0) {
            continue;
        }
        const auto &offer = offers[i];
        UnreserveAllocation(released, *offer.allocation, tasks_.at(offer.allocation->task_id).compute_share_update);
        if (first == nullptr || offer.share > first->share) {
            first = &offer;
        }
    }
    return first && TryCreateAllocation(released, waiter.spec, &proposal) ? first->allocation : nullptr;
}

ComputeYield ResourceController::YieldHintLocked(TaskRecord &active, const Allocation &allocation, TimePoint now) {
    auto &node = nodes_.at(allocation.node_id);
    if (!node.AcceptsTasks()) {
        return ComputeYield::kDrain;
    }
    auto &offer = node.volunteers[allocation.allocation_id];
    offer.task_id = allocation.task_id;
    offer.until = now + compute::kClaimWindow;
    if (pending_sessions_.empty() || active.next_yield_check > now) {
        return ComputeYield::kNone;
    }
    active.next_yield_check = now + std::chrono::milliseconds(20);
    TaskRecord *best = nullptr;
    const Allocation *first = nullptr;
    for (const auto &id : pending_sessions_) {
        auto &other = tasks_.at(id);
        if (!other.claim_until || *other.claim_until <= now || !other.queue_deadline || *other.queue_deadline <= now ||
            other.spec.compute_idle_only || other.spec.compute_priority <= active.spec.compute_priority ||
            other.spec.compute_resources.front().kind != active.spec.compute_resources.front().kind) {
            continue;
        }
        if (other.handoff && other.handoff->until > now) {
            if (other.handoff->node_id != allocation.node_id) {
                continue;
            }
            // The previous worker has the advice but still owns the
            // reservation. Wait for its release before choosing another.
            if (node.volunteers.count(other.handoff->allocation_id)) {
                return ComputeYield::kNone;
            }
        }
        if (best && (best->spec.compute_priority > other.spec.compute_priority ||
                     (best->spec.compute_priority == other.spec.compute_priority && best->claim_order < other.claim_order))) {
            continue;
        }
        if (const auto *candidate = FirstVolunteerLocked(node, other, allocation, now)) {
            first = candidate;
            best = &other;
        }
    }
    if (!best || first->allocation_id != allocation.allocation_id) {
        return ComputeYield::kNone;
    }
    best->handoff = TaskRecord::Handoff{allocation.node_id, allocation.allocation_id, now + compute::kClaimWindow};
    return ComputeYield::kPriority;
}

bool ResourceController::RecordComputeProgress(const Allocation &allocation, const ComputeProgress &delta, TimePoint now,
                                               ComputeYield *hint) {
    constexpr auto max_macs = std::uint64_t{compute::kMaxSteps} * compute::kMaxElements * compute::kMaxDimension;
    static_assert(compute::kMaxScoreBuffers <= compute::kMaxSteps);
    if (delta.completed_batches > 1 || delta.input_bytes > compute::kMaxElements * sizeof(float) ||
        (delta.macs && (delta.completed_batches == 0 || *delta.macs == 0 || *delta.macs > max_macs)) ||
        delta.slices > compute::kMaxScoreBuffers * compute::kMaxDimension ||
        delta.compute_ns > 60'000'000'000ULL ||
        (delta.contended_ns && (*delta.contended_ns > delta.compute_ns || delta.completed_batches == 0 ||
                                delta.timer.empty())) ||
        (!delta.timer.empty() && delta.timer != "host" && delta.timer != "cuda-event" && delta.timer != "device-event")) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto *record = ActiveSessionLocked(allocation, now);
    if (record == nullptr || !record->allocation) {
        return false;
    }
    auto &progress = record->compute_progress;
    if (!delta.timer.empty()) {
        if (!progress.timer.empty() && progress.timer != delta.timer) {
            return false;
        }
        progress.timer = delta.timer;
    }
    progress.input_bytes += delta.input_bytes;
    if (delta.completed_batches != 0) {
        const auto &slot = record->spec.compute_resources.front();
        if (IsSessionProfile(slot.profile) || RequestsOperator(slot)) {
            auto &group = activity_[{slot.kind, slot.custom_kind, RequestsReference(slot)}];
            ++group.batches;
            if (!delta.timer.empty()) {
                ++group.service.timed_batches;
                group.service.compute_ns += delta.compute_ns;
                if (delta.contended_ns) {
                    ++group.service.contention_samples;
                    group.service.contended_ns += *delta.contended_ns;
                }
            }
        }
        // A missing measurement or an unrepresentable cumulative total
        // must stay unknown for the rest of this session.
        if (progress.completed_batches == 0) {
            progress.macs = delta.macs;
        } else if (progress.macs && delta.macs &&
                   *delta.macs <= std::numeric_limits<std::uint64_t>::max() - *progress.macs) {
            *progress.macs += *delta.macs;
        } else {
            progress.macs.reset();
        }
        if (progress.completed_batches == 0) {
            progress.contended_ns = delta.contended_ns;
        } else if (progress.contended_ns && delta.contended_ns) {
            *progress.contended_ns += *delta.contended_ns;
        } else {
            // Do not report a partial sum as the total for a mixed history.
            progress.contended_ns.reset();
        }
    }
    progress.completed_batches += delta.completed_batches;
    progress.slices += delta.slices;
    progress.compute_ns += delta.compute_ns;
    if (hint != nullptr) {
        *hint = delta.completed_batches == 0 ? ComputeYield::kNone : YieldHintLocked(*record, *record->allocation, now);
    } else if (delta.completed_batches) {
        nodes_.at(allocation.node_id).volunteers.erase(allocation.allocation_id);
    }
    return true;
}

Status ResourceController::CancelTask(TaskCancellationRequest request, TaskCancellationSnapshot *receipt) {
    if (!IsBoundedIdentifier(request.task_id)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task_id must contain 1 to 255 bytes");
    }
    if (!IsBoundedDiagnostic(request.message)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task status diagnostic exceeds 16384 bytes");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto task = tasks_.find(request.task_id);
    if (task == tasks_.end()) {
        return Status::Error(StatusCode::kNotFound, "task is not submitted");
    }
    auto &record = task->second;
    if (record.state != TaskState::kCanceled && record.state != TaskState::kCanceling) {
        if (IsTerminal(record.state)) {
            return Status::Error(StatusCode::kFailedPrecondition, "terminal task cannot be canceled");
        }
        if (record.allocation) {
            record.state = TaskState::kCanceling;
            record.status_message = std::move(request.message);
        } else {
            auto status = FinishTask(&record, TaskState::kCanceled, std::move(request.message));
            if (!status.ok()) {
                return status;
            }
        }
    }
    // A pending session may have acquired its slot immediately before
    // cancellation. Capture the exact owner with this state transition.
    if (receipt != nullptr) {
        receipt->task = MakeTaskSnapshot(record);
        receipt->agent_instance_id = record.allocation ? nodes_.at(record.allocation->node_id).agent_instance_id : "";
    }
    return Status::Ok();
}

TaskComputeShareUpdateResult
ResourceController::StageTaskComputeShareUpdate(
    const TaskComputeShareUpdateRequest &request, TimePoint now) {
    if (!IsBoundedIdentifier(request.task_id) ||
        !IsBoundedOptionalIdentifier(request.resource_id) ||
        request.utilization_percent == 0 ||
        request.utilization_percent > 100) {
        return {Status::Error(
                    StatusCode::kInvalidArgument,
                    "task_id, optional resource_id, and scheduling share 1..100 are required"),
                std::nullopt, false};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto task = tasks_.find(request.task_id);
    if (task == tasks_.end()) {
        return {Status::Error(StatusCode::kNotFound,
                              "task is not submitted"),
                std::nullopt, false};
    }
    auto &record = task->second;
    if (record.state != TaskState::kRunning ||
        !record.allocation.has_value()) {
        return {Status::Error(
                    StatusCode::kFailedPrecondition,
                    "compute share can be changed only for a running task"),
                std::nullopt, false};
    }
    if (now >= record.allocation->lease.expires_at) {
        FinishTask(
            &record, TaskState::kExpired,
            "allocation lease expired before compute-share request");
        return {Status::Error(StatusCode::kFailedPrecondition,
                              "allocation lease has expired"),
                std::nullopt, false};
    }

    const bool session = !record.spec.process.compute_session_digest.empty();
    Allocation &allocation = *record.allocation;
    auto selected = allocation.compute_resources.end();
    for (auto resource = allocation.compute_resources.begin();
         resource != allocation.compute_resources.end(); ++resource) {
        if ((!session && resource->kind == ComputeKind::kCpu) ||
            (!request.resource_id.empty() &&
             resource->resource_id != request.resource_id)) {
            continue;
        }
        if (selected != allocation.compute_resources.end()) {
            return {Status::Error(
                        StatusCode::kInvalidArgument,
                        "resource_id is required when a task owns multiple accelerator resources"),
                    std::nullopt, false};
        }
        selected = resource;
    }
    if (selected == allocation.compute_resources.end()) {
        return {Status::Error(
                    StatusCode::kNotFound,
                    "task does not own the requested accelerator resource"),
                std::nullopt, false};
    }

    if (session) {
        const auto node = nodes_.find(allocation.node_id);
        if (node == nodes_.end() || node->second.compute_resources.count(selected->resource_id) == 0 ||
            !SupportsSessionSharing(node->second.compute_resources.at(selected->resource_id).descriptor)) {
            return {Status::Error(StatusCode::kFailedPrecondition,
                                  "compute Agent does not advertise weighted sharing"),
                    std::nullopt, false};
        }
    }
    if (record.compute_share_update.has_value() &&
        record.compute_share_update->state ==
            TaskComputeShareUpdateState::kPending) {
        const auto &pending = *record.compute_share_update;
        const bool same_resource =
            selected->resource_id == pending.resource_id;
        if (same_resource &&
            request.utilization_percent ==
                pending.target_utilization_percent) {
            return {Status::Ok(), pending, false};
        }
        return {Status::Error(
                    StatusCode::kFailedPrecondition,
                    "task already has a pending compute-share update"),
                std::nullopt, false};
    }

    const std::uint64_t latest_revision =
        record.compute_share_update.has_value()
            ? record.compute_share_update->revision
            : 0;
    if (request.expected_revision != 0 &&
        request.expected_revision != latest_revision) {
        return {Status::Error(
                    StatusCode::kFailedPrecondition,
                    "expected compute-share revision does not match"),
                std::nullopt, false};
    }

    if (next_compute_share_update_revision_ ==
        std::numeric_limits<std::uint64_t>::max()) {
        return {Status::Error(
                    StatusCode::kResourceExhausted,
                    "compute-share update revision space is exhausted"),
                std::nullopt, false};
    }
    TaskComputeShareUpdate update;
    update.revision = next_compute_share_update_revision_++;
    update.allocation_id = allocation.allocation_id;
    update.lease_generation = allocation.lease.generation;
    update.resource_id = selected->resource_id;
    update.previous_utilization_percent =
        selected->utilization_percent;
    update.target_utilization_percent = request.utilization_percent;

    if (update.target_utilization_percent ==
        update.previous_utilization_percent) {
        update.state = TaskComputeShareUpdateState::kApplied;
        update.message = "compute scheduling share is already applied";
        record.compute_share_update = update;
        return {Status::Ok(), std::move(update), false};
    }

    auto node = nodes_.find(allocation.node_id);
    if (node == nodes_.end()) {
        return {Status::Error(StatusCode::kFailedPrecondition,
                              "allocated node is unavailable"),
                std::nullopt, false};
    }
    auto resource = node->second.compute_resources.find(selected->resource_id);
    if (resource == node->second.compute_resources.end()) {
        return {Status::Error(
                    StatusCode::kFailedPrecondition,
                    "allocated compute resource is unavailable"),
                std::nullopt, false};
    }
    if (update.target_utilization_percent >
        update.previous_utilization_percent) {
        const std::uint32_t increase =
            update.target_utilization_percent -
            update.previous_utilization_percent;
        if (WouldExceed(
                resource->second.descriptor.capacity.utilization_percent,
                resource->second.used.utilization_percent, increase)) {
            return {Status::Error(
                        StatusCode::kResourceExhausted,
                        "requested compute scheduling share exceeds available capacity"),
                    std::nullopt, false};
        }
        resource->second.used.utilization_percent += increase;
    }

    record.compute_share_update = update;
    return {Status::Ok(), std::move(update), true};
}

Status ResourceController::ResolveTaskComputeShareUpdate(
    const std::string &task_id, const std::string &allocation_id,
    std::uint64_t revision, bool applied, TimePoint now,
    std::string message) {
    if (!IsBoundedIdentifier(task_id) ||
        !IsBoundedIdentifier(allocation_id) || revision == 0 ||
        !IsBoundedDiagnostic(message)) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "task, allocation, revision, and bounded update diagnostic are required");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto task = tasks_.find(task_id);
    if (task == tasks_.end()) {
        return Status::Error(StatusCode::kNotFound,
                             "task is not submitted");
    }
    auto &record = task->second;
    if (!record.compute_share_update.has_value() ||
        record.compute_share_update->revision != revision ||
        record.compute_share_update->allocation_id != allocation_id) {
        return Status::Error(StatusCode::kFailedPrecondition,
                             "compute-share update is not current");
    }

    TaskComputeShareUpdate &update =
        *record.compute_share_update;
    if (update.state == TaskComputeShareUpdateState::kSuperseded) {
        return Status::Ok();
    }
    if (update.state != TaskComputeShareUpdateState::kPending) {
        const bool outcome_matches =
            (applied && update.state ==
                            TaskComputeShareUpdateState::kApplied) ||
            (!applied && update.state ==
                             TaskComputeShareUpdateState::kRejected);
        return outcome_matches
                   ? Status::Ok()
                   : Status::Error(
                         StatusCode::kFailedPrecondition,
                         "compute-share update outcome conflicts with its resolved state");
    }
    if (!record.allocation.has_value() ||
        record.allocation->allocation_id != allocation_id) {
        update.state = TaskComputeShareUpdateState::kSuperseded;
        update.message = "allocation ended before compute-share update acknowledgement";
        return Status::Ok();
    }
    if (now >= record.allocation->lease.expires_at) {
        return FinishTask(
            &record, TaskState::kExpired,
            "allocation lease expired before compute-share acknowledgement");
    }

    Allocation &allocation = *record.allocation;
    auto allocation_resource = std::find_if(
        allocation.compute_resources.begin(),
        allocation.compute_resources.end(), [&update](const auto &resource) {
            return resource.resource_id == update.resource_id;
        });
    auto node = nodes_.find(allocation.node_id);
    if (allocation_resource == allocation.compute_resources.end() ||
        node == nodes_.end()) {
        return Status::Error(
            StatusCode::kFailedPrecondition,
            "active allocation no longer contains the updated resource");
    }
    auto resource = node->second.compute_resources.find(update.resource_id);
    if (resource == node->second.compute_resources.end()) {
        return Status::Error(
            StatusCode::kFailedPrecondition,
            "allocated compute resource is unavailable");
    }

    if (applied) {
        if (update.target_utilization_percent <
            update.previous_utilization_percent) {
            const std::uint32_t decrease =
                update.previous_utilization_percent -
                update.target_utilization_percent;
            resource->second.used.utilization_percent -= decrease;
        }
        allocation_resource->utilization_percent =
            update.target_utilization_percent;
        update.state = TaskComputeShareUpdateState::kApplied;
        update.message = message.empty()
                             ? "compute scheduling share updated"
                             : std::move(message);
    } else {
        if (update.target_utilization_percent >
            update.previous_utilization_percent) {
            resource->second.used.utilization_percent -=
                update.target_utilization_percent -
                update.previous_utilization_percent;
        }
        update.state = TaskComputeShareUpdateState::kRejected;
        update.message = message.empty()
                             ? "compute scheduling share update rejected"
                             : std::move(message);
    }
    return Status::Ok();
}

std::size_t ResourceController::ExpireLeases(TimePoint now) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::size_t expired_count = 0;
    for (auto &[task_id, task] : tasks_) {
        (void)task_id;
        if (task.state == TaskState::kPending && task.queue_deadline && now >= *task.queue_deadline) {
            FinishTask(&task, TaskState::kExpired, AcquisitionTimeout(task.status_message));
            ++expired_count;
        } else if (task.allocation.has_value() && now >= task.allocation->lease.expires_at) {
            FinishTask(&task, TaskState::kExpired, "allocation lease expired");
            ++expired_count;
        }
    }
    return expired_count;
}

std::optional<std::string> ResourceController::ComputeAgentInstance(const std::string &node_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto node = nodes_.find(node_id);
    if (node == nodes_.end() || node->second.health != NodeHealth::kHealthy ||
        !node->second.descriptor.compute_sessions_only) {
        return std::nullopt;
    }
    // Draining only prevents new reservations, not traffic for active leases.
    return node->second.agent_instance_id;
}

std::optional<NodeSnapshot> ResourceController::GetNode(const std::string &node_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto node = nodes_.find(node_id);
    if (node == nodes_.end()) {
        return std::nullopt;
    }
    return MakeNodeSnapshot(node->second);
}

NodeSnapshotPage ResourceController::ListNodesPage(
    std::string_view after_node_id, std::size_t page_size) const {
    std::lock_guard<std::mutex> lock(mutex_);
    NodeSnapshotPage page;
    const std::size_t bounded_page_size =
        std::min(page_size, static_cast<std::size_t>(
                                control_limits::kMaximumListPageSize));
    if (bounded_page_size == 0) {
        return page;
    }
    auto node = after_node_id.empty()
                    ? nodes_.begin()
                    : nodes_.upper_bound(std::string(after_node_id));
    page.nodes.reserve(std::min(bounded_page_size, nodes_.size()));
    while (node != nodes_.end() &&
           page.nodes.size() < bounded_page_size) {
        page.nodes.push_back(MakeNodeSnapshot(node->second));
        ++node;
    }
    if (node != nodes_.end() && !page.nodes.empty()) {
        page.next_node_id = page.nodes.back().descriptor.node_id;
    }
    return page;
}

NodeSnapshot ResourceController::MakeNodeSnapshot(const NodeRecord &node) {
    NodeSnapshot snapshot;
    snapshot.compute_retired = node.compute_retired;
    snapshot.compute_drain_requested = node.compute_drain_requested;
    snapshot.descriptor = node.descriptor;
    snapshot.descriptor.accepts_tasks = node.AcceptsTasks();
    snapshot.agent_instance_id = node.agent_instance_id;
    snapshot.health = node.health;
    snapshot.heartbeat_generation = node.heartbeat_generation;
    snapshot.last_heartbeat = node.last_heartbeat;
    snapshot.used_cpu_core_count = static_cast<std::uint32_t>(node.allocated_cpu_cores.size());
    snapshot.used_memory_bytes = node.used_memory_bytes;
    snapshot.workload_health_error = node.workload_health_error;
    snapshot.device_status = node.device_status;
    for (const auto &[resource_id, resource] : node.compute_resources) {
        (void)resource_id;
        snapshot.compute_resources.push_back(ComputeResourceSnapshot{resource.descriptor, resource.used});
    }
    for (const auto &[channel_id, channel] : node.network_channels) {
        (void)channel_id;
        snapshot.network_channels.push_back(NetworkChannelSnapshot{channel.descriptor, channel.used_bandwidth_mbps});
    }
    return snapshot;
}

std::vector<ComputePoolGroup> ResourceController::GetComputePool(TimePoint now) const {
    std::map<DeviceGroup, ComputePoolGroup> groups;
    auto group = [&](ComputeKind kind, const std::string &custom_kind, bool reference) -> ComputePoolGroup & {
        auto &result = groups[{kind, custom_kind, reference}];
        result.kind = kind;
        result.custom_kind = custom_kind;
        result.reference = reference;
        return result;
    };
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &entry : nodes_) {
        const auto &node = entry.second;
        const auto &host = node.descriptor;
        if (!host.compute_sessions_only) {
            continue;
        }
        for (const auto &item : node.compute_resources) {
            const auto &[slot, used] = item.second;
            if (!IsSessionProfile(slot.profile)) {
                continue;
            }
            auto &row = group(slot.kind, slot.custom_kind, IsReferenceProfile(slot.profile));
            ++row.registered_devices;
            row.slots += slot.capacity.compute_units;
            row.reserved_slots += used.compute_units;
            row.reserved_weight += used.utilization_percent;
            if (node.health != NodeHealth::kHealthy || !node.AcceptsTasks()) {
                continue;
            }
            switch (slot.tier) {
            case ComputeTier::kLow:
                ++row.ready_low;
                break;
            case ComputeTier::kMedium:
                ++row.ready_medium;
                break;
            case ComputeTier::kHigh:
                ++row.ready_high;
                break;
            }
            const auto &cap = slot.capacity;
            if (node.allocated_cpu_cores.size() >= host.cpu_core_count ||
                WouldExceed(host.memory_bytes, node.used_memory_bytes, compute::kHostBytes) ||
                used.compute_units >= cap.compute_units || used.utilization_percent >= cap.utilization_percent ||
                WouldExceed(cap.memory_bytes, used.memory_bytes, compute::kSessionBytes)) {
                continue;
            }
            const auto free = cap.utilization_percent - used.utilization_percent;
            if (free == 100 || SupportsSessionSharing(slot)) {
                row.max_available_weight = std::max(row.max_available_weight, free);
            }
        }
    }
    for (const auto &id : pending_sessions_) {
        const auto &task = tasks_.at(id);
        if (task.state != TaskState::kPending || !task.queue_deadline || now >= *task.queue_deadline) {
            continue;
        }
        const auto &slot = task.spec.compute_resources.front();
        if (!IsSessionProfile(slot.profile) && !RequestsOperator(slot)) {
            continue;
        }
        auto &row = group(slot.kind, slot.custom_kind, RequestsReference(slot));
        ++row.pending_sessions;
        row.pending_weight += slot.utilization_percent;
        row.highest_pending_priority = std::max(row.highest_pending_priority, task.spec.compute_priority);
        row.highest_requested_tier = std::max(row.highest_requested_tier, slot.minimum_tier);
    }
    std::vector<ComputePoolGroup> result;
    result.reserve(groups.size());
    for (const auto &entry : groups) {
        result.push_back(entry.second);
        const auto activity = activity_.find(entry.first);
        if (activity != activity_.end()) {
            result.back().completed_batches_total = activity->second.batches;
            result.back().service = activity->second.service;
        }
    }
    return result;
}

std::optional<TaskSnapshot> ResourceController::GetTask(const std::string &task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto task = tasks_.find(task_id);
    if (task == tasks_.end()) {
        return std::nullopt;
    }
    return MakeTaskSnapshot(task->second);
}

TaskSnapshotPage ResourceController::ListTasksPage(
    std::string_view after_task_id, std::size_t page_size, bool active_compute_only) const {
    std::lock_guard<std::mutex> lock(mutex_);
    TaskSnapshotPage page;
    const std::size_t bounded_page_size =
        std::min(page_size, static_cast<std::size_t>(
                                control_limits::kMaximumListPageSize));
    if (bounded_page_size == 0) {
        return page;
    }
    auto task = after_task_id.empty()
                    ? tasks_.begin()
                    : tasks_.upper_bound(std::string(after_task_id));
    page.tasks.reserve(std::min(bounded_page_size, tasks_.size()));
    for (; task != tasks_.end(); ++task) {
        if (active_compute_only && (task->second.spec.process.compute_session_digest.empty() ||
                                    IsTerminal(task->second.state))) {
            continue;
        }
        if (page.tasks.size() == bounded_page_size) {
            page.next_task_id = page.tasks.back().spec.task_id;
            break;
        }
        page.tasks.push_back(MakeTaskSnapshot(task->second));
    }
    return page;
}

TaskSnapshot ResourceController::MakeTaskSnapshot(const TaskRecord &task) {
    return TaskSnapshot{task.spec, task.state, task.allocation,
                        task.last_allocation,
                        task.last_allocation_generation, task.lease_duration,
                        task.status_message, task.compute_share_update, task.compute_progress};
}

} // namespace drex::controller
