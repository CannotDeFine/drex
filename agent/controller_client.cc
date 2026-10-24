#include "agent/controller_client.h"
#include "common/rpc_transport.h"

#include "drex/control/v1/controller.pb.h"

#include <brpc/controller.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace drex::agent {
namespace {

namespace api = ::drex::control::v1;

api::ComputeKind ToProto(resource::ComputeKind kind) {
    switch (kind) {
    case resource::ComputeKind::kCpu:
        return api::COMPUTE_KIND_CPU;
    case resource::ComputeKind::kGpu:
        return api::COMPUTE_KIND_GPU;
    case resource::ComputeKind::kNpu:
        return api::COMPUTE_KIND_NPU;
    case resource::ComputeKind::kFpga:
        return api::COMPUTE_KIND_FPGA;
    case resource::ComputeKind::kDpu:
        return api::COMPUTE_KIND_DPU;
    case resource::ComputeKind::kAsic:
        return api::COMPUTE_KIND_ASIC;
    case resource::ComputeKind::kCustom:
        return api::COMPUTE_KIND_CUSTOM;
    }
    return api::COMPUTE_KIND_UNSPECIFIED;
}

api::ComputeTier ToProto(resource::ComputeTier tier) {
    switch (tier) {
    case resource::ComputeTier::kLow:
        return api::COMPUTE_TIER_LOW;
    case resource::ComputeTier::kMedium:
        return api::COMPUTE_TIER_MEDIUM;
    case resource::ComputeTier::kHigh:
        return api::COMPUTE_TIER_HIGH;
    }
    return api::COMPUTE_TIER_UNSPECIFIED;
}

api::NetworkKind ToProto(resource::NetworkKind kind) {
    switch (kind) {
    case resource::NetworkKind::kEthernet:
        return api::NETWORK_KIND_ETHERNET;
    case resource::NetworkKind::kInfiniBand:
        return api::NETWORK_KIND_INFINIBAND;
    case resource::NetworkKind::kRoce:
        return api::NETWORK_KIND_ROCE;
    case resource::NetworkKind::kPcie:
        return api::NETWORK_KIND_PCIE;
    case resource::NetworkKind::kCxl:
        return api::NETWORK_KIND_CXL;
    case resource::NetworkKind::kCustom:
        return api::NETWORK_KIND_CUSTOM;
    }
    return api::NETWORK_KIND_UNSPECIFIED;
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
    if (host.empty() || parsed.ec != std::errc{} || parsed.ptr != port_text.data() + port_text.size() ||
        port == 0 || port > 65'535) {
        return false;
    }
    output->set_host(host.data(), host.size());
    output->set_port(port);
    return true;
}

bool NodeToProto(const resource::NodeDescriptor &input, api::NodeDescriptor *output) {
    output->set_node_id(input.node_id);
    output->set_execution_model_version(input.execution_model_version);
    if (!EndpointToProto(input.endpoint, output->mutable_endpoint())) {
        return false;
    }
    output->set_cpu_core_count(input.cpu_core_count);
    for (const std::uint32_t cpu_core_id : input.cpu_core_ids) {
        output->add_cpu_core_ids(cpu_core_id);
    }
    output->set_memory_bytes(input.memory_bytes);
    output->set_accepts_tasks(input.accepts_tasks);
    for (const auto &resource : input.compute_resources) {
        auto *proto_resource = output->add_compute_resources();
        proto_resource->set_resource_id(resource.resource_id);
        proto_resource->set_kind(ToProto(resource.kind));
        proto_resource->set_custom_kind(resource.custom_kind);
        proto_resource->set_vendor(resource.vendor);
        proto_resource->set_model(resource.model);
        proto_resource->set_profile(resource.profile);
        proto_resource->set_tier(ToProto(resource.tier));
        proto_resource->mutable_labels()->insert(resource.labels.begin(), resource.labels.end());
        proto_resource->mutable_capacity()->set_memory_bytes(resource.capacity.memory_bytes);
        proto_resource->mutable_capacity()->set_compute_units(resource.capacity.compute_units);
        proto_resource->mutable_capacity()->set_utilization_percent(resource.capacity.utilization_percent);
    }
    for (const auto &channel : input.network_channels) {
        auto *proto_channel = output->add_network_channels();
        proto_channel->set_channel_id(channel.channel_id);
        proto_channel->set_kind(ToProto(channel.kind));
        proto_channel->set_custom_kind(channel.custom_kind);
        proto_channel->set_fabric_id(channel.fabric_id);
        proto_channel->set_bandwidth_mbps(channel.bandwidth_mbps);
        proto_channel->set_latency_us(channel.latency_us);
        proto_channel->mutable_labels()->insert(channel.labels.begin(), channel.labels.end());
    }
    return true;
}

ControllerCallResult RpcResult(const brpc::Controller &rpc) {
    if (!rpc.Failed()) {
        return ControllerCallResult::Success();
    }
    return ControllerCallResult::Failure(rpc.ErrorCode(), rpc.ErrorText());
}

} // namespace

bool ControllerCallResult::ok() const { return error_code == 0; }

ControllerCallResult ControllerCallResult::Success() { return {}; }

ControllerCallResult ControllerCallResult::Failure(int error_code, std::string message) {
    return {error_code, std::move(message)};
}

BrpcControllerClient::BrpcControllerClient(
    const BrpcControllerClientOptions &options) {
    if (options.controller_address.empty()) {
        initialization_error_ = "controller address must not be empty";
        return;
    }
    if (options.timeout_ms <= 0 || options.max_retry < 0) {
        initialization_error_ = "RPC timeout must be positive and max_retry must not be negative";
        return;
    }

    brpc::ChannelOptions channel_options;
    channel_options.protocol = "baidu_std";
    channel_options.timeout_ms = options.timeout_ms;
    channel_options.max_retry = options.max_retry;
    initialization_error_ = drex::rpc::ConfigureChannelTransport(options.rpc_transport, &channel_options);
    if (!initialization_error_.empty()) {
        return;
    }
    timeout_ms_ = options.timeout_ms;
    if (channel_.Init(options.controller_address.c_str(), "", &channel_options) != 0) {
        initialization_error_ = "failed to initialize bRPC channel to " + options.controller_address;
    }
}

bool BrpcControllerClient::ready() const { return initialization_error_.empty(); }

const std::string &BrpcControllerClient::initialization_error() const { return initialization_error_; }

ControllerCallResult BrpcControllerClient::RegisterNode(const resource::NodeDescriptor &node,
                                                        const std::string &agent_instance_id,
                                                        std::uint64_t heartbeat_generation,
                                                        const AgentAdmissionStatus &admission) {
    if (!ready()) {
        return ControllerCallResult::Failure(-1, initialization_error_);
    }

    api::RegisterNodeRequest request;
    if (!NodeToProto(node, request.mutable_node())) {
        return ControllerCallResult::Failure(api::ERROR_CODE_INVALID_ARGUMENT,
                                             "agent endpoint must be host:port or [IPv6]:port");
    }
    request.set_agent_instance_id(agent_instance_id);
    request.set_heartbeat_generation(heartbeat_generation);
    // Remain drained until the Controller acknowledges the execution model.
    // Legacy controllers discard the version field; they must never allocate
    // work to an Agent whose device admission they cannot interpret.
    request.mutable_node()->set_accepts_tasks(
        node.execution_model_version == 0 && admission.accepts_tasks);
    request.mutable_runtime_status()->set_accepts_tasks(
        node.execution_model_version == 0 && admission.accepts_tasks);
    request.mutable_runtime_status()->set_health_error(admission.health_error);
    for (const auto &status : admission.device_status) {
        auto *device = request.mutable_runtime_status()->add_compute_resources();
        device->set_resource_id(status.resource_id);
        device->set_accepts_tasks(status.accepts_tasks);
        device->set_health_error(status.health_error);
    }

    api::RegisterNodeResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.RegisterNode(&rpc, &request, &response, nullptr);
    if (!rpc.Failed() && response.node().node().execution_model_version() !=
                             node.execution_model_version) {
        return ControllerCallResult::Failure(api::ERROR_CODE_FAILED_PRECONDITION,
                                             "Controller does not support this Agent execution model; upgrade Controller first");
    }
    return RpcResult(rpc);
}

ControllerCallResult BrpcControllerClient::Heartbeat(
    const AgentHeartbeat &heartbeat) {
    if (!ready()) {
        return ControllerCallResult::Failure(-1, initialization_error_);
    }

    api::HeartbeatRequest request;
    request.set_node_id(heartbeat.node_id);
    request.set_agent_instance_id(heartbeat.agent_instance_id);
    request.set_heartbeat_generation(heartbeat.generation);
    request.mutable_runtime_status()->set_accepts_tasks(
        heartbeat.admission.accepts_tasks);
    request.mutable_runtime_status()->set_health_error(
        heartbeat.admission.health_error);
    for (const auto &status : heartbeat.admission.device_status) {
        auto *device = request.mutable_runtime_status()->add_compute_resources();
        device->set_resource_id(status.resource_id);
        device->set_accepts_tasks(status.accepts_tasks);
        device->set_health_error(status.health_error);
    }

    api::HeartbeatResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.Heartbeat(&rpc, &request, &response, nullptr);
    return RpcResult(rpc);
}

NodeCommandPollResult BrpcControllerClient::PollNodeCommands(
    const NodeCommandPollRequest &input) {
    if (!ready()) {
        return {ControllerCallResult::Failure(-1, initialization_error_), {}};
    }
    if (input.wait_timeout_ms > 30'000) {
        return {ControllerCallResult::Failure(api::ERROR_CODE_INVALID_ARGUMENT,
                                              "command poll wait must not exceed 30000 ms"),
                {}};
    }

    api::PollNodeCommandsRequest request;
    request.set_node_id(input.node_id);
    request.set_agent_instance_id(input.agent_instance_id);
    request.set_max_commands(input.max_commands);
    request.set_wait_timeout_ms(input.wait_timeout_ms);

    api::PollNodeCommandsResponse response;
    brpc::Controller rpc;
    constexpr std::int32_t kPollTransportAllowanceMilliseconds = 1'000;
    const auto poll_timeout =
        static_cast<std::int32_t>(input.wait_timeout_ms) +
        kPollTransportAllowanceMilliseconds;
    rpc.set_timeout_ms(std::max(timeout_ms_, poll_timeout));
    api::ControllerService_Stub stub(&channel_);
    stub.PollNodeCommands(&rpc, &request, &response, nullptr);
    ControllerCallResult call = RpcResult(rpc);
    if (!call.ok()) {
        return {std::move(call), {}};
    }

    std::vector<api::NodeCommand> commands;
    commands.reserve(static_cast<std::size_t>(response.commands_size()));
    for (const auto &command : response.commands()) {
        commands.push_back(command);
    }
    return {std::move(call), std::move(commands)};
}

ControllerCallResult BrpcControllerClient::AckNodeCommand(
    const NodeCommandAcknowledgement &input) {
    if (!ready()) {
        return ControllerCallResult::Failure(-1, initialization_error_);
    }

    api::AckNodeCommandRequest request;
    request.set_node_id(input.node_id);
    request.set_agent_instance_id(input.agent_instance_id);
    request.set_command_id(input.command_id);
    request.set_sequence(input.sequence);
    request.set_result(input.result);
    request.set_message(input.message);

    api::AckNodeCommandResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.AckNodeCommand(&rpc, &request, &response, nullptr);
    return RpcResult(rpc);
}

ControllerCallResult BrpcControllerClient::ReportTaskState(
    const TaskStateReport &input) {
    if (!ready()) {
        return ControllerCallResult::Failure(-1, initialization_error_);
    }

    api::ReportTaskStateRequest request;
    request.set_task_id(input.task_id);
    request.set_lease_generation(input.lease_generation);
    request.set_state(input.state);
    request.set_message(input.message);

    api::ReportTaskStateResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.ReportTaskState(&rpc, &request, &response, nullptr);
    return RpcResult(rpc);
}

LeaseRenewalResult BrpcControllerClient::RenewLease(
    const LeaseRenewalRequest &input) {
    if (!ready()) {
        return {ControllerCallResult::Failure(-1, initialization_error_), 0,
                std::chrono::milliseconds::zero()};
    }
    if (input.task_id.empty() || input.lease_generation == 0 ||
        input.lease_duration <= std::chrono::milliseconds::zero()) {
        return {ControllerCallResult::Failure(
                    api::ERROR_CODE_INVALID_ARGUMENT,
                    "lease renewal requires task identity, generation, and duration"),
                0, std::chrono::milliseconds::zero()};
    }

    api::RenewLeaseRequest request;
    request.set_task_id(input.task_id);
    request.set_lease_generation(input.lease_generation);
    request.set_lease_duration_ms(
        static_cast<std::uint64_t>(input.lease_duration.count()));
    api::RenewLeaseResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.RenewLease(&rpc, &request, &response, nullptr);
    ControllerCallResult call = RpcResult(rpc);
    if (!call.ok()) {
        return {std::move(call), 0, std::chrono::milliseconds::zero()};
    }
    if (!response.has_lease() || response.lease().generation() == 0 ||
        response.lease().remaining_duration_ms() == 0 ||
        response.lease().remaining_duration_ms() >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max())) {
        return {ControllerCallResult::Failure(
                    api::ERROR_CODE_INTERNAL,
                    "Controller returned an invalid renewed lease"),
                0, std::chrono::milliseconds::zero()};
    }
    return {ControllerCallResult::Success(), response.lease().generation(),
            std::chrono::milliseconds(static_cast<std::int64_t>(
                response.lease().remaining_duration_ms()))};
}

} // namespace drex::agent
