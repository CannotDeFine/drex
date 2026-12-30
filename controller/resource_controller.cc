#include "controller/resource_controller.h"

#include "common/control_limits.h"
#include "controller/placement_policy.h"

#include <algorithm>
#include <limits>
#include <string_view>
#include <utility>

namespace drex::controller {
namespace {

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

} // namespace

ResourceController::ResourceController(
    std::size_t max_terminal_tasks,
    std::shared_ptr<const PlacementPolicy> placement_policy)
    : max_terminal_tasks_(std::max<std::size_t>(max_terminal_tasks, 1)),
      placement_policy_(placement_policy == nullptr
                            ? MakeFirstFitPlacementPolicy()
                            : std::move(placement_policy)) {}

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

Status ResourceController::ValidateTask(const TaskSpec &task) {
    if (!IsBoundedIdentifier(task.task_id)) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task_id must contain 1 to 255 bytes");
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
    auto existing = nodes_.find(node.node_id);
    if (existing != nodes_.end()) {
        NodeRecord &record = existing->second;
        const bool same_instance = record.agent_instance_id == agent_instance_id;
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
    if (agent_instance_id != node->second.agent_instance_id) {
        return Status::Error(StatusCode::kFailedPrecondition,
                             "heartbeat belongs to a different agent instance");
    }
    if (heartbeat_generation < node->second.heartbeat_generation) {
        return Status::Error(StatusCode::kFailedPrecondition, "heartbeat generation moved backwards");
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
    const TaskSpec &task, std::chrono::milliseconds lease_duration) {
    Status validation = ValidateTask(task);
    if (!validation.ok()) {
        return validation;
    }

    if (lease_duration <= std::chrono::milliseconds::zero()) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "task lease duration must be positive");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (tasks_.find(task.task_id) != tasks_.end()) {
        return Status::Error(StatusCode::kAlreadyExists, "task is already submitted");
    }
    TaskRecord record;
    record.spec = task;
    record.lease_duration = lease_duration;
    tasks_.emplace(task.task_id, std::move(record));
    return Status::Ok();
}

bool ResourceController::TryCreateAllocation(const NodeRecord &node, const TaskSpec &task, Allocation *allocation) const {
    if (node.health != NodeHealth::kHealthy || !node.descriptor.accepts_tasks ||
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
        task_spec = task->second.spec;
        placement_policy = placement_policy_;
        if (!nodes_.empty()) {
            scan_end_node_id = nodes_.rbegin()->first;
        }
    }

    std::optional<PlacementCandidate> selected_candidate;
    std::string after_node_id;
    bool scan_complete = scan_end_node_id.empty();
    while (!scan_complete) {
        std::optional<PlacementCandidate> candidate;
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
                if (TryCreateAllocation(node->second, task_spec,
                                        &proposed_allocation)) {
                    candidate = PlacementCandidate{
                        MakeNodeSnapshot(node->second),
                        std::move(proposed_allocation)};
                    break;
                }
                ++node;
            }
            scan_complete = node == nodes_.end() ||
                            after_node_id >= scan_end_node_id;
        }

        if (!candidate.has_value()) {
            continue;
        }
        PlacementDecision decision{PlacementDecision::kKeepCurrent};
        try {
            decision = placement_policy->Consider(
                task_spec, *candidate,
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
        !TryCreateAllocation(selected_node->second, task->second.spec,
                             &allocation)) {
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
    ReserveAllocation(&node, allocation);

    task->second.state = TaskState::kAllocated;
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

void ResourceController::ReleaseAllocation(TaskRecord *task) {
    if (!task->allocation.has_value()) {
        return;
    }

    const Allocation &allocation = *task->allocation;
    auto node = nodes_.find(allocation.node_id);
    if (node != nodes_.end()) {
        for (const std::uint32_t core : allocation.cpu_core_ids) {
            node->second.allocated_cpu_cores.erase(core);
        }
        node->second.used_memory_bytes -= allocation.memory_bytes;
        for (const auto &allocation_resource : allocation.compute_resources) {
            auto resource = node->second.compute_resources.find(allocation_resource.resource_id);
            if (resource == node->second.compute_resources.end()) {
                continue;
            }
            resource->second.used.memory_bytes -= allocation_resource.memory_bytes;
            resource->second.used.compute_units -= allocation_resource.compute_units;
            std::uint32_t reserved_share =
                allocation_resource.utilization_percent;
            if (task->compute_share_update.has_value()) {
                const auto &update = *task->compute_share_update;
                if (update.state == TaskComputeShareUpdateState::kPending &&
                    update.resource_id == allocation_resource.resource_id &&
                    update.target_utilization_percent >
                        update.previous_utilization_percent) {
                    reserved_share +=
                        update.target_utilization_percent -
                        update.previous_utilization_percent;
                }
            }
            resource->second.used.utilization_percent -= reserved_share;
        }
        if (allocation.network.has_value()) {
            auto channel = node->second.network_channels.find(allocation.network->channel_id);
            if (channel != node->second.network_channels.end()) {
                channel->second.used_bandwidth_mbps -= allocation.network->bandwidth_mbps;
            }
        }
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
    if (!task->second.allocation.has_value()) {
        return {Status::Error(StatusCode::kFailedPrecondition, "task has no active allocation"), std::nullopt};
    }
    if (task->second.allocation->lease.generation != generation) {
        return {Status::Error(StatusCode::kFailedPrecondition, "lease generation does not match"), std::nullopt};
    }
    if (now >= task->second.allocation->lease.expires_at) {
        FinishTask(&task->second, TaskState::kExpired, "allocation lease expired before renewal");
        return {Status::Error(StatusCode::kFailedPrecondition, "allocation lease has expired"), std::nullopt};
    }

    if (task->second.state == TaskState::kCanceling) {
        return {Status::Error(StatusCode::kFailedPrecondition,
                              "cannot renew a lease while cancellation is pending"),
                std::nullopt};
    }
    task->second.allocation->lease.expires_at = std::max(
        task->second.allocation->lease.expires_at, now + lease_duration);
    return {Status::Ok(), task->second.allocation->lease};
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
    if (task->second.last_allocation_generation != generation) {
        return Status::Error(StatusCode::kFailedPrecondition, "allocation generation does not match");
    }
    if (IsTerminal(task->second.state)) {
        if (task->second.state == state) {
            return Status::Ok();
        }
        return Status::Error(StatusCode::kFailedPrecondition, "terminal task state cannot change");
    }
    if (!task->second.allocation.has_value()) {
        return Status::Error(StatusCode::kFailedPrecondition, "task has no active allocation");
    }
    if (now >= task->second.allocation->lease.expires_at) {
        Status expiration = FinishTask(
            &task->second, TaskState::kExpired,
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
    if (task->second.state == state) {
        return Status::Ok();
    }
    if (!CanReportTransition({task->second.state, state})) {
        return Status::Error(StatusCode::kFailedPrecondition, "invalid task state transition");
    }

    if (IsTerminal(state)) {
        return FinishTask(&task->second, state, std::move(message));
    }
    task->second.state = state;
    task->second.status_message = std::move(message);
    return Status::Ok();
}

Status ResourceController::CancelTask(TaskCancellationRequest request) {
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
    if (task->second.state == TaskState::kCanceled) {
        return Status::Ok();
    }
    if (task->second.state == TaskState::kCanceling) {
        return Status::Ok();
    }
    if (IsTerminal(task->second.state)) {
        return Status::Error(StatusCode::kFailedPrecondition, "terminal task cannot be canceled");
    }
    if (task->second.allocation.has_value()) {
        task->second.state = TaskState::kCanceling;
        task->second.status_message = std::move(request.message);
        return Status::Ok();
    }
    return FinishTask(&task->second, TaskState::kCanceled,
                      std::move(request.message));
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
    if (task->second.state != TaskState::kRunning ||
        !task->second.allocation.has_value()) {
        return {Status::Error(
                    StatusCode::kFailedPrecondition,
                    "compute share can be changed only for a running task"),
                std::nullopt, false};
    }
    if (now >= task->second.allocation->lease.expires_at) {
        FinishTask(
            &task->second, TaskState::kExpired,
            "allocation lease expired before compute-share request");
        return {Status::Error(StatusCode::kFailedPrecondition,
                              "allocation lease has expired"),
                std::nullopt, false};
    }

    Allocation &allocation = *task->second.allocation;
    auto selected = allocation.compute_resources.end();
    for (auto resource = allocation.compute_resources.begin();
         resource != allocation.compute_resources.end(); ++resource) {
        if (resource->kind == ComputeKind::kCpu ||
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

    if (task->second.compute_share_update.has_value() &&
        task->second.compute_share_update->state ==
            TaskComputeShareUpdateState::kPending) {
        const auto &pending = *task->second.compute_share_update;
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
        task->second.compute_share_update.has_value()
            ? task->second.compute_share_update->revision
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
        task->second.compute_share_update = update;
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

    task->second.compute_share_update = update;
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
    if (!task->second.compute_share_update.has_value() ||
        task->second.compute_share_update->revision != revision ||
        task->second.compute_share_update->allocation_id != allocation_id) {
        return Status::Error(StatusCode::kFailedPrecondition,
                             "compute-share update is not current");
    }

    TaskComputeShareUpdate &update =
        *task->second.compute_share_update;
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
    if (!task->second.allocation.has_value() ||
        task->second.allocation->allocation_id != allocation_id) {
        update.state = TaskComputeShareUpdateState::kSuperseded;
        update.message = "allocation ended before compute-share update acknowledgement";
        return Status::Ok();
    }
    if (now >= task->second.allocation->lease.expires_at) {
        return FinishTask(
            &task->second, TaskState::kExpired,
            "allocation lease expired before compute-share acknowledgement");
    }

    Allocation &allocation = *task->second.allocation;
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
        if (task.allocation.has_value() && now >= task.allocation->lease.expires_at) {
            FinishTask(&task, TaskState::kExpired, "allocation lease expired");
            ++expired_count;
        }
    }
    return expired_count;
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
    snapshot.descriptor = node.descriptor;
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

std::optional<TaskSnapshot> ResourceController::GetTask(const std::string &task_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto task = tasks_.find(task_id);
    if (task == tasks_.end()) {
        return std::nullopt;
    }
    return MakeTaskSnapshot(task->second);
}

TaskSnapshotPage ResourceController::ListTasksPage(
    std::string_view after_task_id, std::size_t page_size) const {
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
    while (task != tasks_.end() &&
           page.tasks.size() < bounded_page_size) {
        page.tasks.push_back(MakeTaskSnapshot(task->second));
        ++task;
    }
    if (task != tasks_.end() && !page.tasks.empty()) {
        page.next_task_id = page.tasks.back().spec.task_id;
    }
    return page;
}

TaskSnapshot ResourceController::MakeTaskSnapshot(const TaskRecord &task) {
    return TaskSnapshot{task.spec, task.state, task.allocation,
                        task.last_allocation,
                        task.last_allocation_generation, task.lease_duration,
                        task.status_message, task.compute_share_update};
}

} // namespace drex::controller
