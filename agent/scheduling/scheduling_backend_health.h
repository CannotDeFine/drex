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

    [[nodiscard]] bool Start();
    void Stop();
    [[nodiscard]] SchedulingBackendHealthSnapshot Snapshot() const;

  private:
    enum class LifecycleState {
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
