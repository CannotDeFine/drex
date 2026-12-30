#include "controller/node_command_queue.h"

#include <algorithm>
#include <limits>
#include <mutex>
#include <utility>

namespace drex::controller {
namespace {

std::string CommandId(
    NodeCommandKind kind, const Allocation &allocation,
    const std::optional<TaskComputeShareUpdate> &compute_share_update =
        std::nullopt) {
    if (kind == NodeCommandKind::kUpdateComputeShare) {
        return "command-share-" + allocation.allocation_id + "-" +
               std::to_string(compute_share_update.has_value()
                                  ? compute_share_update->revision
                                  : 0);
    }
    const char *prefix = kind == NodeCommandKind::kLaunchTask
                             ? "command-launch-"
                             : "command-cancel-";
    return prefix + allocation.allocation_id + "-" +
           std::to_string(allocation.lease.generation);
}

bool MatchesAcknowledgement(const NodeCommand &command,
                            const NodeCommandAcknowledgement &acknowledgement) {
    return command.node_id == acknowledgement.target.node_id &&
           command.agent_instance_id == acknowledgement.target.agent_instance_id &&
           command.sequence == acknowledgement.sequence;
}

} // namespace

NodeCommandQueue::NodeCommandQueue(std::size_t max_completed_commands)
    : max_completed_commands_(
          std::max<std::size_t>(max_completed_commands, 1)) {}

void NodeCommandQueue::EnqueueLaunch(const Allocation &allocation,
                                     const ProcessSpec &process,
                                     const std::string &agent_instance_id) {
    Enqueue(NodeCommandKind::kLaunchTask, allocation, process, std::nullopt,
            agent_instance_id);
}

void NodeCommandQueue::EnqueueCancel(const Allocation &allocation,
                                     const std::string &agent_instance_id) {
    Enqueue(NodeCommandKind::kCancelTask, allocation, {}, std::nullopt,
            agent_instance_id);
}

void NodeCommandQueue::EnqueueComputeShareUpdate(
    const Allocation &allocation, const TaskComputeShareUpdate &update,
    const std::string &agent_instance_id) {
    Enqueue(NodeCommandKind::kUpdateComputeShare, allocation, {}, update,
            agent_instance_id);
}

void NodeCommandQueue::Enqueue(NodeCommandKind kind, const Allocation &allocation,
                               const ProcessSpec &process,
                               std::optional<TaskComputeShareUpdate> compute_share_update,
                               const std::string &agent_instance_id) {
    const std::string command_id =
        CommandId(kind, allocation, compute_share_update);
    std::lock_guard<bthread::Mutex> lock(mutex_);
    if (known_command_ids_.find(command_id) != known_command_ids_.end()) {
        return;
    }
    if (kind == NodeCommandKind::kLaunchTask &&
        known_command_ids_.find(CommandId(NodeCommandKind::kCancelTask, allocation)) !=
            known_command_ids_.end()) {
        return;
    }

    auto &commands = pending_by_node_[allocation.node_id];
    if (kind == NodeCommandKind::kCancelTask) {
        for (const auto &pending : commands) {
            if (pending.command.kind == NodeCommandKind::kLaunchTask &&
                pending.command.allocation.allocation_id ==
                    allocation.allocation_id &&
                pending.command.allocation.lease.generation ==
                    allocation.lease.generation) {
                known_command_ids_.erase(pending.command.command_id);
            }
        }
        commands.erase(std::remove_if(commands.begin(), commands.end(),
                                      [&allocation](const PendingCommand &pending) {
                                          return pending.command.kind == NodeCommandKind::kLaunchTask &&
                                                 pending.command.allocation.allocation_id ==
                                                     allocation.allocation_id &&
                                                 pending.command.allocation.lease.generation ==
                                                     allocation.lease.generation;
                                      }),
                       commands.end());
    }

    std::uint64_t &next_sequence = next_sequence_by_node_[allocation.node_id];
    if (next_sequence == 0) {
        next_sequence = 1;
    }
    NodeCommand command;
    command.command_id = command_id;
    command.sequence = next_sequence;
    command.node_id = allocation.node_id;
    command.agent_instance_id = agent_instance_id;
    command.kind = kind;
    command.allocation = allocation;
    command.process = process;
    command.compute_share_update = std::move(compute_share_update);
    if (next_sequence != std::numeric_limits<std::uint64_t>::max()) {
        ++next_sequence;
    }

    commands.push_back(PendingCommand{std::move(command), false});
    known_command_ids_.insert(command_id);
    wakeup_.notify_all();
}

std::vector<NodeCommand> NodeCommandQueue::SelectCommands(
    const NodeCommandTarget &target, std::size_t max_commands) const {
    std::vector<NodeCommand> result;
    const auto commands = pending_by_node_.find(target.node_id);
    if (commands == pending_by_node_.end()) {
        return result;
    }
    for (const auto &pending : commands->second) {
        if (pending.acknowledgement_in_progress ||
            pending.command.agent_instance_id != target.agent_instance_id) {
            continue;
        }
        result.push_back(pending.command);
        if (result.size() == max_commands) {
            break;
        }
    }
    return result;
}

std::vector<NodeCommand> NodeCommandQueue::Poll(const NodeCommandTarget &target,
                                                std::size_t max_commands,
                                                std::chrono::milliseconds wait_timeout) {
    std::unique_lock<bthread::Mutex> lock(mutex_);
    auto node_commands = pending_by_node_.find(target.node_id);
    if (node_commands != pending_by_node_.end()) {
        for (auto &pending : node_commands->second) {
            pending.command.agent_instance_id = target.agent_instance_id;
        }
    }
    std::vector<NodeCommand> commands = SelectCommands(target, max_commands);
    const auto deadline = std::chrono::steady_clock::now() + wait_timeout;
    while (commands.empty() && wait_timeout > std::chrono::milliseconds::zero()) {
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
            deadline - std::chrono::steady_clock::now());
        if (remaining <= std::chrono::microseconds::zero()) {
            break;
        }
        wakeup_.wait_for(lock, static_cast<long>(remaining.count()));
        commands = SelectCommands(target, max_commands);
    }
    return commands;
}

AcknowledgementClaim NodeCommandQueue::ClaimAcknowledgement(
    const NodeCommandAcknowledgement &acknowledgement) {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    const auto completed = completed_by_id_.find(acknowledgement.command_id);
    if (completed != completed_by_id_.end()) {
        if (!MatchesAcknowledgement(completed->second.command, acknowledgement) ||
            completed->second.outcome != acknowledgement.outcome) {
            return {AcknowledgementClaimState::kConflict, std::nullopt};
        }
        return {AcknowledgementClaimState::kDuplicate, completed->second.command};
    }

    const auto node_commands = pending_by_node_.find(acknowledgement.target.node_id);
    if (node_commands == pending_by_node_.end()) {
        return {AcknowledgementClaimState::kMissing, std::nullopt};
    }
    const auto pending = std::find_if(
        node_commands->second.begin(), node_commands->second.end(),
        [&acknowledgement](const PendingCommand &candidate) {
            return candidate.command.command_id == acknowledgement.command_id;
        });
    if (pending == node_commands->second.end()) {
        return {AcknowledgementClaimState::kMissing, std::nullopt};
    }
    if (!MatchesAcknowledgement(pending->command, acknowledgement)) {
        return {AcknowledgementClaimState::kConflict, std::nullopt};
    }
    if (pending->acknowledgement_in_progress) {
        return {AcknowledgementClaimState::kInProgress, std::nullopt};
    }
    pending->acknowledgement_in_progress = true;
    return {AcknowledgementClaimState::kClaimed, pending->command};
}

void NodeCommandQueue::CompleteAcknowledgement(const std::string &command_id,
                                               NodeCommandOutcome outcome) {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    for (auto node = pending_by_node_.begin(); node != pending_by_node_.end();
         ++node) {
        auto &commands = node->second;
        const auto pending = std::find_if(
            commands.begin(), commands.end(), [&command_id](const PendingCommand &candidate) {
                return candidate.command.command_id == command_id;
            });
        if (pending == commands.end() || !pending->acknowledgement_in_progress) {
            continue;
        }
        const auto [completed, inserted] = completed_by_id_.emplace(
            command_id, CompletedCommand{pending->command, outcome});
        (void)completed;
        if (inserted) {
            completed_order_.push_back(command_id);
        }
        commands.erase(pending);
        if (commands.empty()) {
            pending_by_node_.erase(node);
        }
        while (completed_order_.size() > max_completed_commands_) {
            std::string expired_id = std::move(completed_order_.front());
            completed_order_.pop_front();
            completed_by_id_.erase(expired_id);
            known_command_ids_.erase(expired_id);
        }
        return;
    }
}

void NodeCommandQueue::ReleaseAcknowledgement(const std::string &command_id) {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    for (auto &[node_id, commands] : pending_by_node_) {
        (void)node_id;
        const auto pending = std::find_if(
            commands.begin(), commands.end(), [&command_id](const PendingCommand &candidate) {
                return candidate.command.command_id == command_id;
            });
        if (pending != commands.end()) {
            pending->acknowledgement_in_progress = false;
            wakeup_.notify_all();
            return;
        }
    }
}

void NodeCommandQueue::Discard(const std::string &command_id) {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    for (auto node = pending_by_node_.begin(); node != pending_by_node_.end();
         ++node) {
        auto &commands = node->second;
        const auto pending = std::find_if(
            commands.begin(), commands.end(), [&command_id](const PendingCommand &candidate) {
                return candidate.command.command_id == command_id;
            });
        if (pending != commands.end() &&
            !(pending->command.allocation.compute_session && pending->acknowledgement_in_progress)) {
            commands.erase(pending);
            known_command_ids_.erase(command_id);
            if (commands.empty()) {
                pending_by_node_.erase(node);
            }
            return;
        }
    }
}

NodeCommandQueue::Snapshot NodeCommandQueue::GetSnapshot() const {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    std::size_t pending_commands = 0;
    for (const auto &[node_id, commands] : pending_by_node_) {
        (void)node_id;
        pending_commands += commands.size();
    }
    return {pending_commands, completed_by_id_.size(),
            known_command_ids_.size()};
}

NodeCommandQueue::References NodeCommandQueue::PendingReferences() const {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    References referenced;
    for (const auto &[node_id, commands] : pending_by_node_) {
        (void)node_id;
        for (const auto &pending : commands) {
            const auto &allocation = pending.command.allocation;
            referenced.tasks.insert(allocation.task_id);
            if (allocation.compute_session && !pending.acknowledgement_in_progress) {
                referenced.sessions.emplace(allocation.allocation_id, allocation.task_id);
            }
        }
    }
    return referenced;
}

void NodeCommandQueue::DiscardEndedSessions(const std::set<std::string> &allocations) {
    std::lock_guard<bthread::Mutex> lock(mutex_);
    for (auto node = pending_by_node_.begin(); node != pending_by_node_.end();) {
        auto &commands = node->second;
        const auto ended = [&](const PendingCommand &pending) {
            const auto &allocation = pending.command.allocation;
            if (!allocation.compute_session || pending.acknowledgement_in_progress ||
                allocations.count(allocation.allocation_id) == 0) {
                return false;
            }
            known_command_ids_.erase(pending.command.command_id);
            return true;
        };
        commands.erase(std::remove_if(commands.begin(), commands.end(), ended), commands.end());
        if (commands.empty()) {
            node = pending_by_node_.erase(node);
        } else {
            ++node;
        }
    }
}

} // namespace drex::controller
