#pragma once

#include "agent/agent_runtime.h"
#include "drex/agent/v1/agent.pb.h"

namespace drex::agent {

class AgentServiceImpl final : public ::drex::agent::v1::AgentService {
  public:
    explicit AgentServiceImpl(const AgentRuntime &runtime);

    void GetStatus(google::protobuf::RpcController *rpc_controller,
                   const ::drex::agent::v1::GetStatusRequest *request,
                   ::drex::agent::v1::GetStatusResponse *response,
                   google::protobuf::Closure *done) override;

  private:
    const AgentRuntime &runtime_;
};

} // namespace drex::agent
