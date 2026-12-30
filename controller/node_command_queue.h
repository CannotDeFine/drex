#pragma once

#include "controller/resource_controller.h"

#include <bthread/condition_variable.h>
#include <bthread/mutex.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace drex::controller {

enum class NodeCommandKind : std::uint8_t {
    kLaunchTask,
    kCancelTask,
    kUpdateComputeShare,
};

enum class NodeCommandOutcome : std::uint8_t {
    kApplied,
    kRejected,
};

struct NodeCommand {
    std::string command_id;
    std::uint64_t sequence{0};
    std::string node_id;
    std::string agent_instance_id;
    NodeCommandKind kind{NodeCommandKind::kLaunchTask};
    Allocation allocation;
    ProcessSpec process;
    std::optional<TaskComputeShareUpdate> compute_share_update;
};

struct NodeCommandTarget {
    std::string node_id;
    std::string agent_instance_id;
};

struct NodeCommandAcknowledgement {
    NodeCommandTarget target;
    std::string command_id;
    std::uint64_t sequence{0};
    NodeCommandOutcome outcome{NodeCommandOutcome::kApplied};
};

enum class AcknowledgementClaimState : std::uint8_t {
    kClaimed,
    kDuplicate,
    kMissing,
    kConflict,
    kInProgress,
};

struct AcknowledgementClaim {
    AcknowledgementClaimState state{AcknowledgementClaimState::kMissing};
    std::optional<NodeCommand> command;
};

// Thread-safe, in-memory at-least-once delivery with bounded duplicate history.
// The service must validate Agent ownership before polling: Poll rebinds pending
// commands to that validated session. This queue does not authorize sessions.
class NodeCommandQueue {
  public:
    explicit NodeCommandQueue(std::size_t max_completed_commands = 4'096);

    // Deduplicate by allocation identity; cancellation supersedes queued launch.
    void EnqueueLaunch(const Allocation &allocation, const ProcessSpec &process,
                       const std::string &agent_instance_id);
    void EnqueueCancel(const Allocation &allocation, const std::string &agent_instance_id);
    void EnqueueComputeShareUpdate(
        const Allocation &allocation,
        const TaskComputeShareUpdate &update,
        const std::string &agent_instance_id);

    // Wait at most wait_timeout, returning copies without consuming commands.
    // Unacknowledged commands remain eligible for delivery on later polls.
    [[nodiscard]] std::vector<NodeCommand> Poll(const NodeCommandTarget &target,
                                                std::size_t max_commands,
                                                std::chrono::milliseconds wait_timeout);

    // Claim once before changing resource state. Complete the claim after the
    // state transition, or release it on failure so delivery can be retried.
    [[nodiscard]] AcknowledgementClaim ClaimAcknowledgement(
        const NodeCommandAcknowledgement &acknowledgement);
    void CompleteAcknowledgement(const std::string &command_id,
                                 NodeCommandOutcome outcome);
    void ReleaseAcknowledgement(const std::string &command_id);
    // Forget an obsolete command without treating it as successfully executed.
    void Discard(const std::string &command_id);

    struct Snapshot {
        std::size_t pending_commands{0};
        std::size_t completed_commands{0};
        std::size_t known_command_ids{0};
    };

    [[nodiscard]] Snapshot GetSnapshot() const;
    struct References {
        std::set<std::string> tasks;
        // Compute allocation ID -> task ID, including cancel/share commands.
        std::map<std::string, std::string> sessions;
    };
    [[nodiscard]] References PendingReferences() const;
    void DiscardEndedSessions(const std::set<std::string> &allocations);

  private:
    struct PendingCommand {
        NodeCommand command;
        bool acknowledgement_in_progress{false};
    };

    struct CompletedCommand {
        NodeCommand command;
        NodeCommandOutcome outcome{NodeCommandOutcome::kApplied};
    };

    void Enqueue(NodeCommandKind kind, const Allocation &allocation,
                 const ProcessSpec &process,
                 std::optional<TaskComputeShareUpdate> compute_share_update,
                 const std::string &agent_instance_id);
    [[nodiscard]] std::vector<NodeCommand> SelectCommands(
        const NodeCommandTarget &target, std::size_t max_commands) const;

    mutable bthread::Mutex mutex_;
    bthread::ConditionVariable wakeup_;
    std::map<std::string, std::deque<PendingCommand>> pending_by_node_;
    std::map<std::string, CompletedCommand> completed_by_id_;
    std::deque<std::string> completed_order_;
    std::map<std::string, std::uint64_t> next_sequence_by_node_;
    std::set<std::string> known_command_ids_;
    std::size_t max_completed_commands_{4'096};
};

} // namespace drex::controller
