#include "controller/controller_service.h"

#include "common/compute_wire.h"

#include "common/control_limits.h"

#include <brpc/closure_guard.h>
#include <brpc/controller.h>

#include <absl/log/absl_log.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstddef>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace drex::controller {
namespace {

namespace api = ::drex::control::v1;

constexpr std::uint32_t kMaximumPolledCommands = 16;
constexpr std::uint32_t kMaximumPollWaitMilliseconds = 30'000;

Status ValidateNodeProtoEnvelope(const api::NodeDescriptor &node) {
    if (!control_limits::IsStableIdentifier(node.node_id()) ||
        static_cast<std::size_t>(node.cpu_core_ids_size()) >
            control_limits::kMaximumCpuCoreIds ||
        static_cast<std::size_t>(node.compute_resources_size()) >
            control_limits::kMaximumComputeResourcesPerNode ||
        static_cast<std::size_t>(node.network_channels_size()) >
            control_limits::kMaximumNetworkChannelsPerNode) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "node identity or resource element counts exceed their limits");
    }
    for (const auto &resource : node.compute_resources()) {
        if (static_cast<std::size_t>(resource.labels_size()) >
            control_limits::kMaximumLabelsPerResource) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "compute resource label count exceeds 64");
        }
    }
    for (const auto &channel : node.network_channels()) {
        if (static_cast<std::size_t>(channel.labels_size()) >
            control_limits::kMaximumLabelsPerResource) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "network channel label count exceeds 64");
        }
    }
    if (node.ByteSizeLong() >
        control_limits::kMaximumNodeDescriptorWireBytes) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "serialized node inventory exceeds 4194304 bytes");
    }
    return Status::Ok();
}

Status ValidateTaskProtoEnvelope(const api::TaskSpec &task) {
    if (!control_limits::IsStableIdentifier(task.task_id()) ||
        static_cast<std::size_t>(task.process().argv_size()) >
            control_limits::kMaximumArguments ||
        static_cast<std::size_t>(task.process().environment_size()) >
            control_limits::kMaximumEnvironmentEntries ||
        static_cast<std::size_t>(
            task.resources().compute_resources_size()) >
            control_limits::kMaximumComputeRequirementsPerTask) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "task identity or process and resource element counts exceed their limits");
    }
    for (const auto &resource : task.resources().compute_resources()) {
        if (static_cast<std::size_t>(resource.required_labels_size()) >
            control_limits::kMaximumLabelsPerResource) {
            return Status::Error(StatusCode::kInvalidArgument,
                                 "compute requirement label count exceeds 64");
        }
    }
    if (task.resources().has_network() &&
        static_cast<std::size_t>(
            task.resources().network().required_labels_size()) >
            control_limits::kMaximumLabelsPerResource) {
        return Status::Error(StatusCode::kInvalidArgument,
                             "network requirement label count exceeds 64");
    }
    if (task.process().ByteSizeLong() >
            control_limits::kMaximumProcessWireBytes ||
        task.resources().ByteSizeLong() >
            control_limits::kMaximumTaskResourceWireBytes) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "serialized task process or resources exceed their byte limits");
    }
    return Status::Ok();
}

Status ParseListPage(std::uint32_t requested_size,
                     std::string_view page_token,
                     std::uint32_t *page_size) {
    if (requested_size > control_limits::kMaximumListPageSize ||
        !control_limits::IsOptionalStableIdentifier(page_token)) {
        return Status::Error(
            StatusCode::kInvalidArgument,
            "page_size must not exceed 64 and page_token must not exceed 255 bytes");
    }
    *page_size = requested_size == 0
                     ? control_limits::kDefaultListPageSize
                     : requested_size;
    return Status::Ok();
}

bool FitsListResponse(std::size_t current_bytes,
                      std::size_t record_bytes) {
    constexpr std::size_t kResponseFramingReserve = 1'024;
    const std::size_t budget =
        control_limits::kMaximumListResponseBytes -
        kResponseFramingReserve;
    return current_bytes <= budget && record_bytes <= budget - current_bytes;
}

template <typename Response>
void MarkComputeSample(Response &response, std::int64_t started_unix_ms, TimePoint started, TimePoint now) {
    response.set_controller_started_unix_ms(started_unix_ms);
    if (now >= started) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - started);
        response.set_sample_elapsed_ms(static_cast<std::uint64_t>(elapsed.count()));
    }
}

std::string ShortEnumName(std::string name) {
    const std::size_t separator = name.rfind('_');
    if (separator != std::string::npos) {
        name.erase(0, separator + 1);
    }
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::tolower(ch));
                   });
    return name;
}

const char *AdmissionName(bool accepts_tasks) {
    return accepts_tasks ? "accepting" : "draining";
}

Status InvalidArgument(std::string message) {
    return Status::Error(StatusCode::kInvalidArgument, std::move(message));
}

int ToRpcErrorCode(StatusCode code) {
    switch (code) {
    case StatusCode::kOk:
        return api::ERROR_CODE_UNSPECIFIED;
    case StatusCode::kInvalidArgument:
        return api::ERROR_CODE_INVALID_ARGUMENT;
    case StatusCode::kAlreadyExists:
        return api::ERROR_CODE_ALREADY_EXISTS;
    case StatusCode::kNotFound:
        return api::ERROR_CODE_NOT_FOUND;
    case StatusCode::kFailedPrecondition:
        return api::ERROR_CODE_FAILED_PRECONDITION;
    case StatusCode::kResourceExhausted:
        return api::ERROR_CODE_RESOURCE_EXHAUSTED;
    case StatusCode::kRetryLater:
        return api::ERROR_CODE_RETRY_LATER;
    }
    return api::ERROR_CODE_INTERNAL;
}

void FailRpc(google::protobuf::RpcController *rpc_controller, int error_code, const std::string &message) {
    if (rpc_controller == nullptr) {
        return;
    }
    if (auto *brpc_controller = dynamic_cast<brpc::Controller *>(rpc_controller); brpc_controller != nullptr) {
        brpc_controller->SetFailed(error_code, "%s", message.c_str());
        return;
    }
    rpc_controller->SetFailed(message);
}

void FailRpc(google::protobuf::RpcController *rpc_controller, const Status &status) {
    FailRpc(rpc_controller, ToRpcErrorCode(status.code()), status.message());
}

void FailInternal(google::protobuf::RpcController *rpc_controller, const std::string &message) {
    FailRpc(rpc_controller, api::ERROR_CODE_INTERNAL, message);
}

Status ParseComputeKind(api::ComputeKind input, ComputeKind *output) {
    return wire::ParseComputeKind(input, output) ? Status::Ok() : InvalidArgument("compute kind must be specified");
}

Status ParseComputeTier(api::ComputeTier input, ComputeTier *output) {
    return wire::ParseComputeTier(input, output) ? Status::Ok() : InvalidArgument("compute tier must be specified");
}

Status ParseNetworkKind(api::NetworkKind input, NetworkKind *output) {
    switch (input) {
    case api::NETWORK_KIND_ETHERNET:
        *output = NetworkKind::kEthernet;
        return Status::Ok();
    case api::NETWORK_KIND_INFINIBAND:
        *output = NetworkKind::kInfiniBand;
        return Status::Ok();
    case api::NETWORK_KIND_ROCE:
        *output = NetworkKind::kRoce;
        return Status::Ok();
    case api::NETWORK_KIND_PCIE:
        *output = NetworkKind::kPcie;
        return Status::Ok();
    case api::NETWORK_KIND_CXL:
        *output = NetworkKind::kCxl;
        return Status::Ok();
    case api::NETWORK_KIND_CUSTOM:
        *output = NetworkKind::kCustom;
        return Status::Ok();
    case api::NETWORK_KIND_UNSPECIFIED:
    default:
        return InvalidArgument("network kind must be specified");
    }
}

Status ParseTaskState(api::TaskState input, TaskState *output) {
    switch (input) {
    case api::TASK_STATE_PENDING:
        *output = TaskState::kPending;
        return Status::Ok();
    case api::TASK_STATE_ALLOCATED:
        *output = TaskState::kAllocated;
        return Status::Ok();
    case api::TASK_STATE_RUNNING:
        *output = TaskState::kRunning;
        return Status::Ok();
    case api::TASK_STATE_SUCCEEDED:
        *output = TaskState::kSucceeded;
        return Status::Ok();
    case api::TASK_STATE_FAILED:
        *output = TaskState::kFailed;
        return Status::Ok();
    case api::TASK_STATE_CANCELING:
        *output = TaskState::kCanceling;
        return Status::Ok();
    case api::TASK_STATE_CANCELED:
        *output = TaskState::kCanceled;
        return Status::Ok();
    case api::TASK_STATE_EXPIRED:
        *output = TaskState::kExpired;
        return Status::Ok();
    case api::TASK_STATE_UNSPECIFIED:
    default:
        return InvalidArgument("task state must be specified");
    }
}

using wire::ToProto;

api::NetworkKind ToProto(NetworkKind input) {
    switch (input) {
    case NetworkKind::kEthernet:
        return api::NETWORK_KIND_ETHERNET;
    case NetworkKind::kInfiniBand:
        return api::NETWORK_KIND_INFINIBAND;
    case NetworkKind::kRoce:
        return api::NETWORK_KIND_ROCE;
    case NetworkKind::kPcie:
        return api::NETWORK_KIND_PCIE;
    case NetworkKind::kCxl:
        return api::NETWORK_KIND_CXL;
    case NetworkKind::kCustom:
        return api::NETWORK_KIND_CUSTOM;
    }
    return api::NETWORK_KIND_UNSPECIFIED;
}

api::NodeHealth ToProto(NodeHealth input) {
    switch (input) {
    case NodeHealth::kHealthy:
        return api::NODE_HEALTH_HEALTHY;
    case NodeHealth::kStale:
        return api::NODE_HEALTH_STALE;
    }
    return api::NODE_HEALTH_UNSPECIFIED;
}

api::TaskState ToProto(TaskState input) {
    switch (input) {
    case TaskState::kPending:
        return api::TASK_STATE_PENDING;
    case TaskState::kAllocated:
        return api::TASK_STATE_ALLOCATED;
    case TaskState::kRunning:
        return api::TASK_STATE_RUNNING;
    case TaskState::kSucceeded:
        return api::TASK_STATE_SUCCEEDED;
    case TaskState::kFailed:
        return api::TASK_STATE_FAILED;
    case TaskState::kCanceling:
        return api::TASK_STATE_CANCELING;
    case TaskState::kCanceled:
        return api::TASK_STATE_CANCELED;
    case TaskState::kExpired:
        return api::TASK_STATE_EXPIRED;
    }
    return api::TASK_STATE_UNSPECIFIED;
}

api::TaskComputeShareUpdateState ToProto(
    TaskComputeShareUpdateState input) {
    switch (input) {
    case TaskComputeShareUpdateState::kPending:
        return api::TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING;
    case TaskComputeShareUpdateState::kApplied:
        return api::TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED;
    case TaskComputeShareUpdateState::kRejected:
        return api::TASK_COMPUTE_SHARE_UPDATE_STATE_REJECTED;
    case TaskComputeShareUpdateState::kSuperseded:
        return api::TASK_COMPUTE_SHARE_UPDATE_STATE_SUPERSEDED;
    }
    return api::TASK_COMPUTE_SHARE_UPDATE_STATE_UNSPECIFIED;
}

Status EndpointFromProto(const api::AgentEndpoint &input, std::string *output) {
    const std::size_t framing_bytes =
        input.host().find(':') == std::string::npos ? 6 : 8;
    if (input.host().empty() ||
        input.host().size() >
            control_limits::kMaximumEndpointBytes - framing_bytes ||
        input.port() == 0 || input.port() > 65'535) {
        return InvalidArgument("agent endpoint host and a valid TCP port are required");
    }
    if (input.host().find(':') != std::string::npos) {
        *output = "[" + input.host() + "]:" + std::to_string(input.port());
    } else {
        *output = input.host() + ":" + std::to_string(input.port());
    }
    return Status::Ok();
}

bool EndpointToProto(const std::string &input, api::AgentEndpoint *output) {
    std::string_view endpoint(input);
    std::string_view host;
    std::string_view port_text;
    if (!endpoint.empty() && endpoint.front() == '[') {
        const std::size_t close = endpoint.find(']');
        if (close == std::string_view::npos || close + 1 >= endpoint.size() || endpoint[close + 1] != ':') {
            return false;
        }
        host = endpoint.substr(1, close - 1);
        port_text = endpoint.substr(close + 2);
    } else {
        const std::size_t separator = endpoint.rfind(':');
        if (separator == std::string_view::npos) {
            return false;
        }
        host = endpoint.substr(0, separator);
        port_text = endpoint.substr(separator + 1);
    }
    std::uint32_t port = 0;
    const auto parsed = std::from_chars(port_text.data(), port_text.data() + port_text.size(), port);
    if (host.empty() || parsed.ec != std::errc{} || parsed.ptr != port_text.data() + port_text.size() || port == 0 || port > 65'535) {
        return false;
    }
    output->set_host(host.data(), host.size());
    output->set_port(port);
    return true;
}

bool ValidRuntimeStatus(const api::NodeRuntimeStatus &input) {
    return control_limits::IsDiagnostic(input.health_error()) &&
           static_cast<std::size_t>(input.compute_resources_size()) <=
               control_limits::kMaximumComputeResourcesPerNode &&
           input.ByteSizeLong() <= control_limits::kMaximumNodeDescriptorWireBytes;
}

std::vector<resource::ComputeResourceStatus> DeviceStatusFromProto(
    const api::NodeRuntimeStatus &input) {
    std::vector<resource::ComputeResourceStatus> result;
    for (const auto &status : input.compute_resources()) {
        result.push_back({status.resource_id(), status.accepts_tasks(), status.health_error()});
    }
    return result;
}

Status NodeFromProto(const api::NodeDescriptor &input, NodeDescriptor *output) {
    output->node_id = input.node_id();
    output->execution_model_version = input.execution_model_version();
    Status status = EndpointFromProto(input.endpoint(), &output->endpoint);
    if (!status.ok()) {
        return status;
    }
    output->cpu_core_count = input.cpu_core_count();
    output->cpu_core_ids.assign(input.cpu_core_ids().begin(),
                                input.cpu_core_ids().end());
    output->memory_bytes = input.memory_bytes();
    output->accepts_tasks = input.accepts_tasks();
    output->compute_sessions_only = input.compute_sessions_only();
    for (const auto &input_resource : input.compute_resources()) {
        ComputeResourceDescriptor resource;
        resource.resource_id = input_resource.resource_id();
        status = ParseComputeKind(input_resource.kind(), &resource.kind);
        if (!status.ok()) {
            return status;
        }
        resource.custom_kind = input_resource.custom_kind();
        resource.vendor = input_resource.vendor();
        resource.model = input_resource.model();
        resource.profile = input_resource.profile();
        status = ParseComputeTier(input_resource.tier(), &resource.tier);
        if (!status.ok()) {
            return status;
        }
        resource.labels.insert(input_resource.labels().begin(), input_resource.labels().end());
        resource.capacity.memory_bytes = input_resource.capacity().memory_bytes();
        resource.capacity.compute_units = input_resource.capacity().compute_units();
        resource.capacity.utilization_percent = input_resource.capacity().utilization_percent();
        output->compute_resources.push_back(std::move(resource));
    }
    for (const auto &input_channel : input.network_channels()) {
        NetworkChannelDescriptor channel;
        channel.channel_id = input_channel.channel_id();
        status = ParseNetworkKind(input_channel.kind(), &channel.kind);
        if (!status.ok()) {
            return status;
        }
        channel.custom_kind = input_channel.custom_kind();
        channel.fabric_id = input_channel.fabric_id();
        channel.bandwidth_mbps = input_channel.bandwidth_mbps();
        channel.latency_us = input_channel.latency_us();
        channel.labels.insert(input_channel.labels().begin(), input_channel.labels().end());
        output->network_channels.push_back(std::move(channel));
    }
    return Status::Ok();
}

Status TaskFromProto(const api::TaskSpec &input, TaskSpec *output) {
    output->task_id = input.task_id();
    output->compute_priority = input.compute_priority();
    output->compute_queue_seconds = input.compute_queue_seconds();
    output->compute_idle_only = input.compute_idle_only();
    output->process.argv.assign(input.process().argv().begin(),
                                input.process().argv().end());
    output->process.environment.insert(input.process().environment().begin(),
                                       input.process().environment().end());
    output->process.working_directory = input.process().working_directory();
    output->process.compute_session_digest = input.process().compute_session_digest();
    output->cpu_core_count = input.resources().cpu_core_count();
    output->cpu_utilization_percent = input.resources().cpu_utilization_percent();
    output->memory_bytes = input.resources().memory_bytes();
    for (const auto &input_resource : input.resources().compute_resources()) {
        ComputeRequirement resource;
        Status status = ParseComputeKind(input_resource.kind(), &resource.kind);
        if (!status.ok()) {
            return status;
        }
        resource.custom_kind = input_resource.custom_kind();
        resource.count = input_resource.count();
        if (input_resource.minimum_tier() != api::COMPUTE_TIER_UNSPECIFIED) {
            ComputeTier tier{};
            status = ParseComputeTier(input_resource.minimum_tier(), &tier);
            if (!status.ok()) {
                return status;
            }
            resource.minimum_tier = tier;
        }
        resource.profile = input_resource.profile();
        resource.required_labels.insert(input_resource.required_labels().begin(), input_resource.required_labels().end());
        resource.memory_bytes = input_resource.memory_bytes();
        resource.compute_units = input_resource.compute_units();
        resource.utilization_percent = input_resource.utilization_percent();
        output->compute_resources.push_back(std::move(resource));
    }
    if (input.resources().has_network()) {
        NetworkRequirement network;
        if (input.resources().network().kind() != api::NETWORK_KIND_UNSPECIFIED) {
            NetworkKind kind;
            Status status = ParseNetworkKind(input.resources().network().kind(), &kind);
            if (!status.ok()) {
                return status;
            }
            network.kind = kind;
        }
        network.custom_kind = input.resources().network().custom_kind();
        network.fabric_id = input.resources().network().fabric_id();
        network.required_labels.insert(input.resources().network().required_labels().begin(),
                                       input.resources().network().required_labels().end());
        network.bandwidth_mbps = input.resources().network().bandwidth_mbps();
        network.max_latency_us = input.resources().network().max_latency_us();
        output->network = std::move(network);
    }
    return Status::Ok();
}

Status LeaseDuration(std::uint64_t input, std::chrono::milliseconds *output) {
    if (input == 0 || input > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return InvalidArgument("lease duration must be a positive signed 64-bit millisecond value");
    }
    *output = std::chrono::milliseconds(static_cast<std::int64_t>(input));
    return Status::Ok();
}

bool ComputeRequirementEqual(const ComputeRequirement &left, const ComputeRequirement &right) {
    return left.kind == right.kind && left.custom_kind == right.custom_kind && left.count == right.count &&
           left.minimum_tier == right.minimum_tier && left.profile == right.profile &&
           left.required_labels == right.required_labels && left.memory_bytes == right.memory_bytes &&
           left.compute_units == right.compute_units && left.utilization_percent == right.utilization_percent;
}

bool NetworkRequirementEqual(const NetworkRequirement &left, const NetworkRequirement &right) {
    return left.kind == right.kind && left.custom_kind == right.custom_kind && left.fabric_id == right.fabric_id &&
           left.required_labels == right.required_labels && left.bandwidth_mbps == right.bandwidth_mbps &&
           left.max_latency_us == right.max_latency_us;
}

bool TaskSpecEqual(const TaskSpec &left, const TaskSpec &right) {
    if (left.task_id != right.task_id || left.compute_priority != right.compute_priority ||
        left.compute_queue_seconds != right.compute_queue_seconds ||
        left.compute_idle_only != right.compute_idle_only ||
        left.process.argv != right.process.argv ||
        left.process.environment != right.process.environment ||
        left.process.working_directory != right.process.working_directory ||
        left.process.compute_session_digest != right.process.compute_session_digest ||
        left.cpu_core_count != right.cpu_core_count || left.memory_bytes != right.memory_bytes ||
        left.cpu_utilization_percent != right.cpu_utilization_percent ||
        left.compute_resources.size() != right.compute_resources.size() || left.network.has_value() != right.network.has_value()) {
        return false;
    }
    for (std::size_t index = 0; index < left.compute_resources.size(); ++index) {
        if (!ComputeRequirementEqual(left.compute_resources[index], right.compute_resources[index])) {
            return false;
        }
    }
    return !left.network.has_value() || NetworkRequirementEqual(*left.network, *right.network);
}

std::int64_t SaturatingAdd(std::int64_t left, std::int64_t right) {
    if (right > 0 && left > std::numeric_limits<std::int64_t>::max() - right) {
        return std::numeric_limits<std::int64_t>::max();
    }
    if (right < 0 && left < std::numeric_limits<std::int64_t>::min() - right) {
        return std::numeric_limits<std::int64_t>::min();
    }
    return left + right;
}

std::int64_t ToUnixMillis(TimePoint input, TimePoint monotonic_now, std::int64_t unix_now_ms) {
    const auto delta = std::chrono::duration_cast<std::chrono::milliseconds>(input - monotonic_now).count();
    return SaturatingAdd(unix_now_ms, delta);
}

void ComputeDescriptorToProto(const ComputeResourceDescriptor &input, api::ComputeResourceDescriptor *output) {
    output->set_resource_id(input.resource_id);
    output->set_kind(ToProto(input.kind));
    output->set_custom_kind(input.custom_kind);
    output->set_vendor(input.vendor);
    output->set_model(input.model);
    output->set_profile(input.profile);
    output->set_tier(ToProto(input.tier));
    output->mutable_labels()->insert(input.labels.begin(), input.labels.end());
    output->mutable_capacity()->set_memory_bytes(input.capacity.memory_bytes);
    output->mutable_capacity()->set_compute_units(input.capacity.compute_units);
    output->mutable_capacity()->set_utilization_percent(input.capacity.utilization_percent);
}

void NetworkDescriptorToProto(const NetworkChannelDescriptor &input, api::NetworkChannelDescriptor *output) {
    output->set_channel_id(input.channel_id);
    output->set_kind(ToProto(input.kind));
    output->set_custom_kind(input.custom_kind);
    output->set_fabric_id(input.fabric_id);
    output->set_bandwidth_mbps(input.bandwidth_mbps);
    output->set_latency_us(input.latency_us);
    output->mutable_labels()->insert(input.labels.begin(), input.labels.end());
}

bool NodeToProto(const NodeSnapshot &input, TimePoint monotonic_now, std::int64_t unix_now_ms, api::NodeRecord *output) {
    auto *node = output->mutable_node();
    node->set_node_id(input.descriptor.node_id);
    node->set_execution_model_version(input.descriptor.execution_model_version);
    if (!EndpointToProto(input.descriptor.endpoint, node->mutable_endpoint())) {
        return false;
    }
    node->set_cpu_core_count(input.descriptor.cpu_core_count);
    for (const std::uint32_t cpu_core_id : input.descriptor.cpu_core_ids) {
        node->add_cpu_core_ids(cpu_core_id);
    }
    node->set_memory_bytes(input.descriptor.memory_bytes);
    node->set_accepts_tasks(input.descriptor.accepts_tasks);
    node->set_compute_sessions_only(input.descriptor.compute_sessions_only);
    output->set_compute_retired(input.compute_retired);
    output->set_compute_drain_requested(input.compute_drain_requested);
    for (const auto &resource : input.compute_resources) {
        auto &usage = *output->add_compute_reservations();
        usage.set_resource_id(resource.descriptor.resource_id);
        auto *reserved = usage.mutable_reserved();
        reserved->set_memory_bytes(resource.used.memory_bytes);
        reserved->set_compute_units(resource.used.compute_units);
        reserved->set_utilization_percent(resource.used.utilization_percent);
    }
    for (const auto &resource : input.descriptor.compute_resources) {
        ComputeDescriptorToProto(resource, node->add_compute_resources());
    }
    for (const auto &channel : input.descriptor.network_channels) {
        NetworkDescriptorToProto(channel, node->add_network_channels());
    }
    output->set_health(ToProto(input.health));
    output->set_heartbeat_generation(input.heartbeat_generation);
    output->set_last_heartbeat_unix_ms(ToUnixMillis(input.last_heartbeat, monotonic_now, unix_now_ms));
    output->set_agent_instance_id(input.agent_instance_id);
    output->set_workload_health_error(input.workload_health_error);
    for (const auto &status : input.device_status) {
        auto *device = output->add_compute_resources();
        device->set_resource_id(status.resource_id);
        device->set_accepts_tasks(status.accepts_tasks);
        device->set_health_error(status.health_error);
    }
    return true;
}

void TaskSpecToProto(const TaskSpec &input, api::TaskSpec *output) {
    output->set_task_id(input.task_id);
    output->set_compute_priority(input.compute_priority);
    output->set_compute_queue_seconds(input.compute_queue_seconds);
    output->set_compute_idle_only(input.compute_idle_only);
    auto *process = output->mutable_process();
    for (const auto &argument : input.process.argv) {
        process->add_argv(argument);
    }
    process->mutable_environment()->insert(input.process.environment.begin(),
                                           input.process.environment.end());
    process->set_working_directory(input.process.working_directory);
    process->set_compute_session_digest(input.process.compute_session_digest);
    auto *resources = output->mutable_resources();
    resources->set_cpu_core_count(input.cpu_core_count);
    resources->set_cpu_utilization_percent(input.cpu_utilization_percent);
    resources->set_memory_bytes(input.memory_bytes);
    for (const auto &resource : input.compute_resources) {
        auto *proto_resource = resources->add_compute_resources();
        proto_resource->set_kind(ToProto(resource.kind));
        proto_resource->set_custom_kind(resource.custom_kind);
        proto_resource->set_count(resource.count);
        if (resource.minimum_tier.has_value()) {
            proto_resource->set_minimum_tier(ToProto(*resource.minimum_tier));
        }
        proto_resource->set_profile(resource.profile);
        proto_resource->mutable_required_labels()->insert(resource.required_labels.begin(), resource.required_labels.end());
        proto_resource->set_memory_bytes(resource.memory_bytes);
        proto_resource->set_compute_units(resource.compute_units);
        proto_resource->set_utilization_percent(resource.utilization_percent);
    }
    if (input.network.has_value()) {
        auto *network = resources->mutable_network();
        if (input.network->kind.has_value()) {
            network->set_kind(ToProto(*input.network->kind));
        }
        network->set_custom_kind(input.network->custom_kind);
        network->set_fabric_id(input.network->fabric_id);
        network->mutable_required_labels()->insert(input.network->required_labels.begin(), input.network->required_labels.end());
        network->set_bandwidth_mbps(input.network->bandwidth_mbps);
        network->set_max_latency_us(input.network->max_latency_us);
    }
}

void LeaseToProto(const Lease &input, TimePoint monotonic_now, std::int64_t unix_now_ms, api::Lease *output) {
    output->set_lease_id(input.lease_id);
    output->set_generation(input.generation);
    output->set_expires_at_unix_ms(ToUnixMillis(input.expires_at, monotonic_now, unix_now_ms));
    const auto remaining = input.expires_at - monotonic_now;
    if (remaining > MonotonicClock::duration::zero()) {
        auto remaining_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(remaining);
        if (remaining_ms == std::chrono::milliseconds::zero()) {
            remaining_ms = std::chrono::milliseconds(1);
        }
        output->set_remaining_duration_ms(
            static_cast<std::uint64_t>(remaining_ms.count()));
    }
}

void AllocationToProto(const Allocation &input, TimePoint monotonic_now, std::int64_t unix_now_ms, api::Allocation *output) {
    output->set_allocation_id(input.allocation_id);
    output->set_task_id(input.task_id);
    output->set_node_id(input.node_id);
    output->set_cpu_utilization_percent(input.cpu_utilization_percent);
    for (std::uint32_t core : input.cpu_core_ids) {
        output->add_cpu_core_ids(core);
    }
    output->set_memory_bytes(input.memory_bytes);
    for (const auto &resource : input.compute_resources) {
        auto *proto_resource = output->add_compute_resources();
        proto_resource->set_resource_id(resource.resource_id);
        proto_resource->set_kind(ToProto(resource.kind));
        proto_resource->set_custom_kind(resource.custom_kind);
        proto_resource->set_profile(resource.profile);
        proto_resource->set_tier(ToProto(resource.tier));
        proto_resource->set_memory_bytes(resource.memory_bytes);
        proto_resource->set_compute_units(resource.compute_units);
        proto_resource->set_utilization_percent(resource.utilization_percent);
    }
    LeaseToProto(input.lease, monotonic_now, unix_now_ms, output->mutable_lease());
    if (input.network.has_value()) {
        auto *network = output->mutable_network();
        network->set_channel_id(input.network->channel_id);
        network->set_kind(ToProto(input.network->kind));
        network->set_custom_kind(input.network->custom_kind);
        network->set_fabric_id(input.network->fabric_id);
        network->set_bandwidth_mbps(input.network->bandwidth_mbps);
    }
}

void PlacementToProto(const Allocation &input, api::TaskPlacement *output) {
    output->set_allocation_id(input.allocation_id);
    output->set_node_id(input.node_id);
    output->set_cpu_utilization_percent(input.cpu_utilization_percent);
    for (std::uint32_t core : input.cpu_core_ids) {
        output->add_cpu_core_ids(core);
    }
    output->set_memory_bytes(input.memory_bytes);
    for (const auto &resource : input.compute_resources) {
        auto *proto_resource = output->add_compute_resources();
        proto_resource->set_resource_id(resource.resource_id);
        proto_resource->set_kind(ToProto(resource.kind));
        proto_resource->set_custom_kind(resource.custom_kind);
        proto_resource->set_profile(resource.profile);
        proto_resource->set_tier(ToProto(resource.tier));
        proto_resource->set_memory_bytes(resource.memory_bytes);
        proto_resource->set_compute_units(resource.compute_units);
        proto_resource->set_utilization_percent(resource.utilization_percent);
    }
    if (input.network.has_value()) {
        auto *network = output->mutable_network();
        network->set_channel_id(input.network->channel_id);
        network->set_kind(ToProto(input.network->kind));
        network->set_custom_kind(input.network->custom_kind);
        network->set_fabric_id(input.network->fabric_id);
        network->set_bandwidth_mbps(input.network->bandwidth_mbps);
    }
}

void NodeCommandToProto(const NodeCommand &input, TimePoint monotonic_now,
                        std::int64_t unix_now_ms, api::NodeCommand *output) {
    output->set_command_id(input.command_id);
    output->set_sequence(input.sequence);
    output->set_node_id(input.node_id);
    output->set_agent_instance_id(input.agent_instance_id);
    if (input.kind == NodeCommandKind::kLaunchTask) {
        AllocationToProto(input.allocation, monotonic_now, unix_now_ms,
                          output->mutable_launch_task()->mutable_allocation());
        auto *process = output->mutable_launch_task()->mutable_process();
        for (const auto &argument : input.process.argv) {
            process->add_argv(argument);
        }
        process->mutable_environment()->insert(input.process.environment.begin(),
                                               input.process.environment.end());
        process->set_working_directory(input.process.working_directory);
        process->set_compute_session_digest(input.process.compute_session_digest);
        return;
    }
    if (input.kind == NodeCommandKind::kUpdateComputeShare) {
        if (!input.compute_share_update.has_value()) {
            return;
        }
        const TaskComputeShareUpdate &update = *input.compute_share_update;
        auto *command = output->mutable_update_compute_share();
        command->set_task_id(input.allocation.task_id);
        command->set_allocation_id(input.allocation.allocation_id);
        command->set_lease_generation(input.allocation.lease.generation);
        command->set_revision(update.revision);
        command->set_resource_id(update.resource_id);
        command->set_utilization_percent(
            update.target_utilization_percent);
        return;
    }
    auto *cancel = output->mutable_cancel_task();
    cancel->set_task_id(input.allocation.task_id);
    cancel->set_allocation_id(input.allocation.allocation_id);
    cancel->set_lease_generation(input.allocation.lease.generation);
}

void TaskToProto(const TaskSnapshot &input, TimePoint monotonic_now, std::int64_t unix_now_ms, api::TaskRecord *output) {
    TaskSpecToProto(input.spec, output->mutable_spec());
    output->set_state(ToProto(input.state));
    if (input.allocation.has_value()) {
        AllocationToProto(*input.allocation, monotonic_now, unix_now_ms, output->mutable_allocation());
    }
    const Allocation *placement =
        input.allocation.has_value()
            ? &*input.allocation
            : (input.last_allocation.has_value() ? &*input.last_allocation
                                                 : nullptr);
    if (placement != nullptr) {
        PlacementToProto(*placement, output->mutable_placement());
    }
    output->set_status_message(input.status_message);
    if (!input.spec.process.compute_session_digest.empty()) {
        auto &stats = *output->mutable_compute_progress();
        stats.set_input_bytes(input.compute_progress.input_bytes);
        stats.set_completed_batches(input.compute_progress.completed_batches);
        stats.set_slices(input.compute_progress.slices);
        stats.set_compute_ns(input.compute_progress.compute_ns);
        if (input.compute_progress.contended_ns) {
            stats.set_contended_ns(*input.compute_progress.contended_ns);
        }
        if (input.compute_progress.macs) {
            stats.set_macs(*input.compute_progress.macs);
        }
        stats.set_timer(input.compute_progress.timer);
    }
    if (input.compute_share_update.has_value()) {
        const TaskComputeShareUpdate &update =
            *input.compute_share_update;
        auto *proto_update = output->mutable_compute_share_update();
        proto_update->set_revision(update.revision);
        proto_update->set_allocation_id(update.allocation_id);
        proto_update->set_resource_id(update.resource_id);
        proto_update->set_previous_utilization_percent(
            update.previous_utilization_percent);
        proto_update->set_target_utilization_percent(
            update.target_utilization_percent);
        proto_update->set_state(ToProto(update.state));
        proto_update->set_message(update.message);
    }
}

} // namespace

ControllerServiceClock ControllerServiceClock::System() {
    ControllerServiceClock clock;
    clock.monotonic_now = []() { return MonotonicClock::now(); };
    clock.unix_now_ms = []() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    };
    return clock;
}

ControllerServiceImpl::ControllerServiceImpl(ResourceController &controller, ControllerServiceClock clock)
    : controller_(controller), clock_(std::move(clock)),
      coordinator_(controller_, command_queue_) {
    const ControllerServiceClock system_clock = ControllerServiceClock::System();
    if (!clock_.monotonic_now) {
        clock_.monotonic_now = system_clock.monotonic_now;
    }
    if (!clock_.unix_now_ms) {
        clock_.unix_now_ms = system_clock.unix_now_ms;
    }
    started_ = Now();
}

void ControllerServiceImpl::Maintain(
    TimePoint now, std::chrono::milliseconds heartbeat_timeout) {
    const std::size_t stale_nodes =
        controller_.MarkStaleNodes(now, heartbeat_timeout);
    const std::size_t expired_tasks = controller_.ExpireLeases(now);
    if (stale_nodes != 0) {
        ABSL_LOG(WARNING) << "nodes.stale count=" << stale_nodes;
    }
    if (expired_tasks != 0) {
        ABSL_LOG(WARNING) << "leases.expired count=" << expired_tasks;
    }
    coordinator_.Reconcile(now);
}

ControllerServiceImpl::CurrentTime ControllerServiceImpl::Now() const {
    return CurrentTime{clock_.monotonic_now(), clock_.unix_now_ms()};
}

void ControllerServiceImpl::RegisterNode(google::protobuf::RpcController *rpc_controller,
                                         const api::RegisterNodeRequest *request,
                                         api::RegisterNodeResponse *response,
                                         google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT, "register-node request and response are required");
        return;
    }
    if (!control_limits::IsStableIdentifier(
            request->agent_instance_id()) ||
        request->heartbeat_generation() == 0 ||
        (request->has_runtime_status() &&
         !ValidRuntimeStatus(request->runtime_status()))) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "registration identity, generation, or health diagnostic is invalid");
        return;
    }
    Status status = ValidateNodeProtoEnvelope(request->node());
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    NodeDescriptor node;
    status = NodeFromProto(request->node(), &node);
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    std::string workload_health_error;
    if (request->has_runtime_status()) {
        node.accepts_tasks = request->runtime_status().accepts_tasks();
        workload_health_error = request->runtime_status().health_error();
    }
    const CurrentTime now = Now();
    status = controller_.RegisterNode(
        node, request->agent_instance_id(), request->heartbeat_generation(),
        now.monotonic, std::move(workload_health_error),
        DeviceStatusFromProto(request->runtime_status()));
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    coordinator_.Reconcile(now.monotonic);
    const auto snapshot = controller_.GetNode(node.node_id);
    if (!snapshot.has_value() || !NodeToProto(*snapshot, now.monotonic, now.unix_ms, response->mutable_node())) {
        FailInternal(rpc_controller, "registered node could not be serialized");
        return;
    }
    ABSL_LOG(INFO) << "node.registered node=" << node.node_id
                   << " admission="
                   << AdmissionName(snapshot->descriptor.accepts_tasks);
    if (!snapshot->workload_health_error.empty()) {
        ABSL_LOG(WARNING) << "node.workload_unhealthy node="
                          << node.node_id << " error="
                          << snapshot->workload_health_error;
    }
}

void ControllerServiceImpl::Heartbeat(google::protobuf::RpcController *rpc_controller,
                                      const api::HeartbeatRequest *request,
                                      api::HeartbeatResponse *response,
                                      google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT, "heartbeat request and response are required");
        return;
    }
    if (!control_limits::IsStableIdentifier(request->node_id()) ||
        !control_limits::IsStableIdentifier(
            request->agent_instance_id()) ||
        request->heartbeat_generation() == 0 ||
        (request->has_runtime_status() &&
         !ValidRuntimeStatus(request->runtime_status()))) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "heartbeat identity, generation, or health diagnostic is invalid");
        return;
    }
    const auto previous = controller_.GetNode(request->node_id());
    const CurrentTime now = Now();
    std::optional<bool> accepts_tasks;
    std::string workload_health_error;
    if (request->has_runtime_status()) {
        accepts_tasks = request->runtime_status().accepts_tasks();
        workload_health_error = request->runtime_status().health_error();
    }
    if (request->retire_compute() && accepts_tasks.value_or(true)) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT, "final compute heartbeat must disable admission");
        return;
    }
    const Status status = request->retire_compute()
                              ? controller_.RetireComputeNode(request->node_id(), request->agent_instance_id(),
                                                              request->heartbeat_generation(), now.monotonic)
                              : controller_.Heartbeat(request->node_id(), request->agent_instance_id(),
                                                      request->heartbeat_generation(), now.monotonic, accepts_tasks,
                                                      std::move(workload_health_error),
                                                      DeviceStatusFromProto(request->runtime_status()));
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    coordinator_.Reconcile(now.monotonic);
    const auto snapshot = controller_.GetNode(request->node_id());
    if (!snapshot.has_value() || !NodeToProto(*snapshot, now.monotonic, now.unix_ms, response->mutable_node())) {
        FailInternal(rpc_controller, "heartbeat node could not be serialized");
        return;
    }
    if (!previous.has_value() ||
        previous->descriptor.accepts_tasks != snapshot->descriptor.accepts_tasks ||
        previous->workload_health_error != snapshot->workload_health_error) {
        ABSL_LOG(INFO) << "node.runtime_changed node=" << request->node_id()
                       << " admission="
                       << AdmissionName(snapshot->descriptor.accepts_tasks)
                       << " error="
                       << (snapshot->workload_health_error.empty()
                               ? "none"
                               : snapshot->workload_health_error);
    }
}

void ControllerServiceImpl::GetComputePool(google::protobuf::RpcController *rpc_controller,
                                           const api::GetComputePoolRequest *request,
                                           api::GetComputePoolResponse *response,
                                           google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT, "compute pool request and response are required");
        return;
    }
    const auto now = Now();
    MarkComputeSample(*response, started_.unix_ms, started_.monotonic, now.monotonic);
    for (const auto &item : controller_.GetComputePool(now.monotonic)) {
        auto &row = *response->add_groups();
        row.set_kind(wire::ToProto(item.kind));
        row.set_custom_kind(item.custom_kind);
        row.set_reference(item.reference);
        row.set_registered_devices(item.registered_devices);
        row.set_ready_low(item.ready_low);
        row.set_ready_medium(item.ready_medium);
        row.set_ready_high(item.ready_high);
        row.set_slots(item.slots);
        row.set_reserved_slots(item.reserved_slots);
        row.set_reserved_weight(item.reserved_weight);
        row.set_max_available_weight(item.max_available_weight);
        row.set_pending_sessions(item.pending_sessions);
        row.set_pending_weight(item.pending_weight);
        row.set_highest_pending_priority(item.highest_pending_priority);
        row.set_completed_batches_total(item.completed_batches_total);
        auto *service = row.mutable_service();
        service->set_timed_batches(item.service.timed_batches);
        service->set_compute_ns(item.service.compute_ns);
        service->set_contention_samples(item.service.contention_samples);
        service->set_contended_ns(item.service.contended_ns);
        if (item.highest_requested_tier) {
            row.set_highest_requested_tier(wire::ToProto(*item.highest_requested_tier));
        }
    }
}

void ControllerServiceImpl::ComputeAdmission(google::protobuf::RpcController *rpc_controller,
                                             const api::ComputeAdmissionRequest *request,
                                             api::ComputeAdmissionResponse *response,
                                             google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr || !control_limits::IsStableIdentifier(request->node_id())) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT, "a compute node ID is required");
        return;
    }
    std::optional<bool> drain;
    if (request->has_drain()) {
        drain = request->drain();
    }
    const auto result = controller_.ComputeAdmission(request->node_id(), drain);
    if (!result.status.ok()) {
        FailRpc(rpc_controller, result.status);
        return;
    }
    const auto now = Now();
    if (!NodeToProto(result.node, now.monotonic, now.unix_ms, response->mutable_node())) {
        FailInternal(rpc_controller, "compute node could not be serialized");
        return;
    }
    response->set_idle(result.idle);
    if (request->has_drain()) {
        ABSL_LOG(INFO) << "compute.admission node=" << request->node_id()
                       << " operator_drain=" << request->drain() << " idle=" << result.idle;
    }
}

void ControllerServiceImpl::ListNodes(
    google::protobuf::RpcController *rpc_controller,
    const api::ListNodesRequest *request, api::ListNodesResponse *response,
    google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "list-nodes request and response are required");
        return;
    }
    std::uint32_t page_size = 0;
    const Status pagination =
        ParseListPage(request->page_size(), request->page_token(), &page_size);
    if (!pagination.ok()) {
        FailRpc(rpc_controller, pagination);
        return;
    }
    const CurrentTime now = Now();
    const NodeSnapshotPage page =
        controller_.ListNodesPage(request->page_token(), page_size);
    std::size_t response_bytes = 0;
    std::string last_node_id;
    bool byte_limited = false;
    for (const auto &node : page.nodes) {
        api::NodeRecord record;
        if (!NodeToProto(node, now.monotonic, now.unix_ms, &record)) {
            FailInternal(rpc_controller,
                         "controller node inventory could not be serialized");
            return;
        }
        const std::size_t record_bytes = record.ByteSizeLong() + 16;
        if (!FitsListResponse(response_bytes, record_bytes)) {
            if (last_node_id.empty()) {
                FailInternal(rpc_controller,
                             "one node record exceeds the list response budget");
                return;
            }
            byte_limited = true;
            break;
        }
        response_bytes += record_bytes;
        last_node_id = node.descriptor.node_id;
        response->add_nodes()->Swap(&record);
    }
    if (byte_limited || page.next_node_id.has_value()) {
        response->set_next_page_token(last_node_id);
    }
}

void ControllerServiceImpl::SubmitTaskWithCpuUtilization(google::protobuf::RpcController *rpc_controller,
                                                         const api::SubmitTaskRequest *request,
                                                         api::SubmitTaskResponse *response,
                                                         google::protobuf::Closure *done) {
    if (request == nullptr || request->task().resources().cpu_utilization_percent() == 0) {
        brpc::ClosureGuard done_guard(done);
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "explicit CPU utilization is required by this submission method");
        return;
    }
    SubmitTask(rpc_controller, request, response, done);
}

void ControllerServiceImpl::SubmitTask(google::protobuf::RpcController *rpc_controller,
                                       const api::SubmitTaskRequest *request,
                                       api::SubmitTaskResponse *response,
                                       google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT, "submit-task request and response are required");
        return;
    }
    Status status = ValidateTaskProtoEnvelope(request->task());
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    TaskSpec task;
    status = TaskFromProto(request->task(), &task);
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    std::chrono::milliseconds lease_duration;
    status = LeaseDuration(request->lease_duration_ms(), &lease_duration);
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }

    const CurrentTime now = Now();
    status = coordinator_.SubmitTask(task, lease_duration, now.monotonic);
    const bool new_submission = status.ok();
    if (!status.ok() && status.code() != StatusCode::kAlreadyExists) {
        FailRpc(rpc_controller, status);
        return;
    }

    auto snapshot = controller_.GetTask(task.task_id);
    if (!snapshot.has_value()) {
        FailInternal(rpc_controller, "submitted task is missing from controller state");
        return;
    }
    if (!TaskSpecEqual(snapshot->spec, task)) {
        FailRpc(rpc_controller, api::ERROR_CODE_ALREADY_EXISTS, "task_id is already associated with a different task specification");
        return;
    }

    coordinator_.TryAcquireCompute(*snapshot, now.monotonic);
    snapshot = controller_.GetTask(task.task_id);
    if (!snapshot.has_value()) {
        FailInternal(rpc_controller, "submitted task is missing after scheduling");
        return;
    }
    TaskToProto(*snapshot, now.monotonic, now.unix_ms, response->mutable_task());
    if (new_submission) {
        ABSL_LOG(INFO) << "task.submitted task=" << task.task_id << " state="
                       << ShortEnumName(
                              api::TaskState_Name(ToProto(snapshot->state)))
                       << " placement="
                       << (snapshot->allocation.has_value()
                               ? snapshot->allocation->node_id
                               : "unallocated");
    }
}

void ControllerServiceImpl::GetTask(google::protobuf::RpcController *rpc_controller,
                                    const api::GetTaskRequest *request,
                                    api::GetTaskResponse *response,
                                    google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr ||
        !control_limits::IsStableIdentifier(request->task_id())) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "task_id must contain 1 to 255 bytes");
        return;
    }
    const auto snapshot = controller_.GetTask(request->task_id());
    if (!snapshot.has_value()) {
        FailRpc(rpc_controller, api::ERROR_CODE_NOT_FOUND, "task is not submitted");
        return;
    }
    const CurrentTime now = Now();
    TaskToProto(*snapshot, now.monotonic, now.unix_ms, response->mutable_task());
}

void ControllerServiceImpl::ListTasks(
    google::protobuf::RpcController *rpc_controller,
    const api::ListTasksRequest *request, api::ListTasksResponse *response,
    google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "list-tasks request and response are required");
        return;
    }
    std::uint32_t page_size = 0;
    const Status pagination =
        ParseListPage(request->page_size(), request->page_token(), &page_size);
    if (!pagination.ok()) {
        FailRpc(rpc_controller, pagination);
        return;
    }
    const CurrentTime now = Now();
    const TaskSnapshotPage page =
        controller_.ListTasksPage(request->page_token(), page_size, request->active_compute_only());
    response->set_active_compute_only(request->active_compute_only());
    if (request->active_compute_only()) {
        MarkComputeSample(*response, started_.unix_ms, started_.monotonic, now.monotonic);
    }
    std::size_t response_bytes = 0;
    std::string last_task_id;
    bool byte_limited = false;
    for (const auto &task : page.tasks) {
        api::TaskRecord record;
        TaskToProto(task, now.monotonic, now.unix_ms, &record);
        const std::size_t record_bytes = record.ByteSizeLong() + 16;
        if (!FitsListResponse(response_bytes, record_bytes)) {
            if (last_task_id.empty()) {
                FailInternal(rpc_controller,
                             "one task record exceeds the list response budget");
                return;
            }
            byte_limited = true;
            break;
        }
        response_bytes += record_bytes;
        last_task_id = task.spec.task_id;
        response->add_tasks()->Swap(&record);
    }
    if (byte_limited || page.next_task_id.has_value()) {
        response->set_next_page_token(last_task_id);
    }
}

void ControllerServiceImpl::CancelTask(google::protobuf::RpcController *rpc_controller,
                                       const api::CancelTaskRequest *request,
                                       api::CancelTaskResponse *response,
                                       google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr ||
        !control_limits::IsStableIdentifier(request->task_id())) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "cancel-task request, response, and bounded task_id are required");
        return;
    }
    TaskCancellationSnapshot receipt;
    const Status status = controller_.CancelTask({request->task_id(), "canceled by client"}, &receipt);
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    if (receipt.task.allocation && !receipt.agent_instance_id.empty()) {
        command_queue_.EnqueueCancel(*receipt.task.allocation, receipt.agent_instance_id);
    }
    const CurrentTime now = Now();
    TaskToProto(receipt.task, now.monotonic, now.unix_ms, response->mutable_task());
    coordinator_.Reconcile(now.monotonic);
    ABSL_LOG(INFO) << "task.cancel_requested task=" << request->task_id()
                   << " state=" << ShortEnumName(api::TaskState_Name(ToProto(receipt.task.state)));
}

void ControllerServiceImpl::UpdateTaskComputeShare(
    google::protobuf::RpcController *rpc_controller,
    const api::UpdateTaskComputeShareRequest *request,
    api::UpdateTaskComputeShareResponse *response,
    google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "compute-share update request and response are required");
        return;
    }

    const CurrentTime request_time = Now();
    const TaskComputeShareUpdateResult result =
        controller_.StageTaskComputeShareUpdate(
            {request->task_id(), request->resource_id(),
             request->utilization_percent(),
             request->expected_revision()},
            request_time.monotonic);
    if (!result.status.ok()) {
        coordinator_.Reconcile(request_time.monotonic);
        FailRpc(rpc_controller, result.status);
        return;
    }
    if (!result.update.has_value()) {
        FailInternal(rpc_controller,
                     "successful compute-share update returned no state");
        return;
    }

    auto snapshot = controller_.GetTask(request->task_id());
    if (!snapshot.has_value()) {
        FailInternal(rpc_controller,
                     "updated task is missing from controller state");
        return;
    }
    if (result.command_required) {
        if (!snapshot->allocation.has_value()) {
            FailInternal(rpc_controller,
                         "running task lost its compute-share allocation");
            return;
        }
        const auto node =
            controller_.GetNode(snapshot->allocation->node_id);
        if (!node.has_value()) {
            FailInternal(rpc_controller,
                         "allocated node is missing during compute-share update");
            return;
        }
        command_queue_.EnqueueComputeShareUpdate(
            *snapshot->allocation, *result.update,
            node->agent_instance_id);
    }

    snapshot = controller_.GetTask(request->task_id());
    if (!snapshot.has_value()) {
        FailInternal(rpc_controller,
                     "updated task is missing after command creation");
        return;
    }
    if (!snapshot->compute_share_update ||
        snapshot->compute_share_update->revision != result.update->revision) {
        // A fast acknowledgement and another writer may have raced the
        // reply. Never tell the first writer to follow the second revision.
        FailRpc(rpc_controller, api::ERROR_CODE_FAILED_PRECONDITION,
                "compute-share revision changed before confirmation; check task status");
        return;
    }
    TaskToProto(*snapshot, request_time.monotonic, request_time.unix_ms,
                response->mutable_task());
    ABSL_LOG(INFO) << "task.compute_share_requested task="
                   << request->task_id() << " resource="
                   << result.update->resource_id << " previous="
                   << result.update->previous_utilization_percent
                   << " target="
                   << result.update->target_utilization_percent
                   << " revision=" << result.update->revision;
}

void ControllerServiceImpl::RenewLease(google::protobuf::RpcController *rpc_controller,
                                       const api::RenewLeaseRequest *request,
                                       api::RenewLeaseResponse *response,
                                       google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr ||
        !control_limits::IsStableIdentifier(request->task_id()) ||
        request->lease_generation() == 0) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "renew-lease request, response, bounded task_id, and generation are required");
        return;
    }
    std::chrono::milliseconds lease_duration;
    Status status = LeaseDuration(request->lease_duration_ms(), &lease_duration);
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    const CurrentTime now = Now();
    const LeaseResult renewal =
        controller_.RenewLease(request->task_id(), request->lease_generation(), lease_duration, now.monotonic);
    if (!renewal.status.ok()) {
        coordinator_.Reconcile(now.monotonic);
        FailRpc(rpc_controller, renewal.status);
        return;
    }
    if (!renewal.lease.has_value()) {
        FailInternal(rpc_controller, "successful lease renewal returned no lease");
        return;
    }
    LeaseToProto(*renewal.lease, now.monotonic, now.unix_ms, response->mutable_lease());
}

void ControllerServiceImpl::ReportTaskState(google::protobuf::RpcController *rpc_controller,
                                            const api::ReportTaskStateRequest *request,
                                            api::ReportTaskStateResponse *response,
                                            google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT, "task-state request and response are required");
        return;
    }
    if (!control_limits::IsStableIdentifier(request->task_id()) ||
        request->lease_generation() == 0 ||
        !control_limits::IsDiagnostic(request->message())) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "task-state identity, generation, or diagnostic is invalid");
        return;
    }
    TaskState state{TaskState::kPending};
    Status status = ParseTaskState(request->state(), &state);
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    const CurrentTime now = Now();
    const auto previous = controller_.GetTask(request->task_id());
    status = controller_.ReportTaskState(request->task_id(), request->lease_generation(), state, now.monotonic, request->message());
    if (!status.ok()) {
        const auto canonical = controller_.GetTask(request->task_id());
        const bool canonical_terminal =
            canonical.has_value() &&
            canonical->last_allocation_generation ==
                request->lease_generation() &&
            (canonical->state == TaskState::kSucceeded ||
             canonical->state == TaskState::kFailed ||
             canonical->state == TaskState::kCanceled ||
             canonical->state == TaskState::kExpired);
        if (status.code() == StatusCode::kFailedPrecondition &&
            canonical_terminal) {
            response->set_disposition(
                api::TASK_STATE_REPORT_DISPOSITION_SUPERSEDED);
            TaskToProto(*canonical, now.monotonic, now.unix_ms,
                        response->mutable_task());
            coordinator_.Reconcile(now.monotonic);
            return;
        }
        FailRpc(rpc_controller, status);
        return;
    }
    const auto snapshot = controller_.GetTask(request->task_id());
    if (!snapshot.has_value()) {
        FailInternal(rpc_controller, "reported task is missing from controller state");
        return;
    }
    const bool duplicate =
        previous.has_value() && previous->state == state &&
        previous->last_allocation_generation == request->lease_generation();
    response->set_disposition(
        duplicate ? api::TASK_STATE_REPORT_DISPOSITION_DUPLICATE
                  : api::TASK_STATE_REPORT_DISPOSITION_APPLIED);
    TaskToProto(*snapshot, now.monotonic, now.unix_ms, response->mutable_task());
    if (!duplicate) {
        const Allocation *placement =
            snapshot->allocation.has_value()
                ? &*snapshot->allocation
                : (snapshot->last_allocation.has_value()
                       ? &*snapshot->last_allocation
                       : nullptr);
        ABSL_LOG(INFO) << "task.state_changed task=" << request->task_id()
                       << " state="
                       << ShortEnumName(
                              api::TaskState_Name(ToProto(snapshot->state)))
                       << " node="
                       << (placement == nullptr ? "unallocated"
                                                : placement->node_id)
                       << " allocation="
                       << (placement == nullptr ? "none"
                                                : placement->allocation_id)
                       << " cpu_cores="
                       << (placement == nullptr
                               ? 0
                               : placement->cpu_core_ids.size())
                       << " memory_bytes="
                       << (placement == nullptr ? 0
                                                : placement->memory_bytes)
                       << " compute_resources="
                       << (placement == nullptr
                               ? 0
                               : placement->compute_resources.size())
                       << " status="
                       << (snapshot->status_message.empty()
                               ? "none"
                               : snapshot->status_message);
    }
    coordinator_.Reconcile(now.monotonic);
}

void ControllerServiceImpl::PollNodeCommands(
    google::protobuf::RpcController *rpc_controller,
    const api::PollNodeCommandsRequest *request,
    api::PollNodeCommandsResponse *response, google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr ||
        !control_limits::IsStableIdentifier(request->node_id()) ||
        !control_limits::IsStableIdentifier(request->agent_instance_id()) ||
        request->max_commands() == 0 ||
        request->max_commands() > kMaximumPolledCommands ||
        request->wait_timeout_ms() > kMaximumPollWaitMilliseconds) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "node_id, agent_instance_id, max_commands 1..16, and wait_timeout_ms <= 30000 are required");
        return;
    }
    Status status =
        controller_.ValidateAgentSession(request->node_id(), request->agent_instance_id());
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }

    CurrentTime now = Now();
    controller_.ExpireLeases(now.monotonic);
    coordinator_.Reconcile(now.monotonic);
    const NodeCommandTarget target{request->node_id(), request->agent_instance_id()};
    const auto commands = command_queue_.Poll(
        target, request->max_commands(),
        std::chrono::milliseconds(request->wait_timeout_ms()));

    status = controller_.ValidateAgentSession(request->node_id(), request->agent_instance_id());
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }
    now = Now();
    controller_.ExpireLeases(now.monotonic);
    coordinator_.Reconcile(now.monotonic);
    for (const auto &command : commands) {
        NodeCommand delivery = command;
        if (command.kind == NodeCommandKind::kLaunchTask) {
            const auto task = controller_.GetTask(command.allocation.task_id);
            const bool current = task.has_value() && task->allocation.has_value() &&
                                 (task->state == TaskState::kAllocated ||
                                  task->state == TaskState::kRunning) &&
                                 task->allocation->allocation_id == command.allocation.allocation_id &&
                                 task->allocation->lease.generation ==
                                     command.allocation.lease.generation &&
                                 now.monotonic < task->allocation->lease.expires_at;
            if (!current) {
                command_queue_.Discard(command.command_id);
                continue;
            }
            delivery.allocation = *task->allocation;
        } else if (command.kind == NodeCommandKind::kCancelTask && command.allocation.compute_session) {
            // The lease may have expired while this long poll was returning.
            const auto task = controller_.GetTask(command.allocation.task_id);
            if (!task || task->state != TaskState::kCanceling || !task->allocation ||
                task->allocation->allocation_id != command.allocation.allocation_id) {
                command_queue_.Discard(command.command_id);
                continue;
            }
        } else if (command.kind ==
                   NodeCommandKind::kUpdateComputeShare) {
            const auto task =
                controller_.GetTask(command.allocation.task_id);
            const bool current =
                task.has_value() && task->state == TaskState::kRunning &&
                task->allocation.has_value() &&
                task->allocation->allocation_id ==
                    command.allocation.allocation_id &&
                task->compute_share_update.has_value() &&
                command.compute_share_update.has_value() &&
                task->compute_share_update->state ==
                    TaskComputeShareUpdateState::kPending &&
                task->compute_share_update->revision ==
                    command.compute_share_update->revision;
            if (!current) {
                command_queue_.Discard(command.command_id);
                continue;
            }
        }
        NodeCommandToProto(delivery, now.monotonic, now.unix_ms,
                           response->add_commands());
    }
}

void ControllerServiceImpl::AckNodeCommand(
    google::protobuf::RpcController *rpc_controller,
    const api::AckNodeCommandRequest *request,
    api::AckNodeCommandResponse *response, google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    if (request == nullptr || response == nullptr ||
        !control_limits::IsStableIdentifier(request->node_id()) ||
        !control_limits::IsStableIdentifier(
            request->agent_instance_id()) ||
        !control_limits::IsStableIdentifier(request->command_id()) ||
        !control_limits::IsDiagnostic(request->message()) ||
        request->sequence() == 0 ||
        request->result() == api::NODE_COMMAND_RESULT_UNSPECIFIED) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "node, agent instance, bounded command identity and diagnostic, sequence, and result are required");
        return;
    }
    if (request->result() != api::NODE_COMMAND_RESULT_APPLIED &&
        request->result() != api::NODE_COMMAND_RESULT_REJECTED) {
        FailRpc(rpc_controller, api::ERROR_CODE_INVALID_ARGUMENT,
                "node command result is invalid");
        return;
    }
    Status status =
        controller_.ValidateAgentSession(request->node_id(), request->agent_instance_id());
    if (!status.ok()) {
        FailRpc(rpc_controller, status);
        return;
    }

    const NodeCommandOutcome outcome =
        request->result() == api::NODE_COMMAND_RESULT_APPLIED
            ? NodeCommandOutcome::kApplied
            : NodeCommandOutcome::kRejected;
    const NodeCommandAcknowledgement acknowledgement{
        {request->node_id(), request->agent_instance_id()}, request->command_id(), request->sequence(), outcome};
    const AcknowledgementClaim claim =
        command_queue_.ClaimAcknowledgement(acknowledgement);
    if (claim.state == AcknowledgementClaimState::kDuplicate) {
        response->set_acknowledged_sequence(request->sequence());
        response->set_duplicate(true);
        return;
    }
    if (claim.state == AcknowledgementClaimState::kMissing) {
        FailRpc(rpc_controller, api::ERROR_CODE_NOT_FOUND, "node command is not pending");
        return;
    }
    if (claim.state == AcknowledgementClaimState::kConflict) {
        FailRpc(rpc_controller, api::ERROR_CODE_FAILED_PRECONDITION,
                "node command acknowledgement does not match its delivery");
        return;
    }
    if (claim.state == AcknowledgementClaimState::kInProgress || !claim.command.has_value()) {
        FailRpc(rpc_controller, api::ERROR_CODE_FAILED_PRECONDITION,
                "node command acknowledgement is already in progress");
        return;
    }

    const NodeCommand &command = *claim.command;
    const TimePoint acknowledgement_time = Now().monotonic;
    if (command.kind == NodeCommandKind::kCancelTask &&
        outcome == NodeCommandOutcome::kRejected) {
        command_queue_.ReleaseAcknowledgement(command.command_id);
        FailRpc(rpc_controller, api::ERROR_CODE_FAILED_PRECONDITION,
                "a rejected cancellation remains pending for retry");
        return;
    }
    if (command.kind == NodeCommandKind::kLaunchTask) {
        const TaskState state = outcome == NodeCommandOutcome::kApplied
                                    ? TaskState::kRunning
                                    : TaskState::kFailed;
        const std::string message = request->message().empty()
                                        ? (outcome == NodeCommandOutcome::kApplied
                                               ? "node command applied"
                                               : "node command rejected")
                                        : request->message();
        status = controller_.ReportTaskState(command.allocation.task_id,
                                             command.allocation.lease.generation, state,
                                             acknowledgement_time, message);
        if (!status.ok() && outcome == NodeCommandOutcome::kApplied) {
            const auto task = controller_.GetTask(command.allocation.task_id);
            const bool terminal =
                task.has_value() &&
                task->last_allocation_generation ==
                    command.allocation.lease.generation &&
                (task->state == TaskState::kSucceeded ||
                 task->state == TaskState::kFailed ||
                 task->state == TaskState::kCanceled ||
                 task->state == TaskState::kExpired);
            if (terminal) {
                status = Status::Ok();
            }
        }
        if (!status.ok()) {
            command_queue_.ReleaseAcknowledgement(command.command_id);
            FailRpc(rpc_controller, status);
            return;
        }
    } else if (command.kind == NodeCommandKind::kUpdateComputeShare) {
        if (!command.compute_share_update.has_value()) {
            command_queue_.ReleaseAcknowledgement(command.command_id);
            FailInternal(rpc_controller,
                         "compute-share command is missing its update state");
            return;
        }
        status = controller_.ResolveTaskComputeShareUpdate(
            command.allocation.task_id,
            command.allocation.allocation_id,
            command.compute_share_update->revision,
            outcome == NodeCommandOutcome::kApplied,
            acknowledgement_time,
            request->message());
        if (!status.ok()) {
            command_queue_.ReleaseAcknowledgement(command.command_id);
            FailRpc(rpc_controller, status);
            return;
        }
    } else {
        const std::string message = request->message().empty()
                                        ? "node cancellation applied"
                                        : request->message();
        status = controller_.ReportTaskState(command.allocation.task_id,
                                             command.allocation.lease.generation,
                                             TaskState::kCanceled,
                                             acknowledgement_time,
                                             message);
        if (!status.ok()) {
            const auto task = controller_.GetTask(command.allocation.task_id);
            if (task.has_value() &&
                task->last_allocation_generation ==
                    command.allocation.lease.generation &&
                task->state == TaskState::kExpired) {
                status = Status::Ok();
            }
        }
        if (!status.ok()) {
            command_queue_.ReleaseAcknowledgement(command.command_id);
            FailRpc(rpc_controller, status);
            return;
        }
    }

    command_queue_.CompleteAcknowledgement(command.command_id, outcome);
    coordinator_.Reconcile(acknowledgement_time);
    response->set_acknowledged_sequence(command.sequence);
    response->set_duplicate(false);
    ABSL_LOG(INFO) << "command.acknowledged node=" << request->node_id()
                   << " command=" << command.command_id << " result="
                   << ShortEnumName(
                          api::NodeCommandResult_Name(request->result()));
}

} // namespace drex::controller
