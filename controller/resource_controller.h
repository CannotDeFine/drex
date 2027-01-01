#pragma once

#include "common/resource_model.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace drex::controller {

class PlacementPolicy;

using MonotonicClock = std::chrono::steady_clock;
using TimePoint = MonotonicClock::time_point;

enum class StatusCode : std::uint8_t {
    kOk,
    kInvalidArgument,
    kAlreadyExists,
    kNotFound,
    kFailedPrecondition,
    kResourceExhausted,
    kRetryLater,
};

class Status {
  public:
    Status() = default;
    Status(StatusCode code, std::string message);

    static Status Ok();
    static Status Error(StatusCode code, std::string message);

    [[nodiscard]] bool ok() const;
    [[nodiscard]] StatusCode code() const;
    [[nodiscard]] const std::string &message() const;

  private:
    StatusCode code_{StatusCode::kOk};
    std::string message_;
};

enum class NodeHealth : std::uint8_t {
    kHealthy,
    kStale,
};

enum class TaskState : std::uint8_t {
    kPending,
    kAllocated,
    kRunning,
    kSucceeded,
    kFailed,
    kCanceling,
    kCanceled,
    kExpired,
};

using resource::ComputeCapacity;
using resource::ComputeKind;
using resource::ComputeResourceDescriptor;
using resource::ComputeTier;
using resource::NetworkChannelDescriptor;
using resource::NetworkKind;
using resource::NodeDescriptor;

struct ComputeRequirement {
    ComputeKind kind{ComputeKind::kCustom};
    std::string custom_kind;
    std::uint32_t count{0};
    std::optional<ComputeTier> minimum_tier;
    std::string profile;
    std::map<std::string, std::string> required_labels;
    std::uint64_t memory_bytes{0};
    std::uint32_t compute_units{0};
    std::uint32_t utilization_percent{0};
};

struct NetworkRequirement {
    std::optional<NetworkKind> kind;
    std::string custom_kind;
    std::string fabric_id;
    std::map<std::string, std::string> required_labels;
    std::uint64_t bandwidth_mbps{0};
    std::uint32_t max_latency_us{0};
};

struct ProcessSpec {
    std::vector<std::string> argv;
    std::map<std::string, std::string> environment;
    std::string working_directory;
    std::string compute_session_digest{};
};

struct TaskSpec {
    std::string task_id;
    ProcessSpec process;
    std::uint32_t cpu_core_count{0};
    std::uint64_t memory_bytes{0};
    std::vector<ComputeRequirement> compute_resources;
    std::optional<NetworkRequirement> network;
    std::uint32_t cpu_utilization_percent{0};
    std::uint32_t compute_priority{0};
    std::uint32_t compute_queue_seconds{0};
    bool compute_idle_only{false};
};

struct ComputeAllocation {
    std::string resource_id;
    ComputeKind kind{ComputeKind::kCustom};
    std::string custom_kind;
    std::string profile;
    ComputeTier tier{ComputeTier::kMedium};
    std::uint64_t memory_bytes{0};
    std::uint32_t compute_units{0};
    std::uint32_t utilization_percent{0};
};

struct NetworkAllocation {
    std::string channel_id;
    NetworkKind kind{NetworkKind::kEthernet};
    std::string custom_kind;
    std::string fabric_id;
    std::uint64_t bandwidth_mbps{0};
};

struct Lease {
    std::string lease_id;
    std::uint64_t generation{0};
    TimePoint expires_at;
};

struct Allocation {
    std::string allocation_id;
    std::string task_id;
    std::string node_id;
    std::vector<std::uint32_t> cpu_core_ids;
    std::uint64_t memory_bytes{0};
    std::vector<ComputeAllocation> compute_resources;
    std::optional<NetworkAllocation> network;
    Lease lease;
    std::uint32_t cpu_utilization_percent{0};
    // Controller-only provenance for commands that carry no ProcessSpec
    // (cancel and share updates). Not part of the Agent wire allocation.
    bool compute_session{false};
};

struct ComputeUsage {
    std::uint64_t memory_bytes{0};
    std::uint32_t compute_units{0};
    std::uint32_t utilization_percent{0};
};

struct ComputeServiceTotals {
    std::uint64_t timed_batches{0};
    std::uint64_t compute_ns{0};
    std::uint64_t contention_samples{0};
    std::uint64_t contended_ns{0};
};

struct ComputePoolGroup {
    ComputeKind kind{ComputeKind::kCustom};
    std::string custom_kind;
    bool reference{false};
    std::uint64_t registered_devices{0};
    std::uint64_t ready_low{0};
    std::uint64_t ready_medium{0};
    std::uint64_t ready_high{0};
    std::uint64_t slots{0};
    std::uint64_t reserved_slots{0};
    std::uint64_t reserved_weight{0};
    std::uint32_t max_available_weight{0};
    std::uint64_t pending_sessions{0};
    std::uint64_t pending_weight{0};
    std::optional<ComputeTier> highest_requested_tier;
    std::uint32_t highest_pending_priority{0};
    std::uint64_t completed_batches_total{0};
    ComputeServiceTotals service;
};

struct ComputeResourceSnapshot {
    ComputeResourceDescriptor descriptor;
    ComputeUsage used;
};

struct NetworkChannelSnapshot {
    NetworkChannelDescriptor descriptor;
    std::uint64_t used_bandwidth_mbps{0};
};

struct NodeSnapshot {
    NodeDescriptor descriptor;
    std::string agent_instance_id;
    NodeHealth health{NodeHealth::kHealthy};
    std::uint64_t heartbeat_generation{0};
    TimePoint last_heartbeat;
    std::uint32_t used_cpu_core_count{0};
    std::uint64_t used_memory_bytes{0};
    std::string workload_health_error;
    std::vector<resource::ComputeResourceStatus> device_status;
    std::vector<ComputeResourceSnapshot> compute_resources;
    std::vector<NetworkChannelSnapshot> network_channels;
    bool compute_retired{false};
    bool compute_drain_requested{false};
};

struct ComputeAdmissionResult {
    Status status;
    NodeSnapshot node;
    bool idle{false};
};

enum class TaskComputeShareUpdateState : std::uint8_t {
    kPending,
    kApplied,
    kRejected,
    kSuperseded,
};

struct TaskComputeShareUpdate {
    std::uint64_t revision{0};
    std::string allocation_id;
    std::uint64_t lease_generation{0};
    std::string resource_id;
    std::uint32_t previous_utilization_percent{0};
    std::uint32_t target_utilization_percent{0};
    TaskComputeShareUpdateState state{TaskComputeShareUpdateState::kPending};
    std::string message;
};

enum class ComputeYield : std::uint8_t { kNone,
                                         kDrain,
                                         kPriority };

struct ComputeProgress {
    std::uint64_t input_bytes{0};
    std::uint64_t completed_batches{0};
    std::uint64_t slices{0};
    std::uint64_t compute_ns{0};
    std::string timer;
    std::optional<std::uint64_t> contended_ns{};
    std::optional<std::uint64_t> macs{};
};

struct TaskSnapshot {
    TaskSpec spec;
    TaskState state{TaskState::kPending};
    std::optional<Allocation> allocation;
    std::optional<Allocation> last_allocation;
    std::uint64_t last_allocation_generation{0};
    std::chrono::milliseconds lease_duration{30'000};
    std::string status_message;
    std::optional<TaskComputeShareUpdate> compute_share_update;
    ComputeProgress compute_progress{};
};

struct NodeSnapshotPage {
    std::vector<NodeSnapshot> nodes;
    std::optional<std::string> next_node_id;
};

struct TaskSnapshotPage {
    std::vector<TaskSnapshot> tasks;
    std::optional<std::string> next_task_id;
};

struct AllocationResult {
    Status status;
    std::optional<Allocation> allocation;
};

struct LeaseResult {
    Status status;
    std::optional<Lease> lease;
};

struct TaskCancellationRequest {
    std::string task_id;
    std::string message;
};

struct TaskCancellationSnapshot {
    TaskSnapshot task;
    std::string agent_instance_id;
};

struct TaskComputeShareUpdateRequest {
    std::string task_id;
    std::string resource_id;
    std::uint32_t utilization_percent{0};
    std::uint64_t expected_revision{0};
};

struct TaskComputeShareUpdateResult {
    Status status;
    std::optional<TaskComputeShareUpdate> update;
    bool command_required{false};
};

// In-memory authority for membership, task state, and resource accounting.
// Public operations synchronize their own state; returned snapshots are copies.
// TimePoint arguments use the caller's monotonic clock, never wall-clock time.
class ResourceController {
  public:
    explicit ResourceController(
        std::size_t max_terminal_tasks = 4'096,
        std::shared_ptr<const PlacementPolicy> placement_policy = {});

    // Re-registration is idempotent for the same session and inventory. A new
    // session cannot replace a healthy owner or invalidate active allocations.
    Status RegisterNode(const NodeDescriptor &node, const std::string &agent_instance_id,
                        std::uint64_t heartbeat_generation, TimePoint now,
                        std::string workload_health_error = {},
                        std::vector<resource::ComputeResourceStatus> device_status = {});
    // Refresh health without replacing inventory. Reject foreign sessions and
    // regressing heartbeat generations; admission may change independently.
    Status Heartbeat(const std::string &node_id, const std::string &agent_instance_id,
                     std::uint64_t heartbeat_generation, TimePoint now,
                     std::optional<bool> accepts_tasks = std::nullopt,
                     std::string workload_health_error = {},
                     std::vector<resource::ComputeResourceStatus> device_status = {});
    // Final compute-only heartbeat: retire the instance and free its leases.
    Status RetireComputeNode(const std::string &node_id, const std::string &agent_instance_id,
                             std::uint64_t heartbeat_generation, TimePoint now);
    [[nodiscard]] ComputeAdmissionResult ComputeAdmission(const std::string &node_id, std::optional<bool> drain);
    // Command polling and acknowledgements require the current healthy owner.
    [[nodiscard]] Status ValidateAgentSession(const std::string &node_id,
                                              const std::string &agent_instance_id) const;
    // Mark timed-out nodes stale; retain their inventory and reservations.
    std::size_t MarkStaleNodes(TimePoint now, std::chrono::milliseconds heartbeat_timeout);

    // Validate and retain a pending task without reserving capacity or launching
    // it. An existing ID returns AlreadyExists; the RPC layer checks replay
    // equivalence rather than replacing an existing specification here.
    Status SubmitTask(
        const TaskSpec &task,
        std::chrono::milliseconds lease_duration = std::chrono::milliseconds(30'000),
        TimePoint submitted_at = MonotonicClock::now());
    // Evaluate placement outside the state lock, then revalidate and reserve
    // atomically. Failure leaves the task pending rather than overcommitting.
    AllocationResult Allocate(const std::string &task_id, std::chrono::milliseconds lease_duration, TimePoint now);
    // Extend only the matching, still-active lease generation.
    LeaseResult RenewLease(const std::string &task_id, std::uint64_t generation, std::chrono::milliseconds lease_duration, TimePoint now);
    // Apply a legal generation-fenced transition. Terminal transitions release
    // the active reservation and retain placement for later inspection.
    Status ReportTaskState(const std::string &task_id, std::uint64_t generation, TaskState state, TimePoint now, std::string message = {});
    // Pending work can finish immediately; active work enters cancellation and
    // keeps its reservation until acknowledgement or lease expiry.
    Status CancelTask(TaskCancellationRequest request, TaskCancellationSnapshot *receipt = nullptr);
    bool RecordComputeProgress(const Allocation &allocation, const ComputeProgress &delta, TimePoint now,
                               ComputeYield *hint = nullptr);
    // Only for the capability-checked compute relay, not Agent RenewLease.
    std::optional<TimePoint> RefreshComputeLease(const Allocation &allocation, TimePoint now);
    // Stage a revisioned desired share. Reserve increases before delivery and
    // retain the previous reservation for decreases until acknowledgement.
    TaskComputeShareUpdateResult StageTaskComputeShareUpdate(
        const TaskComputeShareUpdateRequest &request, TimePoint now);
    // Commit or roll back the staged reservation using the Agent's outcome.
    // Matching repeated outcomes are idempotent; conflicting revisions fail.
    Status ResolveTaskComputeShareUpdate(
        const std::string &task_id, const std::string &allocation_id,
        std::uint64_t revision, bool applied, TimePoint now,
        std::string message = {});
    // Finish expired allocations and release capacity, independently of node health.
    std::size_t ExpireLeases(TimePoint now);
    // Bound terminal history without removing tasks still referenced by commands.
    void PruneTerminalTasks(const std::set<std::string> &protected_task_ids = {});

    [[nodiscard]] std::optional<NodeSnapshot> GetNode(const std::string &node_id) const;
    // Pages are ordered by ID and start strictly after after_node_id. Each
    // call is a snapshot, not a transaction spanning subsequent page requests.
    [[nodiscard]] NodeSnapshotPage ListNodesPage(
        std::string_view after_node_id, std::size_t page_size) const;
    [[nodiscard]] std::optional<TaskSnapshot> GetTask(const std::string &task_id) const;
    [[nodiscard]] std::vector<ComputePoolGroup> GetComputePool(TimePoint now) const;
    // Narrow routing lookup on the hot path; never copy inventory per operation.
    [[nodiscard]] std::optional<std::string> ComputeAgentInstance(const std::string &node_id) const;
    // Same exclusive-cursor semantics as ListNodesPage, ordered by task ID.
    [[nodiscard]] TaskSnapshotPage ListTasksPage(
        std::string_view after_task_id, std::size_t page_size, bool active_compute_only = false) const;

  private:
    struct ComputeResourceRecord {
        ComputeResourceDescriptor descriptor;
        ComputeUsage used;
    };

    struct NetworkChannelRecord {
        NetworkChannelDescriptor descriptor;
        std::uint64_t used_bandwidth_mbps{0};
    };

    struct NodeRecord {
        NodeDescriptor descriptor;
        std::string agent_instance_id;
        NodeHealth health{NodeHealth::kHealthy};
        std::uint64_t heartbeat_generation{0};
        TimePoint last_heartbeat;
        std::set<std::uint32_t> allocated_cpu_cores;
        std::uint64_t used_memory_bytes{0};
        std::string workload_health_error;
        std::vector<resource::ComputeResourceStatus> device_status;
        std::map<std::string, ComputeResourceRecord> compute_resources;
        std::map<std::string, NetworkChannelRecord> network_channels;
        bool compute_retired{false};
        bool compute_drain_requested{false};
        // Active allocation ID -> last opt-in for cooperative handoff.
        struct Volunteer {
            std::string task_id;
            TimePoint until;
        };
        std::map<std::string, Volunteer> volunteers;

        [[nodiscard]] bool AcceptsTasks() const { return descriptor.accepts_tasks && !compute_drain_requested; }
    };

    struct TaskRecord {
        TaskSpec spec;
        TaskState state{TaskState::kPending};
        std::optional<Allocation> allocation;
        std::optional<Allocation> last_allocation;
        std::uint64_t last_allocation_generation{0};
        std::chrono::milliseconds lease_duration{30'000};
        std::optional<TimePoint> queue_deadline;
        TimePoint queue_limit{};
        std::optional<TimePoint> claim_until;
        std::uint64_t claim_order{0};
        TimePoint next_yield_check{};
        struct Handoff {
            std::string node_id;
            std::string allocation_id;
            TimePoint until;
        };
        std::optional<Handoff> handoff;
        std::string status_message;
        std::optional<TaskComputeShareUpdate> compute_share_update;
        ComputeProgress compute_progress{};
    };

    struct TaskStateTransition {
        TaskState from;
        TaskState to;
    };

    static Status ValidateNode(const NodeDescriptor &node, const std::string &agent_instance_id,
                               std::uint64_t heartbeat_generation);
    static Status ValidateTask(const TaskSpec &task);
    static bool HasActiveAllocations(const NodeRecord &node);
    Status CheckDeviceOwnershipLocked(const NodeDescriptor &node) const;
    static bool IsTerminal(TaskState state);
    static bool CanReportTransition(TaskStateTransition transition);
    static NodeSnapshot MakeNodeSnapshot(const NodeRecord &node);
    static TaskSnapshot MakeTaskSnapshot(const TaskRecord &task);
    TaskRecord *ActiveSessionLocked(const Allocation &allocation, TimePoint now);

    bool TryCreateAllocation(const NodeRecord &node, const TaskSpec &task, Allocation *allocation) const;
    bool HasPriorClaimLocked(const NodeRecord &node, const TaskRecord &request, TimePoint now) const;
    void ReserveAllocation(NodeRecord *node, const Allocation &allocation);
    static void UnreserveAllocation(NodeRecord &node, const Allocation &allocation,
                                    const std::optional<TaskComputeShareUpdate> &share);
    ComputeYield YieldHintLocked(TaskRecord &active, const Allocation &allocation, TimePoint now);
    const Allocation *FirstVolunteerLocked(const NodeRecord &node, const TaskRecord &waiter,
                                           const Allocation &active, TimePoint now) const;
    void SupersedePendingComputeShareUpdate(TaskRecord *task,
                                            std::string message);
    void ReleaseAllocation(TaskRecord *task);
    Status FinishTask(TaskRecord *task, TaskState state, std::string message);
    mutable std::mutex mutex_;
    std::map<std::string, NodeRecord> nodes_;
    std::map<std::string, TaskRecord> tasks_;
    std::set<std::string> pending_sessions_;
    // Kind, custom kind and whether the device is a software reference.
    using DeviceGroup = std::tuple<ComputeKind, std::string, bool>;
    // One counter per device group, independent of task-history retention
    // and session churn.
    struct GroupActivity {
        std::uint64_t batches{0};
        ComputeServiceTotals service;
    };
    std::map<DeviceGroup, GroupActivity> activity_;
    std::uint64_t next_claim_order_{1};
    std::deque<std::string> terminal_task_order_;
    std::size_t max_terminal_tasks_{4'096};
    std::shared_ptr<const PlacementPolicy> placement_policy_;
    std::uint64_t next_allocation_generation_;
    std::uint64_t next_compute_share_update_revision_{1};
};

} // namespace drex::controller
