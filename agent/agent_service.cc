#include "agent/agent_service.h"

#include <brpc/closure_guard.h>

#include <utility>

namespace drex::agent {
namespace {

namespace api = ::drex::agent::v1;

api::ConnectionState ToProto(AgentConnectionState state) {
    switch (state) {
    case AgentConnectionState::kStarting:
        return api::CONNECTION_STATE_STARTING;
    case AgentConnectionState::kRegistered:
        return api::CONNECTION_STATE_REGISTERED;
    case AgentConnectionState::kRetrying:
        return api::CONNECTION_STATE_RETRYING;
    case AgentConnectionState::kStopped:
        return api::CONNECTION_STATE_STOPPED;
    }
    return api::CONNECTION_STATE_UNSPECIFIED;
}

} // namespace

AgentServiceImpl::AgentServiceImpl(
    const AgentRuntime &runtime, AgentWorkloadStatusSource workload_status)
    : runtime_(runtime), workload_status_(std::move(workload_status)) {}

void AgentServiceImpl::GetStatus(google::protobuf::RpcController *rpc_controller,
                                 const api::GetStatusRequest *request,
                                 api::GetStatusResponse *response,
                                 google::protobuf::Closure *done) {
    brpc::ClosureGuard done_guard(done);
    (void)rpc_controller;
    if (request == nullptr || response == nullptr) {
        return;
    }

    const AgentRuntimeSnapshot snapshot = runtime_.Snapshot();
    response->set_node_id(snapshot.node_id);
    response->set_agent_instance_id(snapshot.agent_instance_id);
    response->set_connection_state(ToProto(snapshot.connection_state));
    response->set_heartbeat_generation(snapshot.heartbeat_generation);
    response->set_last_error_code(snapshot.last_error_code);
    response->set_last_error(snapshot.last_error);
    if (workload_status_) {
        const AgentWorkloadStatus workload = workload_status_();
        response->set_accepts_tasks(workload.accepts_tasks);
        response->set_workload_health_error(workload.health_error);
        response->set_pending_task_results(workload.pending_task_results);
        response->set_rejected_task_results(workload.rejected_task_results);
        response->set_active_task_leases(workload.active_task_leases);
        for (const auto &status : workload.device_status) {
            auto *device = response->add_compute_resources();
            device->set_resource_id(status.resource_id);
            device->set_accepts_tasks(status.accepts_tasks);
            device->set_health_error(status.health_error);
        }
    }
}

} // namespace drex::agent
