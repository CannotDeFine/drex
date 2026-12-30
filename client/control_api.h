#pragma once

#include "drex/control/v1/controller.pb.h"

#include <string>
#include <utility>

namespace drex::client {

struct ControllerCallStatus {
    int error_code{0};
    std::string message;

    [[nodiscard]] bool ok() const { return error_code == 0; }

    static ControllerCallStatus Success() { return {}; }
    static ControllerCallStatus Failure(int error_code, std::string message) {
        return {error_code, std::move(message)};
    }
};

struct TaskCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::TaskRecord task;
};

struct NodeListCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::ListNodesResponse response;
};

struct ComputeAdmissionCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::ComputeAdmissionResponse response;
};

struct ComputePoolCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::GetComputePoolResponse response;
};

struct TaskListCallResult {
    ControllerCallStatus call;
    ::drex::control::v1::ListTasksResponse response;
};

class ControllerClient {
  public:
    virtual ~ControllerClient() = default;
    [[nodiscard]] virtual ComputePoolCallResult GetComputePool() = 0;
    [[nodiscard]] virtual ComputeAdmissionCallResult ComputeAdmission(
        const ::drex::control::v1::ComputeAdmissionRequest &) {
        return {ControllerCallStatus::Failure(-1, "compute admission control is not supported"), {}};
    }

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

} // namespace drex::client
