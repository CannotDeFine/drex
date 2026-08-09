#pragma once

#include "agent/node_command_runtime.h"
#include "agent/scheduling/scheduling_backend.h"
#include "agent/task_isolator.h"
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

struct LocalProcessExecutorOptions {
    std::filesystem::path workspace_root;
    std::vector<std::filesystem::path> executable_roots;
    std::chrono::milliseconds termination_grace{1'000};
    std::chrono::milliseconds reap_interval{20};
    const SchedulingBackend *scheduling_backend{nullptr};
    TaskIsolator *task_isolator{nullptr};
    UnixTimeSource unix_now_ms;
    ProcessExitObserver exit_observer;
};

class LocalProcessExecutor final : public NodeCommandExecutor {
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

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drex::agent
