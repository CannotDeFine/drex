#pragma once

#include "agent/controller_client.h"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace drex::agent {

struct TrackedTaskLease {
    std::string task_id;
    std::string allocation_id;
    std::uint64_t generation{0};
    std::chrono::milliseconds remaining_duration{0};
};

// Shared with the lease worker: implementations must synchronize snapshots
// and renewal application with workload exit/cancellation.
class TaskLeaseTracker {
  public:
    virtual ~TaskLeaseTracker() = default;

    [[nodiscard]] virtual std::vector<TrackedTaskLease> ActiveLeases() const = 0;
    // Reject renewals for an allocation that changed after ActiveLeases.
    virtual bool ApplyLeaseRenewal(
        const TrackedTaskLease &lease,
        std::chrono::milliseconds remaining_duration) = 0;
};

struct TaskLeaseRuntimeOptions {
    std::chrono::milliseconds check_interval{1'000};
    std::chrono::milliseconds renew_before{10'000};
    std::chrono::milliseconds lease_duration{30'000};
};

struct TaskLeaseStepResult {
    ControllerCallResult call;
    std::size_t attempted_leases{0};
    std::size_t renewed_leases{0};
    std::size_t active_leases{0};
};

struct TaskLeaseRuntimeSnapshot {
    bool running{false};
    bool healthy{true};
    std::size_t active_leases{0};
    std::uint64_t renewed_leases{0};
    int last_error_code{0};
    std::string last_error;
};

// Renews near-expiry leases using relative durations and a borrowed tracker.
// Controller/tracker dependencies must outlive the worker. Failed RPCs never
// grant speculative extra execution time to a local workload.
class TaskLeaseRuntime {
  public:
    TaskLeaseRuntime(ControllerClient &controller_client,
                     TaskLeaseTracker &tracker,
                     TaskLeaseRuntimeOptions options = {});
    ~TaskLeaseRuntime();

    TaskLeaseRuntime(const TaskLeaseRuntime &) = delete;
    TaskLeaseRuntime &operator=(const TaskLeaseRuntime &) = delete;

    // One renewal pass; do not invoke concurrently with the background worker.
    [[nodiscard]] TaskLeaseStepResult Step();
    [[nodiscard]] bool Start();
    // Stop and join; this does not cancel workloads or release their capacity.
    void Stop();
    [[nodiscard]] TaskLeaseRuntimeSnapshot Snapshot() const;

  private:
    void Run();

    ControllerClient &controller_client_;
    TaskLeaseTracker &tracker_;
    TaskLeaseRuntimeOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    TaskLeaseRuntimeSnapshot snapshot_;
    bool stop_requested_{false};
    std::thread thread_;
};

} // namespace drex::agent
