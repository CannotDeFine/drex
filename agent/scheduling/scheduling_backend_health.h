#pragma once

#include "agent/scheduling/scheduling_backend.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace drex::agent {

struct SchedulingBackendHealthSnapshot {
    bool ready{false};
    std::string error;
    std::uint64_t generation{0};
};

struct SchedulingBackendHealthMonitorOptions {
    std::chrono::milliseconds check_interval{1'000};
};

// Owns periodic blocking readiness probes. The borrowed backend must outlive
// the monitor; command and status paths consume cached snapshots instead.
class SchedulingBackendHealthMonitor {
  public:
    SchedulingBackendHealthMonitor(
        SchedulingBackend &backend,
        SchedulingBackendHealthMonitorOptions options = {});
    ~SchedulingBackendHealthMonitor();

    SchedulingBackendHealthMonitor(const SchedulingBackendHealthMonitor &) =
        delete;
    SchedulingBackendHealthMonitor &operator=(
        const SchedulingBackendHealthMonitor &) = delete;

    // Perform an initial probe before starting the worker. A failed probe marks
    // the backend unready but does not by itself prevent the retry loop starting.
    [[nodiscard]] bool Start();
    // Join the worker; an active backend probe must return before this finishes.
    void Stop();
    [[nodiscard]] SchedulingBackendHealthSnapshot Snapshot() const;

  private:
    enum class LifecycleState : std::uint8_t {
        kStopped,
        kStarting,
        kRunning,
        kStopping,
    };

    void Run();

    SchedulingBackend &backend_;
    SchedulingBackendHealthMonitorOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    std::thread thread_;
    SchedulingBackendHealthSnapshot snapshot_;
    LifecycleState lifecycle_state_{LifecycleState::kStopped};
    bool stop_requested_{false};
};

} // namespace drex::agent
