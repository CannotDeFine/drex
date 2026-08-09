#include "agent/scheduling/scheduling_backend_health.h"

#include <limits>
#include <system_error>
#include <utility>

namespace drex::agent {

SchedulingBackendHealthMonitor::SchedulingBackendHealthMonitor(
    SchedulingBackend &backend,
    SchedulingBackendHealthMonitorOptions options)
    : backend_(backend), options_(options) {}

SchedulingBackendHealthMonitor::~SchedulingBackendHealthMonitor() { Stop(); }

bool SchedulingBackendHealthMonitor::Start() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (lifecycle_state_ != LifecycleState::kStopped ||
        options_.check_interval <= std::chrono::milliseconds::zero()) {
        return false;
    }
    lifecycle_state_ = LifecycleState::kStarting;
    stop_requested_ = false;
    snapshot_ = {};

    lock.unlock();
    std::string error = backend_.RefreshReadiness();
    lock.lock();
    if (stop_requested_ ||
        lifecycle_state_ != LifecycleState::kStarting) {
        lifecycle_state_ = LifecycleState::kStopped;
        wakeup_.notify_all();
        return false;
    }
    snapshot_.ready = error.empty();
    snapshot_.error = std::move(error);
    snapshot_.generation = 1;
    try {
        thread_ = std::thread([this]() { Run(); });
    } catch (const std::system_error &error) {
        lifecycle_state_ = LifecycleState::kStopped;
        snapshot_.error = error.what();
        wakeup_.notify_all();
        return false;
    }
    lifecycle_state_ = LifecycleState::kRunning;
    return true;
}

void SchedulingBackendHealthMonitor::Stop() {
    std::unique_lock<std::mutex> lock(mutex_);
    if (lifecycle_state_ == LifecycleState::kStopped) {
        return;
    }
    if (lifecycle_state_ == LifecycleState::kStopping) {
        wakeup_.wait(lock, [this]() {
            return lifecycle_state_ == LifecycleState::kStopped;
        });
        return;
    }

    const bool has_worker =
        lifecycle_state_ == LifecycleState::kRunning;
    lifecycle_state_ = LifecycleState::kStopping;
    stop_requested_ = true;
    wakeup_.notify_all();

    if (!has_worker) {
        wakeup_.wait(lock, [this]() {
            return lifecycle_state_ == LifecycleState::kStopped;
        });
        return;
    }

    lock.unlock();
    if (thread_.joinable()) {
        thread_.join();
    }
    lock.lock();
    lifecycle_state_ = LifecycleState::kStopped;
    lock.unlock();
    wakeup_.notify_all();
}

SchedulingBackendHealthSnapshot
SchedulingBackendHealthMonitor::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

void SchedulingBackendHealthMonitor::Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_requested_) {
        wakeup_.wait_for(lock, options_.check_interval,
                         [this]() { return stop_requested_; });
        if (stop_requested_) {
            break;
        }
        lock.unlock();
        std::string error = backend_.RefreshReadiness();
        lock.lock();
        if (stop_requested_) {
            break;
        }
        snapshot_.ready = error.empty();
        snapshot_.error = std::move(error);
        if (snapshot_.generation != std::numeric_limits<std::uint64_t>::max()) {
            ++snapshot_.generation;
        }
        wakeup_.notify_all();
    }
}

} // namespace drex::agent
