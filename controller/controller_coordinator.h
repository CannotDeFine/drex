#pragma once

#include "controller/node_command_queue.h"
#include "controller/resource_controller.h"

#include <bthread/mutex.h>

#include <chrono>
#include <deque>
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

    // Track submitted pending work and attempt placement. Capacity shortages
    // retain pending work; an existing ID retains its AlreadyExists status for
    // the service's replay checks while still allowing reconciliation.
    Status SubmitTask(const TaskSpec &task,
                      std::chrono::milliseconds lease_duration, TimePoint now);
    // Only a live client's matching submission may claim a compute slot.
    void TryAcquireCompute(const TaskSnapshot &task, TimePoint now);
    // Retry pending placement and reconcile command/history retention. Calls
    // serialize through the coordinator; this operation performs no node RPC.
    void Reconcile(TimePoint now);

  private:
    void TrackPendingLocked(const std::string &task_id);
    void ReconcileLocked(TimePoint now);
    bool EnqueueAllocationLocked(const TaskSnapshot &task);
    void PruneTerminalHistoryLocked();

    ResourceController &controller_;
    NodeCommandQueue &command_queue_;
    // Enqueue and history pruning can suspend on NodeCommandQueue's
    // bthread mutex. Contenders must leave workers free to resume its owner.
    bthread::Mutex mutex_;
    std::deque<std::string> pending_order_;
    std::set<std::string> pending_task_ids_;
};

} // namespace drex::controller
