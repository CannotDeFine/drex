#include "agent/task_lease_runtime.h"

#include "drex/control/v1/controller.pb.h"

#include <exception>
#include <system_error>
#include <utility>

namespace drex::agent {
namespace {

namespace api = ::drex::control::v1;

ControllerCallResult LocalFailure(std::string message) {
    return ControllerCallResult::Failure(api::ERROR_CODE_INTERNAL,
                                         std::move(message));
}

} // namespace

TaskLeaseRuntime::TaskLeaseRuntime(ControllerClient &controller_client,
                                   TaskLeaseTracker &tracker,
                                   TaskLeaseRuntimeOptions options)
    : controller_client_(controller_client), tracker_(tracker), options_(options) {}

TaskLeaseRuntime::~TaskLeaseRuntime() { Stop(); }

TaskLeaseStepResult TaskLeaseRuntime::Step() {
    std::vector<TrackedTaskLease> leases;
    try {
        leases = tracker_.ActiveLeases();
    } catch (const std::exception &error) {
        return {LocalFailure("lease tracker failed: " + std::string(error.what())),
                0, 0};
    } catch (...) {
        return {LocalFailure("lease tracker failed with an unknown exception"),
                0, 0};
    }

    TaskLeaseStepResult step{ControllerCallResult::Success(), 0, 0, leases.size()};
    for (const auto &lease : leases) {
        if (lease.remaining_duration > options_.renew_before) {
            continue;
        }
        ++step.attempted_leases;
        LeaseRenewalResult renewal = controller_client_.RenewLease(
            {lease.task_id, lease.generation, options_.lease_duration});
        if (!renewal.call.ok()) {
            if (step.call.ok()) {
                step.call = std::move(renewal.call);
            }
            continue;
        }
        if (renewal.lease_generation != lease.generation ||
            renewal.remaining_duration <= std::chrono::milliseconds::zero()) {
            if (step.call.ok()) {
                step.call = LocalFailure(
                    "Controller returned a mismatched renewed lease");
            }
            continue;
        }
        if (!tracker_.ApplyLeaseRenewal(lease,
                                        renewal.remaining_duration)) {
            if (step.call.ok()) {
                step.call = LocalFailure(
                    "renewed lease no longer matches the local allocation");
            }
            continue;
        }
        ++step.renewed_leases;
    }
    return step;
}

bool TaskLeaseRuntime::Start() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (snapshot_.running ||
        options_.check_interval <= std::chrono::milliseconds::zero() ||
        options_.renew_before <= std::chrono::milliseconds::zero() ||
        options_.lease_duration <= options_.renew_before) {
        return false;
    }
    stop_requested_ = false;
    snapshot_ = {};
    snapshot_.running = true;
    try {
        thread_ = std::thread([this]() { Run(); });
    } catch (const std::system_error &error) {
        snapshot_.running = false;
        snapshot_.healthy = false;
        snapshot_.last_error_code = error.code().value();
        snapshot_.last_error = error.what();
        return false;
    }
    return true;
}

void TaskLeaseRuntime::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!snapshot_.running) {
            return;
        }
        stop_requested_ = true;
    }
    wakeup_.notify_one();
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_.running = false;
}

TaskLeaseRuntimeSnapshot TaskLeaseRuntime::Snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return snapshot_;
}

void TaskLeaseRuntime::Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stop_requested_) {
        lock.unlock();
        TaskLeaseStepResult result;
        try {
            result = Step();
        } catch (const std::exception &error) {
            result.call = LocalFailure("lease renewal failed: " + std::string(error.what()));
        } catch (...) {
            result.call = LocalFailure("lease renewal failed with an unknown exception");
        }
        lock.lock();
        snapshot_.active_leases = result.active_leases;
        snapshot_.renewed_leases += result.renewed_leases;
        snapshot_.healthy = result.call.ok();
        snapshot_.last_error_code = result.call.error_code;
        snapshot_.last_error = result.call.message;
        wakeup_.wait_for(lock, options_.check_interval,
                         [this]() { return stop_requested_; });
    }
}

} // namespace drex::agent
