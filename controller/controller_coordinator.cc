#include "controller/controller_coordinator.h"

#include <cstddef>
#include <utility>

namespace drex::controller {

ControllerCoordinator::ControllerCoordinator(ResourceController &controller,
                                             NodeCommandQueue &command_queue)
    : controller_(controller), command_queue_(command_queue) {}

Status ControllerCoordinator::SubmitTask(
    const TaskSpec &task, std::chrono::milliseconds lease_duration,
    TimePoint now) {
    Status status = controller_.SubmitTask(task, lease_duration);
    if (!status.ok() && status.code() != StatusCode::kAlreadyExists) {
        return status;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto snapshot = controller_.GetTask(task.task_id);
    if (snapshot.has_value() && snapshot->state == TaskState::kPending) {
        TrackPendingLocked(task.task_id);
    }
    ReconcileLocked(now);
    PruneTerminalHistoryLocked();
    return status;
}

void ControllerCoordinator::Reconcile(TimePoint now) {
    std::lock_guard<std::mutex> lock(mutex_);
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
    controller_.PruneTerminalTasks(command_queue_.ReferencedTaskIds());
}

} // namespace drex::controller
