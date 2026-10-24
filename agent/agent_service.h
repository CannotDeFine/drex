#pragma once

#include "agent/agent_runtime.h"
#include "drex/agent/v1/agent.pb.h"

#include <cstddef>
#include <functional>
#include <string>

namespace drex::agent {

struct AgentWorkloadStatus {
    bool accepts_tasks{false};
    std::string health_error;
    std::size_t pending_task_results{0};
    std::size_t rejected_task_results{0};
    std::size_t active_task_leases{0};
    std::vector<resource::ComputeResourceStatus> device_status{};
};

using AgentWorkloadStatusSource = std::function<AgentWorkloadStatus()>;

class AgentServiceImpl final : public ::drex::agent::v1::AgentService {
  public:
    explicit AgentServiceImpl(
        const AgentRuntime &runtime,
        AgentWorkloadStatusSource workload_status = {});

    void GetStatus(google::protobuf::RpcController *rpc_controller,
                   const ::drex::agent::v1::GetStatusRequest *request,
                   ::drex::agent::v1::GetStatusResponse *response,
                   google::protobuf::Closure *done) override;

  private:
    const AgentRuntime &runtime_;
    AgentWorkloadStatusSource workload_status_;
};

} // namespace drex::agent
