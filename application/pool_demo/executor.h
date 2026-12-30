#pragma once

#include "agent/node_command_runtime.h"
#include "agent/scheduling/allocation_validator.h"
#include "agent/scheduling/weighted_dispatcher.h"
#include "compute/backend.h"

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace drex::demo {

std::uint32_t ProductSide(const compute::Backend &backend);

// Fixed workloads only. Each call completes one batch on the supplied backend.
class Executor final : public agent::NodeCommandExecutor {
  public:
    Executor(const resource::NodeDescriptor &node, compute::Backend &backend, std::string program);
    agent::CommandExecutionResult Launch(const control::v1::LaunchTaskCommand &launch) override;
    agent::CommandExecutionResult Cancel(const control::v1::CancelTaskCommand &cancel) override;
    agent::CommandExecutionResult UpdateComputeShare(const control::v1::UpdateTaskComputeShareCommand &update) override;
    bool RunBatch();
    std::string Sample();

  private:
    using Clock = std::chrono::steady_clock;
    struct Job {
        std::string task;
        std::uint64_t generation;
        Clock::time_point deadline;
        std::uint32_t weight;
        std::uint32_t repetitions;
        std::uint64_t revision{0};
        std::uint64_t completed{0};
        std::uint64_t service_ns{0};
    };

    void RemoveExpired();
    agent::WeightedDispatcher dispatcher_;
    agent::NodeAllocationValidator validator_;
    compute::Backend &backend_;
    const std::string program_;
    const std::string resource_id_;
    const bool copy_;
    const std::uint32_t side_;
    std::vector<float> host_;
    compute::Memory input_;
    compute::Memory output_;
    std::mutex mutex_;
    std::map<std::string, Job> jobs_;
};

} // namespace drex::demo
