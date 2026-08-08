#include "agent/agent_runtime.h"

#include "drex/control/v1/controller.pb.h"

#include <array>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <utility>

namespace drex::agent {

AgentSession::AgentSession(resource::NodeDescriptor inventory, std::string agent_instance_id,
                           ControllerClient &controller_client)
    : inventory_(std::move(inventory)), agent_instance_id_(std::move(agent_instance_id)),
      controller_client_(controller_client) {}

AgentStepResult AgentSession::Step() {
    if (!registered_) {
        ControllerCallResult call =
            controller_client_.RegisterNode(inventory_, agent_instance_id_, heartbeat_generation_);
        if (call.ok()) {
            registered_ = true;
            return {AgentStepKind::kRegistered, std::move(call)};
        }
        return {AgentStepKind::kRetry, std::move(call)};
    }

    if (heartbeat_generation_ == std::numeric_limits<std::uint64_t>::max()) {
        registered_ = false;
        return {AgentStepKind::kRetry,
                ControllerCallResult::Failure(::drex::control::v1::ERROR_CODE_FAILED_PRECONDITION,
                                              "heartbeat generation is exhausted")};
    }

    const std::uint64_t next_generation = heartbeat_generation_ + 1;
    ControllerCallResult call =
        controller_client_.Heartbeat(inventory_.node_id, agent_instance_id_, next_generation);
    if (call.ok()) {
        heartbeat_generation_ = next_generation;
        return {AgentStepKind::kHeartbeatSent, std::move(call)};
    }
    if (call.error_code == ::drex::control::v1::ERROR_CODE_NOT_FOUND ||
        call.error_code == ::drex::control::v1::ERROR_CODE_FAILED_PRECONDITION) {
        registered_ = false;
    }
    return {AgentStepKind::kRetry, std::move(call)};
}

bool AgentSession::registered() const { return registered_; }

std::uint64_t AgentSession::heartbeat_generation() const { return heartbeat_generation_; }

const std::string &AgentSession::node_id() const { return inventory_.node_id; }

const std::string &AgentSession::agent_instance_id() const { return agent_instance_id_; }

AgentRuntime::AgentRuntime(AgentSession &session, AgentRuntimeOptions options)
    : session_(session), options_(options) {}

AgentRuntime::~AgentRuntime() { Stop(); }

bool AgentRuntime::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ || options_.heartbeat_interval <= std::chrono::milliseconds::zero() ||
        options_.retry_interval <= std::chrono::milliseconds::zero()) {
        return false;
    }
    stop_requested_ = false;
    running_ = true;
    thread_ = std::thread([this]() { Run(); });
    return true;
}

void AgentRuntime::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        stop_requested_ = true;
    }
    wakeup_.notify_one();
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
}

void AgentRuntime::Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_requested_) {
        lock.unlock();
        const AgentStepResult result = session_.Step();
        lock.lock();
        const auto delay = result.call.ok() ? options_.heartbeat_interval : options_.retry_interval;
        wakeup_.wait_for(lock, delay, [this]() { return stop_requested_; });
    }
}

std::string GenerateAgentInstanceId() {
    std::random_device random;
    std::array<std::uint32_t, 4> words{};
    for (auto &word : words) {
        word = random();
    }

    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (std::size_t index = 0; index < words.size(); ++index) {
        if (index != 0) {
            output << '-';
        }
        output << std::setw(8) << words[index];
    }
    return output.str();
}

} // namespace drex::agent
