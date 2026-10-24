#pragma once

#include "agent/node_command_runtime.h"
#include "agent/scheduling/scheduling_backend.h"
#include "agent/task_isolator.h"
#include "agent/task_lease_runtime.h"
#include "common/resource_model.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace drex::agent {

enum class ProcessExitKind {
    kSucceeded,
    kFailed,
    kCanceled,
    kLeaseExpired,
    kAgentShutdown,
};

struct ProcessExitEvent {
    std::string task_id;
    std::string allocation_id;
    std::uint64_t lease_generation{0};
    ProcessExitKind kind{ProcessExitKind::kFailed};
    int exit_code{-1};
    int signal{0};
    std::string message;
};

// Returning false asks the executor to retry delivery while it remains active.
using ProcessExitObserver = std::function<bool(const ProcessExitEvent &)>;
using UnixTimeSource = std::function<std::int64_t()>;
using MonotonicTimeSource =
    std::function<std::chrono::steady_clock::time_point()>;
using AdmissionErrorSource = std::function<std::string()>;

struct LocalProcessExecutorOptions {
    std::filesystem::path workspace_root;
    std::vector<std::filesystem::path> executable_roots;
    std::chrono::milliseconds termination_grace{1'000};
    std::chrono::milliseconds reap_interval{20};
    std::size_t max_retained_processes{4'096};
    const SchedulingBackend *scheduling_backend{nullptr};
    TaskIsolator *task_isolator{nullptr};
    UnixTimeSource unix_now_ms;
    MonotonicTimeSource monotonic_now;
    AdmissionErrorSource admission_error;
    ProcessExitObserver exit_observer;
};

struct LocalProcessExecutorSnapshot {
    std::size_t running_processes{0};
    std::size_t retained_processes{0};
    bool isolation_cleanup_blocked{false};
    bool accelerator_cleanup_blocked{false};
};

class LocalProcessExecutor final : public NodeCommandExecutor,
                                   public TaskLeaseTracker {
  public:
    LocalProcessExecutor(resource::NodeDescriptor inventory,
                         LocalProcessExecutorOptions options);
    ~LocalProcessExecutor() override;

    LocalProcessExecutor(const LocalProcessExecutor &) = delete;
    LocalProcessExecutor &operator=(const LocalProcessExecutor &) = delete;

    [[nodiscard]] CommandExecutionResult Launch(
        const ::drex::control::v1::LaunchTaskCommand &launch) override;
    [[nodiscard]] CommandExecutionResult Cancel(
        const ::drex::control::v1::CancelTaskCommand &cancellation) override;
    [[nodiscard]] CommandExecutionResult UpdateComputeShare(
        const ::drex::control::v1::UpdateTaskComputeShareCommand &update) override;
    [[nodiscard]] LocalProcessExecutorSnapshot Snapshot() const;
    [[nodiscard]] std::vector<TrackedTaskLease> ActiveLeases() const override;
    bool ApplyLeaseRenewal(
        const TrackedTaskLease &lease,
        std::chrono::milliseconds remaining_duration) override;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drex::agent
