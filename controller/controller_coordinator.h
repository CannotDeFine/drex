#pragma once

#include "controller/node_command_queue.h"
#include "controller/resource_controller.h"

#include <chrono>
#include <deque>
#include <mutex>
#include <set>
#include <string>

namespace drex::controller {

// Coordinates resource-accounting transitions with the commands consumed by
// node Agents. ResourceController remains the source of truth; this class owns
// the pending scheduling order and ensures every successful allocation has a
// corresponding launch command.
class ControllerCoordinator {
  public:
    ControllerCoordinator(ResourceController &controller,
                          NodeCommandQueue &command_queue);

    Status SubmitTask(const TaskSpec &task,
                      std::chrono::milliseconds lease_duration, TimePoint now);
    void Reconcile(TimePoint now);

  private:
    void TrackPendingLocked(const std::string &task_id);
    void ReconcileLocked(TimePoint now);
    bool EnqueueAllocationLocked(const TaskSnapshot &task);
    void PruneTerminalHistoryLocked();

    ResourceController &controller_;
    NodeCommandQueue &command_queue_;
    std::mutex mutex_;
    std::deque<std::string> pending_order_;
    std::set<std::string> pending_task_ids_;
};

} // namespace drex::controller
