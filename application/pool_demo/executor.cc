#include "application/pool_demo/executor.h"

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace drex::demo {
namespace api = control::v1;
using Result = agent::CommandExecutionResult;
namespace {
constexpr std::size_t kCopies = 65'536;
} // namespace

std::uint32_t ProductSide(const compute::Backend &backend) {
    // Give the GPU enough work per event pair to reduce launch jitter.
    // Host simulations need short batches even without SIMD.
    return backend.GpuUuid().empty() ? 96U : 384U;
}

Executor::Executor(const resource::NodeDescriptor &node, compute::Backend &backend, std::string program)
    : validator_(node), backend_(backend), program_(std::move(program)),
      resource_id_(node.compute_resources.at(0).resource_id),
      copy_(node.compute_resources.at(0).kind == resource::ComputeKind::kDpu),
      side_(ProductSide(backend)), host_(copy_ ? kCopies : static_cast<std::size_t>(side_) * side_, 1.0F),
      input_(backend.Allocate(host_.size())), output_(backend.Allocate(host_.size())) {
    backend_.Upload(input_.get(), host_.data(), host_.size());
    if (!copy_ && !backend_.GpuUuid().empty()) {
        // Warm up cuBLAS and initialize the event pair before admitting work.
        backend_.TimedMatmul({input_.get(), input_.get(), output_.get(), {side_, side_, side_}});
    }
}

void Executor::RemoveExpired() {
    const auto now = Clock::now();
    for (auto it = jobs_.begin(); it != jobs_.end();) {
        if (now >= it->second.deadline) {
            dispatcher_.Remove(it->first);
            it = jobs_.erase(it);
        } else {
            ++it;
        }
    }
}

Result Executor::Launch(const api::LaunchTaskCommand &launch) {
    const auto &a = launch.allocation();
    const auto &p = launch.process();
    const auto remaining = a.lease().remaining_duration_ms();
    const bool twice = p.argv_size() == 2 && p.argv(1) == "--double-batch";
    if ((p.argv_size() != 1 && !twice) || p.argv(0) != program_ || !p.environment().empty() ||
        !p.compute_session_digest().empty() || a.compute_resources_size() != 1 ||
        remaining == 0 || remaining > 120'000 ||
        a.task_id().find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-_") != std::string::npos) {
        return Result::Rejected("demo nodes accept only their fixed benchmark");
    }
    const auto validation = validator_.Validate(a, 0);
    if (!validation.ok()) {
        return Result::Rejected(validation.error);
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(remaining);
    std::lock_guard<std::mutex> lock(mutex_);
    RemoveExpired();
    const Job job{a.task_id(), a.lease().generation(), deadline,
                  a.compute_resources(0).utilization_percent(), twice ? 2U : 1U};
    const auto [it, inserted] = jobs_.try_emplace(a.allocation_id(), job);
    if (inserted) {
        if (!dispatcher_.Add(a.allocation_id(), job.weight)) {
            jobs_.erase(it);
            return Result::Rejected("invalid queue admission");
        }
    } else if (it->second.task != job.task || it->second.generation != job.generation ||
               it->second.repetitions != job.repetitions) {
        return Result::Rejected("conflicting demo allocation");
    }
    return Result::Applied("benchmark started");
}

Result Executor::Cancel(const api::CancelTaskCommand &cancel) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = jobs_.find(cancel.allocation_id());
    if (it != jobs_.end()) {
        if (it->second.task != cancel.task_id() || it->second.generation != cancel.lease_generation()) {
            return Result::Rejected("incorrect demo allocation");
        }
        dispatcher_.Remove(it->first);
        jobs_.erase(it);
    }
    return Result::Applied("benchmark stopped");
}

Result Executor::UpdateComputeShare(const api::UpdateTaskComputeShareCommand &update) {
    std::lock_guard<std::mutex> lock(mutex_);
    RemoveExpired();
    const auto it = jobs_.find(update.allocation_id());
    if (it == jobs_.end() || it->second.task != update.task_id() ||
        it->second.generation != update.lease_generation() || update.resource_id() != resource_id_ ||
        update.utilization_percent() == 0 || update.utilization_percent() > 100 || update.revision() == 0) {
        return Result::Rejected("invalid demo weight change");
    }
    auto &job = it->second;
    if (update.revision() < job.revision ||
        (update.revision() == job.revision && update.utilization_percent() != job.weight)) {
        return Result::Rejected("stale demo weight change");
    }
    if (job.revision != update.revision()) {
        if (!dispatcher_.Reweight(it->first, update.utilization_percent())) {
            return Result::Rejected("queue weight update failed");
        }
        job.revision = update.revision();
        job.weight = update.utilization_percent();
    }
    return Result::Applied("native queue weight updated");
}

bool Executor::RunBatch() {
    std::lock_guard<std::mutex> lock(mutex_);
    RemoveExpired();
    const auto next = dispatcher_.Next();
    if (!next) {
        return false;
    }
    auto &job = jobs_.at(*next);
    std::chrono::nanoseconds elapsed{0};
    for (std::uint32_t i = 0; i < job.repetitions; ++i) {
        if (copy_) {
            const auto start = Clock::now();
            backend_.Download(host_.data(), input_.get(), host_.size());
            backend_.Upload(output_.get(), host_.data(), host_.size());
            elapsed += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start);
        } else {
            elapsed += backend_.TimedMatmul({input_.get(), input_.get(), output_.get(), {side_, side_, side_}});
        }
    }
    const auto cost = static_cast<std::uint64_t>(std::max(elapsed, std::chrono::nanoseconds{1}).count());
    dispatcher_.Charge(*next, cost);
    job.service_ns += cost;
    if (job.completed == 0) {
        backend_.Download(host_.data(), output_.get(), host_.size());
        const float expected = copy_ ? 1.0F : static_cast<float>(side_);
        if (!std::all_of(host_.begin(), host_.end(), [expected](float value) { return value == expected; })) {
            throw std::runtime_error("benchmark batch verification failed");
        }
    }
    ++job.completed;
    return true;
}

std::string Executor::Sample() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::ostringstream result;
    result << std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count();
    for (const auto &entry : jobs_) {
        const auto &job = entry.second;
        result << ' ' << job.task << ':' << job.weight << ':' << job.revision << ':' << job.completed << ':' << job.service_ns;
    }
    return result.str();
}
} // namespace drex::demo
