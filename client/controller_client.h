#pragma once

#include "drex/control/v1/controller.pb.h"

#include <brpc/channel.h>

#include <cstdint>
#include <string>

namespace drex::client {

struct ControllerCallStatus {
    int error_code{0};
    std::string message;

    [[nodiscard]] bool ok() const;

    static ControllerCallStatus Success();
    static ControllerCallStatus Failure(int error_code, std::string message);
};

struct TaskCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::TaskRecord task;
};

struct NodeListCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::ListNodesResponse response;
};

struct TaskListCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::ListTasksResponse response;
};

// Client-to-Controller API only; implementations never contact Agents directly.
// Results separate RPC/application failure from the returned protobuf payload.
class ControllerClient {
  public:
    virtual ~ControllerClient() = default;

    [[nodiscard]] virtual TaskCallResult SubmitTask(
        const ::drex::control::v1::SubmitTaskRequest &request) = 0;
    [[nodiscard]] virtual NodeListCallResult ListNodes(
        const ::drex::control::v1::ListNodesRequest &request) = 0;
    [[nodiscard]] virtual TaskCallResult GetTask(const std::string &task_id) = 0;
    [[nodiscard]] virtual TaskListCallResult ListTasks(
        const ::drex::control::v1::ListTasksRequest &request) = 0;
    [[nodiscard]] virtual TaskCallResult CancelTask(const std::string &task_id) = 0;
    [[nodiscard]] virtual TaskCallResult UpdateTaskComputeShare(
        const ::drex::control::v1::UpdateTaskComputeShareRequest &request) = 0;
};

struct BrpcControllerClientOptions {
    std::string controller_address;
    std::int32_t timeout_ms{3'000};
    std::int32_t max_retry{0};
    std::string rpc_transport{"tcp"};
};

// Owns its bRPC channel and configured transport policy. Construction configures
// the channel but ready() is not proof of reachability or RDMA negotiation.
class BrpcControllerClient final : public ControllerClient {
  public:
    explicit BrpcControllerClient(const BrpcControllerClientOptions &options);

    [[nodiscard]] bool ready() const;
    [[nodiscard]] const std::string &initialization_error() const;

    [[nodiscard]] TaskCallResult SubmitTask(
        const ::drex::control::v1::SubmitTaskRequest &request) override;
    [[nodiscard]] NodeListCallResult ListNodes(
        const ::drex::control::v1::ListNodesRequest &request) override;
    [[nodiscard]] TaskCallResult GetTask(const std::string &task_id) override;
    [[nodiscard]] TaskListCallResult ListTasks(
        const ::drex::control::v1::ListTasksRequest &request) override;
    [[nodiscard]] TaskCallResult CancelTask(const std::string &task_id) override;
    [[nodiscard]] TaskCallResult UpdateTaskComputeShare(
        const ::drex::control::v1::UpdateTaskComputeShareRequest &request) override;

  private:
    brpc::Channel channel_;
    std::string initialization_error_;
};

} // namespace drex::client
