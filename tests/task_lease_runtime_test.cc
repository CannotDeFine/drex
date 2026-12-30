#include "agent/task_lease_runtime.h"

#include <chrono>
#include <deque>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace std::chrono_literals;
using drex::agent::AgentAdmissionStatus;
using drex::agent::AgentHeartbeat;
using drex::agent::ControllerCallResult;
using drex::agent::ControllerClient;
using drex::agent::LeaseRenewalRequest;
using drex::agent::LeaseRenewalResult;
using drex::agent::NodeCommandAcknowledgement;
using drex::agent::NodeCommandPollRequest;
using drex::agent::NodeCommandPollResult;
using drex::agent::TaskLeaseRuntime;
using drex::agent::TaskLeaseRuntimeOptions;
using drex::agent::TaskLeaseTracker;
using drex::agent::TaskStateReport;
using drex::agent::TrackedTaskLease;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

class RecordingControllerClient final : public ControllerClient {
  public:
    ControllerCallResult RegisterNode(const NodeDescriptor &, const std::string &,
                                      std::uint64_t,
                                      const AgentAdmissionStatus &) override {
        return ControllerCallResult::Success();
    }

    ControllerCallResult Heartbeat(const AgentHeartbeat &) override {
        return ControllerCallResult::Success();
    }

    NodeCommandPollResult PollNodeCommands(
        const NodeCommandPollRequest &) override {
        return {ControllerCallResult::Success(), {}};
    }

    ControllerCallResult AckNodeCommand(
        const NodeCommandAcknowledgement &) override {
        return ControllerCallResult::Success();
    }

    ControllerCallResult ReportTaskState(const TaskStateReport &) override {
        return ControllerCallResult::Success();
    }

    LeaseRenewalResult RenewLease(const LeaseRenewalRequest &request) override {
        requests.push_back(request);
        if (results.empty()) {
            return {ControllerCallResult::Success(), request.lease_generation,
                    30s};
        }
        LeaseRenewalResult result = std::move(results.front());
        results.pop_front();
        return result;
    }

    std::deque<LeaseRenewalResult> results;
    std::vector<LeaseRenewalRequest> requests;
};

class RecordingLeaseTracker final : public TaskLeaseTracker {
  public:
    std::vector<TrackedTaskLease> ActiveLeases() const override {
        return leases;
    }

    bool ApplyLeaseRenewal(
        const TrackedTaskLease &lease,
        std::chrono::milliseconds remaining_duration) override {
        applied.push_back({lease, remaining_duration});
        return apply_succeeds;
    }

    struct AppliedLease {
        TrackedTaskLease lease;
        std::chrono::milliseconds remaining_duration{0};
    };

    std::vector<TrackedTaskLease> leases;
    std::vector<AppliedLease> applied;
    bool apply_succeeds{true};
};

bool TestLeaseRenewalStep() {
    RecordingControllerClient client;
    RecordingLeaseTracker tracker;
    tracker.leases.push_back({"task-a", "allocation-a", 7, 5s});
    tracker.leases.push_back({"task-b", "allocation-b", 8, 20s});
    TaskLeaseRuntimeOptions options;
    options.renew_before = 10s;
    options.lease_duration = 30s;
    TaskLeaseRuntime runtime(client, tracker, options);

    const auto renewed = runtime.Step();
    bool ok = Expect(renewed.call.ok() && renewed.active_leases == 2 && renewed.attempted_leases == 1 &&
                         renewed.renewed_leases == 1,
                     "only a lease inside the renewal window should renew");
    ok &= Expect(client.requests.size() == 1 &&
                     client.requests.front().task_id == "task-a" &&
                     client.requests.front().lease_generation == 7 &&
                     client.requests.front().lease_duration == 30s,
                 "renewal should preserve task generation and configured duration");
    ok &= Expect(tracker.applied.size() == 1 &&
                     tracker.applied.front().remaining_duration == 30s,
                 "Controller renewal must update the local deadline");

    client.results.push_back({ControllerCallResult::Failure(
                                  10006, "retry renewal later"),
                              0, 0ms});
    const auto failed = runtime.Step();
    ok &= Expect(!failed.call.ok() && failed.active_leases == 2 && failed.attempted_leases == 1 &&
                     failed.renewed_leases == 0 && tracker.applied.size() == 1,
                 "failed renewal must leave the local deadline unchanged for retry");
    return ok;
}

} // namespace

int main() {
    if (TestLeaseRenewalStep()) {
        std::cout << "task_lease_runtime_test: PASS\n";
        return 0;
    }
    return 1;
}
