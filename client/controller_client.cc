#include "client/controller_client.h"
#include "common/rpc_transport.h"

#include <brpc/controller.h>

#include <utility>

namespace drex::client {
namespace {

namespace api = ::drex::control::v1;

ControllerCallStatus RpcStatus(const brpc::Controller &rpc) {
    if (!rpc.Failed()) {
        return ControllerCallStatus::Success();
    }
    return ControllerCallStatus::Failure(rpc.ErrorCode(), rpc.ErrorText());
}

TaskCallResult Unavailable(const std::string &message) {
    return {ControllerCallStatus::Failure(-1, message), {}};
}

NodeListCallResult UnavailableNodeList(const std::string &message) {
    return {ControllerCallStatus::Failure(-1, message), {}};
}

TaskListCallResult UnavailableTaskList(const std::string &message) {
    return {ControllerCallStatus::Failure(-1, message), {}};
}

TaskCallResult MissingTaskResponse() {
    return {ControllerCallStatus::Failure(api::ERROR_CODE_INTERNAL,
                                          "Controller returned an empty task response"),
            {}};
}

} // namespace

BrpcControllerClient::BrpcControllerClient(
    const BrpcControllerClientOptions &options) {
    if (options.controller_address.empty()) {
        initialization_error_ = "controller address must not be empty";
        return;
    }
    if (options.timeout_ms <= 0 || options.max_retry < 0) {
        initialization_error_ =
            "RPC timeout must be positive and max_retry must not be negative";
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
    if (channel_.Init(options.controller_address.c_str(), "", &channel_options) !=
        0) {
        initialization_error_ =
            "failed to initialize bRPC channel to " + options.controller_address;
    }
}

bool BrpcControllerClient::ready() const { return initialization_error_.empty(); }

const std::string &BrpcControllerClient::initialization_error() const {
    return initialization_error_;
}

TaskCallResult BrpcControllerClient::SubmitTask(
    const api::SubmitTaskRequest &request) {
    if (!ready()) {
        return Unavailable(initialization_error_);
    }

    api::SubmitTaskResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    if (request.task().resources().cpu_utilization_percent() != 0) {
        stub.SubmitTaskWithCpuUtilization(&rpc, &request, &response, nullptr);
    } else {
        stub.SubmitTask(&rpc, &request, &response, nullptr);
    }
    ControllerCallStatus call = RpcStatus(rpc);
    if (!call.ok()) {
        return {std::move(call), {}};
    }
    if (!response.has_task()) {
        return MissingTaskResponse();
    }
    return {std::move(call), std::move(*response.mutable_task())};
}

TaskCallResult BrpcControllerClient::GetTask(const std::string &task_id) {
    if (!ready()) {
        return Unavailable(initialization_error_);
    }

    api::GetTaskRequest request;
    request.set_task_id(task_id);
    api::GetTaskResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.GetTask(&rpc, &request, &response, nullptr);
    ControllerCallStatus call = RpcStatus(rpc);
    if (!call.ok()) {
        return {std::move(call), {}};
    }
    if (!response.has_task()) {
        return MissingTaskResponse();
    }
    return {std::move(call), std::move(*response.mutable_task())};
}

ComputePoolCallResult BrpcControllerClient::GetComputePool() {
    if (!ready()) {
        return {ControllerCallStatus::Failure(-1, initialization_error_), {}};
    }
    api::GetComputePoolRequest request;
    api::GetComputePoolResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.GetComputePool(&rpc, &request, &response, nullptr);
    return {RpcStatus(rpc), std::move(response)};
}

ComputeAdmissionCallResult BrpcControllerClient::ComputeAdmission(const api::ComputeAdmissionRequest &request) {
    if (!ready()) {
        return {ControllerCallStatus::Failure(-1, initialization_error_), {}};
    }
    api::ComputeAdmissionResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.ComputeAdmission(&rpc, &request, &response, nullptr);
    return {RpcStatus(rpc), std::move(response)};
}

NodeListCallResult BrpcControllerClient::ListNodes(
    const api::ListNodesRequest &request) {
    if (!ready()) {
        return UnavailableNodeList(initialization_error_);
    }

    api::ListNodesResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.ListNodes(&rpc, &request, &response, nullptr);
    ControllerCallStatus call = RpcStatus(rpc);
    if (!call.ok()) {
        return {std::move(call), {}};
    }
    return {std::move(call), std::move(response)};
}

TaskListCallResult BrpcControllerClient::ListTasks(
    const api::ListTasksRequest &request) {
    if (!ready()) {
        return UnavailableTaskList(initialization_error_);
    }

    api::ListTasksResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.ListTasks(&rpc, &request, &response, nullptr);
    ControllerCallStatus call = RpcStatus(rpc);
    if (!call.ok()) {
        return {std::move(call), {}};
    }
    return {std::move(call), std::move(response)};
}

TaskCallResult BrpcControllerClient::CancelTask(const std::string &task_id) {
    if (!ready()) {
        return Unavailable(initialization_error_);
    }

    api::CancelTaskRequest request;
    request.set_task_id(task_id);
    api::CancelTaskResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.CancelTask(&rpc, &request, &response, nullptr);
    ControllerCallStatus call = RpcStatus(rpc);
    if (!call.ok()) {
        return {std::move(call), {}};
    }
    if (!response.has_task()) {
        return MissingTaskResponse();
    }
    return {std::move(call), std::move(*response.mutable_task())};
}

TaskCallResult BrpcControllerClient::UpdateTaskComputeShare(
    const api::UpdateTaskComputeShareRequest &request) {
    if (!ready()) {
        return Unavailable(initialization_error_);
    }

    api::UpdateTaskComputeShareResponse response;
    brpc::Controller rpc;
    api::ControllerService_Stub stub(&channel_);
    stub.UpdateTaskComputeShare(&rpc, &request, &response, nullptr);
    ControllerCallStatus call = RpcStatus(rpc);
    if (!call.ok()) {
        return {std::move(call), {}};
    }
    if (!response.has_task()) {
        return MissingTaskResponse();
    }
    return {std::move(call), std::move(*response.mutable_task())};
}

} // namespace drex::client
