#pragma once

#include "client/control_api.h"

#include <brpc/channel.h>

#include <cstdint>
#include <string>

namespace drex::client {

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
    [[nodiscard]] ComputePoolCallResult GetComputePool() override;
    [[nodiscard]] ComputeAdmissionCallResult ComputeAdmission(
        const ::drex::control::v1::ComputeAdmissionRequest &request) override;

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
