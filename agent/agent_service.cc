#include "agent/agent_service.h"

#include <brpc/closure_guard.h>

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

AgentServiceImpl::AgentServiceImpl(const AgentRuntime &runtime) : runtime_(runtime) {}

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
}

} // namespace drex::agent
