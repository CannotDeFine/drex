#pragma once

#include "common/resource_model.h"
#include "drex/control/v1/controller.pb.h"

#include <brpc/channel.h>

#include <cstdint>
#include <string>
#include <vector>

namespace drex::agent {

struct ControllerCallResult {
    int error_code{0};
    std::string message;

    [[nodiscard]] bool ok() const;

    static ControllerCallResult Success();
    static ControllerCallResult Failure(int error_code, std::string message);
};

struct NodeCommandPollRequest {
    std::string node_id;
    std::string agent_instance_id;
    std::uint32_t max_commands{1};
    std::uint32_t wait_timeout_ms{0};
};

struct NodeCommandPollResult {
    ControllerCallResult call;
    std::vector<::drex::control::v1::NodeCommand> commands;
};

struct NodeCommandAcknowledgement {
    std::string node_id;
    std::string agent_instance_id;
    std::string command_id;
    std::uint64_t sequence{0};
    ::drex::control::v1::NodeCommandResult result{
        ::drex::control::v1::NODE_COMMAND_RESULT_UNSPECIFIED};
    std::string message;
};

struct TaskStateReport {
    std::string task_id;
    std::uint64_t lease_generation{0};
    ::drex::control::v1::TaskState state{
        ::drex::control::v1::TASK_STATE_UNSPECIFIED};
    std::string message;
};

struct AgentHeartbeat {
    std::string node_id;
    std::string agent_instance_id;
    std::uint64_t generation{0};
};

class ControllerClient {
  public:
    virtual ~ControllerClient() = default;

    [[nodiscard]] virtual ControllerCallResult RegisterNode(const resource::NodeDescriptor &node,
                                                            const std::string &agent_instance_id,
                                                            std::uint64_t heartbeat_generation) = 0;
    [[nodiscard]] virtual ControllerCallResult Heartbeat(
        const AgentHeartbeat &heartbeat) = 0;
    [[nodiscard]] virtual NodeCommandPollResult PollNodeCommands(
        const NodeCommandPollRequest &request) = 0;
    [[nodiscard]] virtual ControllerCallResult AckNodeCommand(
        const NodeCommandAcknowledgement &acknowledgement) = 0;
    [[nodiscard]] virtual ControllerCallResult ReportTaskState(
        const TaskStateReport &report) = 0;
};

struct BrpcControllerClientOptions {
    std::string controller_address;
    std::int32_t timeout_ms{3'000};
    std::int32_t max_retry{0};
};

class BrpcControllerClient final : public ControllerClient {
  public:
    explicit BrpcControllerClient(const BrpcControllerClientOptions &options);

    [[nodiscard]] bool ready() const;
    [[nodiscard]] const std::string &initialization_error() const;

    [[nodiscard]] ControllerCallResult RegisterNode(const resource::NodeDescriptor &node,
                                                    const std::string &agent_instance_id,
                                                    std::uint64_t heartbeat_generation) override;
    [[nodiscard]] ControllerCallResult Heartbeat(
        const AgentHeartbeat &heartbeat) override;
    [[nodiscard]] NodeCommandPollResult PollNodeCommands(
        const NodeCommandPollRequest &request) override;
    [[nodiscard]] ControllerCallResult AckNodeCommand(
        const NodeCommandAcknowledgement &acknowledgement) override;
    [[nodiscard]] ControllerCallResult ReportTaskState(
        const TaskStateReport &report) override;

  private:
    brpc::Channel channel_;
    std::string initialization_error_;
    std::int32_t timeout_ms_{3'000};
};

} // namespace drex::agent
