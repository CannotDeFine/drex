#pragma once

#include "agent/command_executor.h"
#include "agent/scheduling/weighted_dispatcher.h"
#include "common/resource_model.h"
#include "compute/operations.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace brpc {
class Channel;
}

namespace drex::compute {

class Service final : public agent::NodeCommandExecutor {
  public:
    using Reporter = std::function<agent::ControllerCallResult(const agent::TaskStateReport &)>;
    Service(Backend &backend, const resource::NodeDescriptor &node, Reporter report,
            const OperatorRegistry *operators = nullptr);
    ~Service() override;
    agent::CommandExecutionResult Launch(const control::v1::LaunchTaskCommand &launch) override;
    agent::CommandExecutionResult Cancel(const control::v1::CancelTaskCommand &cancel) override;
    void Step(brpc::Channel &channel, const v1::PollRequest &identity);
    agent::CommandExecutionResult UpdateComputeShare(const control::v1::UpdateTaskComputeShareCommand &update) override;
    std::size_t ActiveCount();
    void ForgetRegistration();
    // True if this Agent currently holds the session. Proves nothing about
    // the caller, which has not presented its capability yet.
    bool Holds(const v1::AttachRequest &request);
    // For a client that did not come through the Controller's relay.
    bool Authorized(const v1::ComputeRequest &request);
    // For operations already authorized by the relay or by Authorized.
    void Execute(const v1::ComputeRequest &request, v1::ComputeResponse &reply,
                 std::optional<std::chrono::steady_clock::time_point> refresh_deadline = std::nullopt);

  private:
    using Clock = std::chrono::steady_clock;
    struct Session {
        Session(const control::v1::LaunchTaskCommand &launch, Clock::time_point expiry, Backend &backend,
                const OperatorRegistry *operators)
            : allocation(launch.allocation()), digest(launch.process().compute_session_digest()),
              deadline(expiry), operations(backend, operators), weight(allocation.compute_resources(0).utilization_percent()) {}
        control::v1::Allocation allocation;
        std::string digest;
        Clock::time_point deadline;
        Operations operations;
        std::uint32_t weight;
        std::uint64_t revision{0};
        // One data operation at a time, whichever path it arrived on.
        bool busy{false};
        Clock::time_point refill_until{};
    };
    using Sessions = std::map<std::string, Session>;
    class Turn;
    void Dispatch();
    std::unique_lock<std::mutex> Enter();
    template <class Request>
    Sessions::iterator FindLocked(const Request &request);
    Sessions::iterator RemoveLocked(Sessions::iterator session);
    std::uint32_t ReservedLocked() const;
    void ExpireLocked();

    Backend &backend_;
    const OperatorRegistry *operators_;
    Reporter report_;
    resource::NodeDescriptor node_;
    std::vector<std::uint64_t> generations_;
    std::mutex mutex_;
    std::atomic<std::size_t> incoming_{0};
    std::condition_variable changed_;
    Sessions sessions_;
    agent::WeightedDispatcher dispatcher_;
    bool stopping_{false};
    std::thread worker_;
};

struct AgentOptions {
    std::string id;
    std::string endpoint;
    std::string device;
    std::uint32_t max_sessions{1};
    resource::ComputeTier tier{resource::ComputeTier::kMedium};
    // Where clients reach this Agent for their data. Empty: relay only.
    std::string direct_address{};
};

resource::NodeDescriptor Inventory(const AgentOptions &options, const Backend &backend,
                                   const OperatorRegistry *operators = nullptr);

} // namespace drex::compute
