#include "controller/controller_coordinator.h"

#include <cstddef>
#include <mutex>
#include <utility>

namespace drex::controller {

ControllerCoordinator::ControllerCoordinator(ResourceController &controller,
                                             NodeCommandQueue &command_queue)
    : controller_(controller), command_queue_(command_queue) {}

Status ControllerCoordinator::SubmitTask(
    const TaskSpec &task, std::chrono::milliseconds lease_duration,
    TimePoint now) {
    Status status = controller_.SubmitTask(task, lease_duration, now);
    if (!status.ok() && status.code() != StatusCode::kAlreadyExists) {
        return status;
    }

    std::lock_guard<bthread::Mutex> lock(mutex_);
    const auto snapshot = controller_.GetTask(task.task_id);
    if (snapshot && !snapshot->spec.process.compute_session_digest.empty()) {
        // Unlike durable process jobs, a compute session has no work to do
        // without its client. Never dispatch it on a background reconciliation.
        return status;
    }
    if (snapshot.has_value() && snapshot->state == TaskState::kPending) {
        TrackPendingLocked(task.task_id);
    }
    ReconcileLocked(now);
    PruneTerminalHistoryLocked();
    return status;
}

void ControllerCoordinator::TryAcquireCompute(const TaskSnapshot &task, TimePoint now) {
    if (task.state != TaskState::kPending || task.spec.process.compute_session_digest.empty()) {
        return;
    }
    std::lock_guard<bthread::Mutex> lock(mutex_);
    const auto allocation = controller_.Allocate(task.spec.task_id, task.lease_duration, now);
    if (allocation.status.ok()) {
        const auto assigned = controller_.GetTask(task.spec.task_id);
        if (assigned && assigned->state == TaskState::kAllocated && !EnqueueAllocationLocked(*assigned)) {
            TrackPendingLocked(task.spec.task_id);
        }
    }
}

void ControllerCoordinator::Reconcile(TimePoint now) {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    ReconcileLocked(now);
    PruneTerminalHistoryLocked();
}

void ControllerCoordinator::TrackPendingLocked(const std::string &task_id) {
    const bool inserted = pending_task_ids_.insert(task_id).second;
    if (inserted) {
        pending_order_.push_back(task_id);
    }
}

bool ControllerCoordinator::EnqueueAllocationLocked(
    const TaskSnapshot &task) {
    if (!task.allocation.has_value()) {
        return false;
    }
    const auto node = controller_.GetNode(task.allocation->node_id);
    if (!node.has_value()) {
        return false;
    }
    command_queue_.EnqueueLaunch(*task.allocation, task.spec.process,
                                 node->agent_instance_id);
    return true;
}

void ControllerCoordinator::ReconcileLocked(TimePoint now) {
    const std::size_t pending_count = pending_order_.size();
    for (std::size_t index = 0; index < pending_count; ++index) {
        std::string task_id = std::move(pending_order_.front());
        pending_order_.pop_front();
        if (pending_task_ids_.find(task_id) == pending_task_ids_.end()) {
            continue;
        }

        auto task = controller_.GetTask(task_id);
        if (!task.has_value() || task->state != TaskState::kPending) {
            if (task.has_value() && task->state == TaskState::kAllocated &&
                !EnqueueAllocationLocked(*task)) {
                pending_order_.push_back(std::move(task_id));
                continue;
            }
            pending_task_ids_.erase(task_id);
            continue;
        }

        const AllocationResult allocation =
            controller_.Allocate(task_id, task->lease_duration, now);
        if (allocation.status.code() == StatusCode::kResourceExhausted) {
            pending_order_.push_back(std::move(task_id));
            continue;
        }
        if (!allocation.status.ok()) {
            task = controller_.GetTask(task_id);
            if (task.has_value() && task->state == TaskState::kPending) {
                pending_order_.push_back(std::move(task_id));
                continue;
            }
            pending_task_ids_.erase(task_id);
            continue;
        }

        task = controller_.GetTask(task_id);
        if (!task.has_value() || !EnqueueAllocationLocked(*task)) {
            // The allocation remains the resource-accounting source of truth.
            // A later reconciliation will retry command creation.
            pending_order_.push_back(std::move(task_id));
            continue;
        }
        pending_task_ids_.erase(task_id);
    }
}

void ControllerCoordinator::PruneTerminalHistoryLocked() {
    // A disconnected Agent may never poll again. Do not let a dead
    // compute lease pin its task or send its cancellation to a replacement.
    // Snapshot first: never hold the queue lock while reading the pool.
    auto referenced = command_queue_.PendingReferences();
    std::set<std::string> ended;
    for (const auto &[allocation_id, task_id] : referenced.sessions) {
        const auto task = controller_.GetTask(task_id);
        if (!task || !task->allocation || task->allocation->allocation_id != allocation_id) {
            ended.insert(allocation_id);
        }
    }
    if (!ended.empty()) {
        command_queue_.DiscardEndedSessions(ended);
        referenced = command_queue_.PendingReferences();
    }
    controller_.PruneTerminalTasks(referenced.tasks);
}

} // namespace drex::controller
