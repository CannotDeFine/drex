#pragma once

#include "agent/controller_client.h"
#include "common/resource_model.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace drex::agent {

enum class AgentStepKind : std::uint8_t {
    kRegistered,
    kHeartbeatSent,
    kRetry,
};

struct AgentStepResult {
    AgentStepKind kind{AgentStepKind::kRetry};
    ControllerCallResult call;
};

enum class AgentConnectionState : std::uint8_t {
    kStarting,
    kRegistered,
    kRetrying,
    kStopped,
};

struct AgentRuntimeSnapshot {
    std::string node_id;
    std::string agent_instance_id;
    AgentConnectionState connection_state{AgentConnectionState::kStarting};
    std::uint64_t heartbeat_generation{1};
    int last_error_code{0};
    std::string last_error;
};

using AgentStepObserver = std::function<void(const AgentStepResult &)>;
using AgentAdmissionSource = std::function<AgentAdmissionStatus()>;

// Single-threaded registration/heartbeat state machine. Serialize Step calls;
// AgentRuntime provides its worker loop. The Controller client is borrowed.
class AgentSession {
  public:
    AgentSession(resource::NodeDescriptor inventory, std::string agent_instance_id,
                 ControllerClient &controller_client,
                 AgentAdmissionSource admission_source = {});

    // Perform one RPC, registering or sending the next heartbeat. Its timeout
    // is owned by the supplied Controller client.
    // Failed calls retain retryable state rather than inventing remote success.
    [[nodiscard]] AgentStepResult Step();
    [[nodiscard]] bool registered() const;
    [[nodiscard]] std::uint64_t heartbeat_generation() const;
    [[nodiscard]] const std::string &node_id() const;
    [[nodiscard]] const std::string &agent_instance_id() const;

  private:
    resource::NodeDescriptor inventory_;
    std::string agent_instance_id_;
    ControllerClient &controller_client_;
    AgentAdmissionSource admission_source_;
    AgentAdmissionStatus admission_;
    std::uint64_t heartbeat_generation_{1};
    bool registered_{false};
};

struct AgentRuntimeOptions {
    std::chrono::milliseconds heartbeat_interval{5'000};
    std::chrono::milliseconds retry_interval{1'000};
};

// Owns one session worker; session and observer dependencies must remain valid
// until Stop/destruction returns. Observers run on the worker, not the caller.
// They must not throw or invoke lifecycle methods on this runtime.
class AgentRuntime {
  public:
    AgentRuntime(AgentSession &session, AgentRuntimeOptions options = {}, AgentStepObserver observer = {});
    ~AgentRuntime();

    AgentRuntime(const AgentRuntime &) = delete;
    AgentRuntime &operator=(const AgentRuntime &) = delete;

    // Reject invalid intervals or an already running worker.
    [[nodiscard]] bool Start();
    // Join from the owning thread, never from the worker's observer callback.
    void Stop();
    // Return a synchronized copy without issuing an RPC.
    [[nodiscard]] AgentRuntimeSnapshot Snapshot() const;

  private:
    void Run();

    AgentSession &session_;
    AgentRuntimeOptions options_;
    AgentStepObserver observer_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    AgentRuntimeSnapshot snapshot_;
    bool running_{false};
    bool stop_requested_{false};
    std::thread thread_;
};

[[nodiscard]] std::string GenerateAgentInstanceId();

} // namespace drex::agent
