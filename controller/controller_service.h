#pragma once

#include "controller/controller_coordinator.h"
#include "controller/resource_controller.h"
#include "drex/control/v1/controller.pb.h"

#include <cstdint>
#include <chrono>
#include <functional>

namespace drex::controller {

struct ControllerServiceClock {
    std::function<TimePoint()> monotonic_now;
    std::function<std::int64_t()> unix_now_ms;

    static ControllerServiceClock System();
};

class ControllerServiceImpl final : public ::drex::control::v1::ControllerService {
  public:
    explicit ControllerServiceImpl(ResourceController &controller,
                                   ControllerServiceClock clock = ControllerServiceClock::System());

    void Maintain(TimePoint now, std::chrono::milliseconds heartbeat_timeout);

    void RegisterNode(google::protobuf::RpcController *rpc_controller,
                      const ::drex::control::v1::RegisterNodeRequest *request,
                      ::drex::control::v1::RegisterNodeResponse *response,
                      google::protobuf::Closure *done) override;
    void Heartbeat(google::protobuf::RpcController *rpc_controller,
                   const ::drex::control::v1::HeartbeatRequest *request,
                   ::drex::control::v1::HeartbeatResponse *response,
                   google::protobuf::Closure *done) override;
    void GetComputePool(google::protobuf::RpcController *rpc_controller,
                        const ::drex::control::v1::GetComputePoolRequest *request,
                        ::drex::control::v1::GetComputePoolResponse *response,
                        google::protobuf::Closure *done) override;
    void ComputeAdmission(google::protobuf::RpcController *rpc_controller,
                          const ::drex::control::v1::ComputeAdmissionRequest *request,
                          ::drex::control::v1::ComputeAdmissionResponse *response,
                          google::protobuf::Closure *done) override;
    void ListNodes(google::protobuf::RpcController *rpc_controller,
                   const ::drex::control::v1::ListNodesRequest *request,
                   ::drex::control::v1::ListNodesResponse *response,
                   google::protobuf::Closure *done) override;
    void SubmitTask(google::protobuf::RpcController *rpc_controller,
                    const ::drex::control::v1::SubmitTaskRequest *request,
                    ::drex::control::v1::SubmitTaskResponse *response,
                    google::protobuf::Closure *done) override;
    void SubmitTaskWithCpuUtilization(google::protobuf::RpcController *rpc_controller,
                                      const ::drex::control::v1::SubmitTaskRequest *request,
                                      ::drex::control::v1::SubmitTaskResponse *response,
                                      google::protobuf::Closure *done) override;
    void GetTask(google::protobuf::RpcController *rpc_controller,
                 const ::drex::control::v1::GetTaskRequest *request,
                 ::drex::control::v1::GetTaskResponse *response,
                 google::protobuf::Closure *done) override;
    void ListTasks(google::protobuf::RpcController *rpc_controller,
                   const ::drex::control::v1::ListTasksRequest *request,
                   ::drex::control::v1::ListTasksResponse *response,
                   google::protobuf::Closure *done) override;
    void CancelTask(google::protobuf::RpcController *rpc_controller,
                    const ::drex::control::v1::CancelTaskRequest *request,
                    ::drex::control::v1::CancelTaskResponse *response,
                    google::protobuf::Closure *done) override;
    void UpdateTaskComputeShare(
        google::protobuf::RpcController *rpc_controller,
        const ::drex::control::v1::UpdateTaskComputeShareRequest *request,
        ::drex::control::v1::UpdateTaskComputeShareResponse *response,
        google::protobuf::Closure *done) override;
    void RenewLease(google::protobuf::RpcController *rpc_controller,
                    const ::drex::control::v1::RenewLeaseRequest *request,
                    ::drex::control::v1::RenewLeaseResponse *response,
                    google::protobuf::Closure *done) override;
    void ReportTaskState(google::protobuf::RpcController *rpc_controller,
                         const ::drex::control::v1::ReportTaskStateRequest *request,
                         ::drex::control::v1::ReportTaskStateResponse *response,
                         google::protobuf::Closure *done) override;
    void PollNodeCommands(google::protobuf::RpcController *rpc_controller,
                          const ::drex::control::v1::PollNodeCommandsRequest *request,
                          ::drex::control::v1::PollNodeCommandsResponse *response,
                          google::protobuf::Closure *done) override;
    void AckNodeCommand(google::protobuf::RpcController *rpc_controller,
                        const ::drex::control::v1::AckNodeCommandRequest *request,
                        ::drex::control::v1::AckNodeCommandResponse *response,
                        google::protobuf::Closure *done) override;

  private:
    struct CurrentTime {
        TimePoint monotonic;
        std::int64_t unix_ms{0};
    };

    [[nodiscard]] CurrentTime Now() const;

    ResourceController &controller_;
    ControllerServiceClock clock_;
    CurrentTime started_;
    NodeCommandQueue command_queue_;
    ControllerCoordinator coordinator_;
};

} // namespace drex::controller
