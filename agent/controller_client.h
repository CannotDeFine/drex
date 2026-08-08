#pragma once

#include "common/resource_model.h"

#include <brpc/channel.h>

#include <cstdint>
#include <string>

namespace drex::agent {

struct ControllerCallResult {
    int error_code{0};
    std::string message;

    [[nodiscard]] bool ok() const;

    static ControllerCallResult Success();
    static ControllerCallResult Failure(int error_code, std::string message);
};

class ControllerClient {
  public:
    virtual ~ControllerClient() = default;

    [[nodiscard]] virtual ControllerCallResult RegisterNode(const resource::NodeDescriptor &node,
                                                            const std::string &agent_instance_id,
                                                            std::uint64_t heartbeat_generation) = 0;
    [[nodiscard]] virtual ControllerCallResult Heartbeat(const std::string &node_id,
                                                         const std::string &agent_instance_id,
                                                         std::uint64_t heartbeat_generation) = 0;
};

struct BrpcControllerClientOptions {
    std::string controller_address;
    std::int32_t timeout_ms{3'000};
    std::int32_t max_retry{0};
};

class BrpcControllerClient final : public ControllerClient {
  public:
    explicit BrpcControllerClient(BrpcControllerClientOptions options);

    [[nodiscard]] bool ready() const;
    [[nodiscard]] const std::string &initialization_error() const;

    [[nodiscard]] ControllerCallResult RegisterNode(const resource::NodeDescriptor &node,
                                                    const std::string &agent_instance_id,
                                                    std::uint64_t heartbeat_generation) override;
    [[nodiscard]] ControllerCallResult Heartbeat(const std::string &node_id,
                                                 const std::string &agent_instance_id,
                                                 std::uint64_t heartbeat_generation) override;

  private:
    brpc::Channel channel_;
    std::string initialization_error_;
};

} // namespace drex::agent
