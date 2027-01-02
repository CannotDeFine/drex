#include "controller/compute_relay.h"

#include "compute/shape.h"
#include "compute/capability.h"
#include "compute/progress.h"

#include <brpc/closure_guard.h>
#include <openssl/crypto.h>

#include <algorithm>
#include <chrono>
#include <mutex>

namespace drex::controller {
namespace data = compute::v1;
namespace {
using namespace std::chrono_literals;

static_assert(compute::kMaxRelayedBytes == compute::kMaxElements * sizeof(float));
constexpr std::size_t kMaxMessage = compute::kMaxRelayedBytes + 4096;
// Six full eight-session Agents plus headroom for late release replies.
constexpr std::size_t kMaxPending = 64;

bool Matches(const TaskSnapshot &task, const data::ComputeRequest &request) {
    const auto &digest = task.spec.process.compute_session_digest;
    return task.state == TaskState::kRunning && task.allocation &&
           task.allocation->allocation_id == request.allocation_id() &&
           task.allocation->lease.generation == request.lease_generation() &&
           task.allocation->lease.expires_at > MonotonicClock::now() &&
           request.capability().size() == 32 && digest.size() == SHA256_DIGEST_LENGTH &&
           CRYPTO_memcmp(digest.data(), compute::Digest(request.capability()).data(), digest.size()) == 0;
}

bool WaitUntil(bthread::ConditionVariable &condition, std::unique_lock<bthread::Mutex> &lock, TimePoint deadline) {
    const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(deadline - MonotonicClock::now());
    if (remaining.count() <= 0) {
        return false;
    }
    condition.wait_for(lock, static_cast<long>(remaining.count()));
    return true;
}
} // namespace

std::optional<data::YieldHint> ComputeRelay::Record(const Allocation &allocation, const data::Progress &progress) {
    ComputeProgress delta;
    delta.input_bytes = progress.input_bytes();
    if (progress.completed_batch()) {
        const auto &metrics = progress.metrics();
        delta.completed_batches = 1;
        delta.slices = metrics.slices();
        delta.compute_ns = metrics.compute_ns();
        delta.timer = metrics.timer();
        if (metrics.has_contended_ns()) {
            delta.contended_ns = metrics.contended_ns();
        }
        if (metrics.has_macs()) {
            delta.macs = metrics.macs();
        }
    }
    ComputeYield hint = ComputeYield::kNone;
    if (!pool_.RecordComputeProgress(allocation, delta, MonotonicClock::now(),
                                     progress.request_yield_hint() ? &hint : nullptr)) {
        return std::nullopt;
    }
    if (hint == ComputeYield::kDrain) {
        return data::YIELD_HINT_DRAIN;
    }
    return hint == ComputeYield::kPriority ? data::YIELD_HINT_PRIORITY : data::YIELD_HINT_NONE;
}

void ComputeRelay::Invoke(google::protobuf::RpcController *rpc, const data::ComputeRequest *request,
                          data::ComputeResponse *reply, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    if (request->ByteSizeLong() > kMaxMessage) {
        rpc->SetFailed("compute operation too large");
        return;
    }
    const auto task = pool_.GetTask(request->task_id());
    if (!task || !task->allocation || !Matches(*task, *request)) {
        rpc->SetFailed("inactive or unauthorized compute session");
        return;
    }
    const auto &id = task->allocation->node_id;
    const auto agent = pool_.ComputeAgentInstance(id);
    if (!agent) {
        rpc->SetFailed("unavailable compute node");
        return;
    }

    const auto started = MonotonicClock::now();
    const auto deadline = std::min(task->allocation->lease.expires_at, started + 4s);
    const auto iteration_deadline = std::min(task->allocation->lease.expires_at, started + compute::kIterationTimeout);
    std::unique_lock<bthread::Mutex> lock(mutex_);
    const auto &allocation_id = task->allocation->allocation_id;
    if (pending_.size() >= kMaxPending || pending_.count(allocation_id) != 0) {
        rpc->SetFailed("compute relay busy");
        return;
    }
    std::optional<TimePoint> refresh;
    if (request->has_refresh()) {
        // Reserve first. A lost acknowledgement can leave the slot reserved
        // for one extra interval, but cannot leave unaccounted device work.
        refresh = pool_.RefreshComputeLease(*task->allocation, MonotonicClock::now());
        if (!refresh) {
            rpc->SetFailed("compute lease cannot be refreshed");
            return;
        }
    }
    auto &pending = pending_[allocation_id];
    pending.handoff_deadline = deadline;
    pending.refresh_expiry = refresh;
    pending.node = id;
    pending.instance = *agent;
    pending.work.set_operation_id(++sequence_);
    *pending.work.mutable_request() = *request;
    pending.work.mutable_request()->clear_capability();
    pending.work.mutable_request()->clear_request_yield_hint();
    const auto poller = pollers_.find({id, *agent});
    if (poller != pollers_.end()) {
        poller->second.available.notify_one();
    }
    const char *failure = "compute operation timed out";
    if ((request->has_iterate() && request->iterate().steps() > 1) || request->has_run_operator()) {
        // A shared device can need several seconds to rotate through all
        // sessions. Allow more time only once the Agent has taken ownership.
        // Do not renew the lease or keep waiting on a canceled assignment.
        while (!pending.completion) {
            const auto until = pending.delivered ? iteration_deadline : deadline;
            if (!WaitUntil(pending.completed, lock, std::min(until, MonotonicClock::now() + 250ms))) {
                break;
            }
            if (!pending.completion) {
                const auto current = pool_.GetTask(request->task_id());
                if (!current || !Matches(*current, *request)) {
                    failure = "compute session no longer active";
                    break;
                }
            }
        }
    } else {
        while (!pending.completion && WaitUntil(pending.completed, lock, deadline)) {
        }
    }
    auto completion = std::move(pending.completion);
    pending_.erase(allocation_id);
    lock.unlock();
    if (!completion) {
        rpc->SetFailed(failure);
    } else if (!completion->error().empty()) {
        rpc->SetFailed(completion->error());
    } else {
        const auto current = pool_.GetTask(request->task_id());
        if (!current || (request->has_release() ? current->state != TaskState::kSucceeded ||
                                                      current->last_allocation_generation != request->lease_generation()
                                                : !Matches(*current, *request))) {
            rpc->SetFailed("compute session no longer active");
            return;
        }
        auto hint = data::YIELD_HINT_NONE;
        if (const auto progress = compute::ProgressOf(*request, completion->result())) {
            const auto recorded = Record(*task->allocation, *progress);
            if (!recorded) {
                rpc->SetFailed("stale session or invalid compute metrics");
                return;
            }
            hint = *recorded;
        }
        reply->Swap(completion->mutable_result());
        // The Agent cannot grant, revoke or suggest changing admission.
        reply->clear_yield_hint();
        if (hint != data::YIELD_HINT_NONE) {
            reply->set_yield_hint(hint);
        }
    }
}

void ComputeRelay::Poll(google::protobuf::RpcController *rpc, const data::PollRequest *request,
                        data::Work *reply, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    if (pool_.ComputeAgentInstance(request->node_id()) != request->agent_instance_id()) {
        rpc->SetFailed("unregistered compute Agent");
        return;
    }
    const auto deadline = MonotonicClock::now() + 250ms;
    const Agent agent{request->node_id(), request->agent_instance_id()};
    std::unique_lock<bthread::Mutex> lock(mutex_);
    for (;;) {
        const auto now = MonotonicClock::now();
        const auto found = std::find_if(pending_.begin(), pending_.end(), [request, now](const auto &item) {
            const auto &pending = item.second;
            return !pending.delivered && now < pending.handoff_deadline && pending.node == request->node_id() &&
                   pending.instance == request->agent_instance_id();
        });
        if (found != pending_.end()) {
            found->second.delivered = true;
            reply->Swap(&found->second.work);
            if (const auto &expiry = found->second.refresh_expiry; expiry) {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    *expiry - MonotonicClock::now());
                if (remaining > 0ms) {
                    reply->set_remaining_lease_ms(static_cast<std::uint32_t>(remaining.count()));
                }
            }
            found->second.work.set_operation_id(reply->operation_id());
            return;
        }
        auto poller = pollers_.try_emplace(agent).first;
        ++poller->second.waiting;
        const bool retry = WaitUntil(poller->second.available, lock, deadline);
        if (--poller->second.waiting == 0) {
            pollers_.erase(poller);
        }
        if (!retry) {
            return;
        }
    }
}

void ComputeRelay::Complete(google::protobuf::RpcController *rpc, const data::Completion *request,
                            data::CompletionAck *, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    std::unique_lock<bthread::Mutex> lock(mutex_);
    const auto found = std::find_if(pending_.begin(), pending_.end(), [request](const auto &item) {
        return item.second.work.operation_id() == request->operation_id();
    });
    if (found == pending_.end() || !found->second.delivered || found->second.completion ||
        found->second.node != request->agent().node_id() ||
        found->second.instance != request->agent().agent_instance_id() ||
        request->ByteSizeLong() > kMaxMessage) {
        rpc->SetFailed("unexpected compute completion");
        return;
    }
    found->second.completion = *request;
    found->second.completed.notify_one();
}

void ComputeRelay::ReportProgress(google::protobuf::RpcController *rpc, const data::ProgressReport *request,
                                  data::ProgressAck *reply, google::protobuf::Closure *done) {
    brpc::ClosureGuard guard(done);
    const auto &agent = request->agent();
    if (pool_.ComputeAgentInstance(agent.node_id()) != agent.agent_instance_id()) {
        rpc->SetFailed("unregistered compute Agent");
        return;
    }
    if (request->operations_size() > static_cast<int>(compute::kMaxProgressReport)) {
        rpc->SetFailed("too many operations in one report");
        return;
    }
    for (const auto &progress : request->operations()) {
        auto hint = data::YIELD_HINT_NONE;
        // A session can end before its last report arrives. Skip it: the
        // other sessions in this report are still valid.
        const auto task = pool_.GetTask(progress.task_id());
        if (task && task->allocation && task->allocation->node_id == agent.node_id() &&
            task->allocation->allocation_id == progress.allocation_id() &&
            task->allocation->lease.generation == progress.lease_generation()) {
            hint = Record(*task->allocation, progress).value_or(data::YIELD_HINT_NONE);
        }
        reply->add_yield_hints(hint);
    }
}

} // namespace drex::controller
