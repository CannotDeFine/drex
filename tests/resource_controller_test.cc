#include "controller/resource_controller.h"
#include "controller/placement_policy.h"

#include "common/control_limits.h"

#include <algorithm>
#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>

namespace {

using namespace std::chrono_literals;
using drex::controller::ComputeCapacity;
using drex::controller::ComputeKind;
using drex::controller::ComputeRequirement;
using drex::controller::ComputeResourceDescriptor;
using drex::controller::ComputeTier;
using drex::controller::MonotonicClock;
using drex::controller::NetworkChannelDescriptor;
using drex::controller::NetworkKind;
using drex::controller::NetworkRequirement;
using drex::controller::NodeDescriptor;
using drex::controller::NodeHealth;
using drex::controller::PlacementCandidate;
using drex::controller::PlacementDecision;
using drex::controller::PlacementPolicy;
using drex::controller::ProcessSpec;
using drex::controller::ResourceController;
using drex::controller::Status;
using drex::controller::StatusCode;
using drex::controller::TaskComputeShareUpdateRequest;
using drex::controller::TaskComputeShareUpdateState;
using drex::controller::TaskSpec;
using drex::controller::TaskState;

constexpr char kAgentInstance[] = "agent-instance-a";

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool ExpectStatus(const Status &status, StatusCode expected, const std::string &message) {
    if (status.code() != expected) {
        std::cerr << "FAIL: " << message << "; status message: " << status.message() << '\n';
        return false;
    }
    return true;
}

ComputeResourceDescriptor MakeComputeResource(std::string resource_id, ComputeKind kind, std::string profile,
                                              ComputeTier tier) {
    ComputeResourceDescriptor resource;
    resource.resource_id = std::move(resource_id);
    resource.kind = kind;
    resource.vendor = "simulated-vendor";
    resource.model = resource.resource_id + "-model";
    resource.profile = std::move(profile);
    resource.tier = tier;
    resource.labels.emplace("backend", "simulated");
    if (tier == ComputeTier::kLow) {
        resource.capacity = ComputeCapacity{4'096, 20, 100};
    } else if (tier == ComputeTier::kMedium) {
        resource.capacity = ComputeCapacity{16'384, 80, 100};
    } else {
        resource.capacity = ComputeCapacity{65'536, 240, 100};
    }
    return resource;
}

ComputeRequirement MakeComputeRequirement(ComputeKind kind, std::uint32_t utilization_percent) {
    ComputeRequirement requirement;
    requirement.kind = kind;
    requirement.count = 1;
    requirement.memory_bytes = 8'192;
    requirement.compute_units = 20;
    requirement.utilization_percent = utilization_percent;
    return requirement;
}

NodeDescriptor MakeGpuNode() {
    NodeDescriptor node;
    node.node_id = "node-a";
    node.endpoint = "127.0.0.1:50051";
    node.accepts_tasks = true;
    node.cpu_core_count = 4;
    node.memory_bytes = 16'384;
    node.compute_resources.push_back(MakeComputeResource("gpu-0", ComputeKind::kGpu, "gpu-medium", ComputeTier::kMedium));
    return node;
}

TaskSpec MakeGpuTask(std::string task_id, std::uint32_t utilization_percent) {
    TaskSpec task;
    task.task_id = std::move(task_id);
    task.process = ProcessSpec{{"/bin/true"}, {}, "/tmp"};
    task.cpu_core_count = 2;
    task.memory_bytes = 1'024;
    task.compute_resources.push_back(MakeComputeRequirement(ComputeKind::kGpu, utilization_percent));
    return task;
}

bool TestIndependentDeviceAdmission() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    auto node = MakeGpuNode();
    node.execution_model_version = 1;
    node.compute_resources.push_back(MakeComputeResource(
        "cpu:host", ComputeKind::kCpu, "cpu-medium", ComputeTier::kMedium));
    std::vector<drex::resource::ComputeResourceStatus> statuses{
        {"gpu-0", true, {}}, {"cpu:host", true, {}}};
    bool ok = Expect(controller.RegisterNode(node, kAgentInstance, 1, now, {}, statuses).ok(),
                     "independent node requires and accepts complete device status");
    auto gpu = MakeGpuTask("gpu-only", 40);
    gpu.cpu_core_count = 0;
    gpu.memory_bytes = 0;
    ok &= Expect(controller.SubmitTask(gpu).ok(), "GPU-only request needs no host reservation");
    const auto allocated = controller.Allocate(gpu.task_id, 30s, now);
    ok &= Expect(allocated.status.ok() && allocated.allocation &&
                     allocated.allocation->cpu_core_ids.empty() && allocated.allocation->memory_bytes == 0,
                 "GPU-only allocation must not reserve implicit host resources");
    const auto usage = controller.GetNode(node.node_id);
    ok &= Expect(usage && usage->used_cpu_core_count == 0 && usage->used_memory_bytes == 0,
                 "GPU accounting must be independent of host CPU and memory");
    statuses[0] = {"gpu-0", false, "backend unavailable"};
    ok &= Expect(controller.Heartbeat(node.node_id, kAgentInstance, 2, now, true, {}, statuses).ok(),
                 "GPU outage can be reported while allocations remain active");
    auto cpu = MakeGpuTask("cpu-only", 1);
    cpu.compute_resources.clear();
    ok &= Expect(controller.SubmitTask(cpu).ok() && controller.Allocate(cpu.task_id, 30s, now).status.ok(),
                 "GPU outage must not block CPU placement");
    gpu.task_id = "gpu-wait";
    gpu.compute_resources[0].memory_bytes = 0;
    ok &= Expect(controller.SubmitTask(gpu).ok() && !controller.Allocate(gpu.task_id, 30s, now).status.ok(),
                 "unavailable GPU must reject new placement");
    auto invalid = statuses;
    invalid[1].resource_id = "gpu-0";
    ok &= Expect(!controller.Heartbeat(node.node_id, kAgentInstance, 3, now, true, {}, invalid).ok(),
                 "duplicate device status must not partially mutate admission");
    statuses[0] = {"gpu-0", true, {}};
    statuses[1] = {"cpu:host", false, "CPU cleanup blocked"};
    ok &= Expect(controller.Heartbeat(node.node_id, kAgentInstance, 3, now, true, {}, statuses).ok() &&
                     controller.Allocate(gpu.task_id, 30s, now).status.ok(),
                 "GPU recovers independently while CPU is unavailable");
    auto combined = MakeGpuTask("combined", 10);
    ok &= Expect(controller.SubmitTask(combined).ok() &&
                     !controller.Allocate(combined.task_id, 30s, now).status.ok(),
                 "combined request must require both devices to be available");
    statuses[1] = {"cpu:host", true, {}};
    ok &= Expect(controller.Heartbeat(node.node_id, kAgentInstance, 4, now, true, {}, statuses).ok(),
                 "CPU admission can recover without replacing GPU inventory");
    const auto combination = controller.Allocate(combined.task_id, 30s, now);
    ok &= Expect(combination.status.ok() && combination.allocation &&
                     combination.allocation->cpu_core_ids.size() == 2 &&
                     combination.allocation->compute_resources.size() == 1,
                 "explicit combined requests must atomically reserve both device paths");
    ok &= Expect(!controller.Heartbeat(node.node_id, kAgentInstance, 5, now, true).ok(),
                 "device-aware heartbeat cannot silently fall back to node-wide admission");
    ResourceController legacy;
    ok &= Expect(legacy.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now).ok() &&
                     legacy.SubmitTask(gpu).ok() && !legacy.Allocate(gpu.task_id, 30s, now).status.ok(),
                 "device-only work must not be placed on legacy Agents");
    return ok;
}

bool TestCpuUtilizationPlacementAndAccounting() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    auto node = MakeGpuNode();
    auto task = MakeGpuTask("cpu-low", 0);
    task.compute_resources.clear();
    task.cpu_core_count = 1;
    task.cpu_utilization_percent = 25;
    bool ok = Expect(controller.RegisterNode(node, kAgentInstance, 1, now).ok(), "CPU fixture should register");
    ok &= Expect(controller.SubmitTask(task).ok() && !controller.Allocate(task.task_id, 30s, now).status.ok(),
                 "CPU quota requests must not land on Agents without enforcement capability");
    auto cpu = MakeComputeResource("cpu:host", ComputeKind::kCpu, "linux-cpu", ComputeTier::kMedium);
    cpu.capacity.compute_units = node.cpu_core_count;
    cpu.labels["drex.control.cpu-utilization"] = "cpu.max";
    node.compute_resources.push_back(std::move(cpu));
    ok &= Expect(controller.RegisterNode(node, kAgentInstance, 2, now).ok(), "quota-capable node should register");
    const auto low = controller.Allocate(task.task_id, 30s, now);
    ok &= Expect(low.status.ok() && low.allocation && low.allocation->cpu_utilization_percent == 25,
                 "concrete allocation must preserve CPU utilization");
    task.task_id = "cpu-high";
    task.cpu_utilization_percent = 75;
    ok &= Expect(controller.SubmitTask(task).ok(), "high CPU task should submit");
    const auto high = controller.Allocate(task.task_id, 30s, now);
    ok &= Expect(high.status.ok() && high.allocation && high.allocation->cpu_utilization_percent == 75,
                 "second CPU utilization must remain independent");
    if (low.allocation && high.allocation) {
        const auto usage = controller.GetNode(node.node_id);
        ok &= Expect(low.allocation->cpu_core_ids != high.allocation->cpu_core_ids &&
                         usage && usage->used_cpu_core_count == 2,
                     "fractional utilization must not change exclusive-core reservation or overcommit CPUs");
    }
    task.task_id = "invalid-cpu-util";
    task.cpu_utilization_percent = 101;
    ok &= Expect(!controller.SubmitTask(task).ok(), "utilization beyond 100 must fail admission");
    task.cpu_utilization_percent = 25;
    task.cpu_core_count = 0;
    task.memory_bytes = 0;
    ok &= Expect(!controller.SubmitTask(task).ok(), "CPU utilization without a CPU allocation must fail admission");
    return ok;
}

bool TestAllocationAccountingAndIdempotentRelease() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    ok &= ExpectStatus(controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now), StatusCode::kOk,
                       "node registration should succeed");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("task-1", 60)), StatusCode::kOk, "first task submission should succeed");

    const auto first = controller.Allocate("task-1", 30s, now);
    ok &= ExpectStatus(first.status, StatusCode::kOk, "first task should allocate");
    if (!first.allocation.has_value()) {
        return Expect(false, "successful allocation should include allocation data");
    }
    ok &= Expect(first.allocation->node_id == "node-a", "allocation should identify the selected node");
    ok &= Expect(first.allocation->cpu_core_ids.size() == 2 && first.allocation->cpu_core_ids[0] == 0 &&
                     first.allocation->cpu_core_ids[1] == 1,
                 "allocation should include deterministic CPU core IDs");
    ok &= Expect(first.allocation->compute_resources.size() == 1 && first.allocation->compute_resources[0].resource_id == "gpu-0",
                 "allocation should include the concrete compute resource ID");

    const auto allocated_node = controller.GetNode("node-a");
    if (!allocated_node.has_value()) {
        return Expect(false, "registered node should be queryable");
    }
    ok &= Expect(allocated_node->used_cpu_core_count == 2, "CPU usage should be reserved");
    ok &= Expect(allocated_node->used_memory_bytes == 1'024, "node memory should be reserved");
    ok &= Expect(allocated_node->compute_resources[0].used.utilization_percent == 60,
                 "compute scheduling share should be reserved");

    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("task-2", 50)), StatusCode::kOk, "second task submission should succeed");
    const auto overcommitted = controller.Allocate("task-2", 30s, now);
    ok &= ExpectStatus(overcommitted.status, StatusCode::kResourceExhausted,
                       "compute scheduling share must not be overcommitted");
    ok &= Expect(!overcommitted.allocation.has_value(), "rejected allocation should not return allocation data");

    const auto generation = first.allocation->lease.generation;
    ok &= ExpectStatus(controller.ReportTaskState("task-1", generation, TaskState::kRunning, now), StatusCode::kOk,
                       "allocated task should enter running state");
    ok &= ExpectStatus(controller.ReportTaskState("task-1", generation, TaskState::kSucceeded, now), StatusCode::kOk,
                       "running task should complete");
    ok &= ExpectStatus(controller.ReportTaskState("task-1", generation, TaskState::kSucceeded, now), StatusCode::kOk,
                       "repeated completion should be idempotent");

    const auto released_node = controller.GetNode("node-a");
    if (!released_node.has_value()) {
        return Expect(false, "node should remain queryable after release");
    }
    ok &= Expect(released_node->used_cpu_core_count == 0, "completion should release CPU cores exactly once");
    ok &= Expect(released_node->used_memory_bytes == 0, "completion should release node memory exactly once");
    ok &= Expect(released_node->compute_resources[0].used.utilization_percent == 0,
                 "completion should release compute capacity exactly once");

    const auto second = controller.Allocate("task-2", 30s, now);
    ok &= ExpectStatus(second.status, StatusCode::kOk, "released capacity should be reusable");
    return ok;
}

bool TestRuntimeComputeShareAccounting() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    ok &= ExpectStatus(
        controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now),
        StatusCode::kOk, "runtime-share node should register");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("share-task", 60)),
                       StatusCode::kOk,
                       "runtime-share task should submit");
    const auto allocation = controller.Allocate("share-task", 30s, now);
    if (!allocation.allocation.has_value()) {
        return Expect(false, "runtime-share task should allocate");
    }
    const auto generation = allocation.allocation->lease.generation;
    const std::string allocation_id = allocation.allocation->allocation_id;
    ok &= ExpectStatus(
        controller.ReportTaskState("share-task", generation,
                                   TaskState::kRunning, now),
        StatusCode::kOk, "runtime-share task should enter running state");

    const TaskComputeShareUpdateRequest increase{"share-task", {}, 80, 0};
    const auto staged_increase =
        controller.StageTaskComputeShareUpdate(increase, now);
    ok &= ExpectStatus(staged_increase.status, StatusCode::kOk,
                       "share increase should stage");
    if (!staged_increase.update.has_value()) {
        return Expect(false, "staged share increase should return an update");
    }
    const std::uint64_t increase_revision =
        staged_increase.update->revision;
    ok &= Expect(staged_increase.command_required &&
                     staged_increase.update->state ==
                         TaskComputeShareUpdateState::kPending,
                 "share increase should require an Agent command");
    const auto increased_node = controller.GetNode("node-a");
    ok &= Expect(
        increased_node.has_value() &&
            increased_node->compute_resources.front()
                    .used.utilization_percent == 80,
        "Controller should reserve an increase before sending the command");

    const auto duplicate =
        controller.StageTaskComputeShareUpdate(increase, now);
    ok &= ExpectStatus(duplicate.status, StatusCode::kOk,
                       "identical pending update should be idempotent");
    ok &= Expect(duplicate.update.has_value() &&
                     duplicate.update->revision == increase_revision &&
                     !duplicate.command_required,
                 "identical update should preserve its revision without another command");
    ok &= ExpectStatus(
        controller.StageTaskComputeShareUpdate(
                      {"share-task", {}, 70, increase_revision}, now)
            .status,
        StatusCode::kFailedPrecondition,
        "a conflicting update should not replace a pending update");

    ok &= ExpectStatus(
        controller.ResolveTaskComputeShareUpdate(
            "share-task", allocation_id, increase_revision, false, now,
            "runtime rejected update"),
        StatusCode::kOk, "rejected increase should resolve");
    const auto rejected_task = controller.GetTask("share-task");
    const auto rejected_node = controller.GetNode("node-a");
    ok &= Expect(
        rejected_task.has_value() && rejected_task->allocation.has_value() &&
            rejected_task->allocation->compute_resources.front()
                    .utilization_percent == 60 &&
            rejected_task->compute_share_update.has_value() &&
            rejected_task->compute_share_update->state ==
                TaskComputeShareUpdateState::kRejected &&
            rejected_node.has_value() &&
            rejected_node->compute_resources.front()
                    .used.utilization_percent == 60,
        "rejected increase should roll back the reservation and preserve allocation state");
    ok &= ExpectStatus(
        controller.ResolveTaskComputeShareUpdate(
            "share-task", allocation_id, increase_revision, false, now),
        StatusCode::kOk, "repeated matching resolution should be idempotent");
    ok &= ExpectStatus(
        controller.ResolveTaskComputeShareUpdate(
            "share-task", allocation_id, increase_revision, true, now),
        StatusCode::kFailedPrecondition,
        "a resolved update should reject a conflicting outcome");

    ok &= ExpectStatus(
        controller.StageTaskComputeShareUpdate(
                      {"share-task", {}, 30, increase_revision + 1}, now)
            .status,
        StatusCode::kFailedPrecondition,
        "stale expected revision should be rejected");
    const auto staged_decrease = controller.StageTaskComputeShareUpdate(
        {"share-task", {}, 30, increase_revision}, now);
    ok &= ExpectStatus(staged_decrease.status, StatusCode::kOk,
                       "share decrease should stage");
    if (!staged_decrease.update.has_value()) {
        return Expect(false, "staged share decrease should return an update");
    }
    const std::uint64_t decrease_revision = staged_decrease.update->revision;
    const auto pending_decrease_node = controller.GetNode("node-a");
    ok &= Expect(
        pending_decrease_node.has_value() &&
            pending_decrease_node->compute_resources.front()
                    .used.utilization_percent == 60,
        "Controller should retain a decrease reservation until Agent acknowledgement");
    ok &= ExpectStatus(controller.ResolveTaskComputeShareUpdate(
                           "share-task", allocation_id, decrease_revision,
                           true, now),
                       StatusCode::kOk,
                       "applied decrease should resolve");
    const auto decreased_task = controller.GetTask("share-task");
    const auto decreased_node = controller.GetNode("node-a");
    ok &= Expect(
        decreased_task.has_value() && decreased_task->allocation.has_value() &&
            decreased_task->allocation->compute_resources.front()
                    .utilization_percent == 30 &&
            decreased_node.has_value() &&
            decreased_node->compute_resources.front()
                    .used.utilization_percent == 30,
        "applied decrease should update the allocation and release capacity");

    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("competing-task", 60)),
                       StatusCode::kOk,
                       "competing task should submit");
    const auto competing = controller.Allocate("competing-task", 30s, now);
    if (!competing.allocation.has_value()) {
        return Expect(false, "competing task should allocate after decrease");
    }
    ok &= ExpectStatus(controller.ReportTaskState(
                           "competing-task",
                           competing.allocation->lease.generation,
                           TaskState::kRunning, now),
                       StatusCode::kOk,
                       "competing task should enter running state");
    ok &= ExpectStatus(
        controller.StageTaskComputeShareUpdate(
                      {"share-task", {}, 50, decrease_revision}, now)
            .status,
        StatusCode::kResourceExhausted,
        "share increase should respect capacity used by other tasks");
    ok &= ExpectStatus(controller.ReportTaskState(
                           "competing-task",
                           competing.allocation->lease.generation,
                           TaskState::kSucceeded, now),
                       StatusCode::kOk,
                       "competing task should release its share");

    const auto no_op = controller.StageTaskComputeShareUpdate(
        {"share-task", {}, 30, decrease_revision}, now);
    ok &= ExpectStatus(no_op.status, StatusCode::kOk,
                       "already-applied share should be accepted");
    ok &= Expect(no_op.update.has_value() && !no_op.command_required &&
                     no_op.update->state ==
                         TaskComputeShareUpdateState::kApplied,
                 "already-applied share should resolve without an Agent command");
    if (!no_op.update.has_value()) {
        return false;
    }

    const auto final_increase = controller.StageTaskComputeShareUpdate(
        {"share-task", {}, 50, no_op.update->revision}, now);
    if (!final_increase.update.has_value()) {
        return Expect(false, "final share increase should stage");
    }
    ok &= ExpectStatus(controller.ReportTaskState(
                           "share-task", generation,
                           TaskState::kSucceeded, now),
                       StatusCode::kOk,
                       "task completion should supersede its pending update");
    const auto terminal_task = controller.GetTask("share-task");
    const auto released_node = controller.GetNode("node-a");
    ok &= Expect(
        terminal_task.has_value() &&
            terminal_task->compute_share_update.has_value() &&
            terminal_task->compute_share_update->state ==
                TaskComputeShareUpdateState::kSuperseded &&
            released_node.has_value() &&
            released_node->compute_resources.front()
                    .used.utilization_percent == 0,
        "terminal transition should release the pending reservation exactly once");
    ok &= ExpectStatus(
        controller.ResolveTaskComputeShareUpdate(
            "share-task", allocation_id, final_increase.update->revision,
            true, now),
        StatusCode::kOk,
        "late acknowledgement for a superseded update should be idempotent");
    return ok;
}

bool TestRuntimeComputeShareAcknowledgementAtLeaseDeadline() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = ExpectStatus(
        controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now),
        StatusCode::kOk, "lease-boundary node should register");
    ok &= ExpectStatus(
        controller.SubmitTask(MakeGpuTask("lease-boundary-share", 40)),
        StatusCode::kOk, "lease-boundary task should submit");
    const auto allocation =
        controller.Allocate("lease-boundary-share", 10ms, now);
    if (!allocation.allocation.has_value()) {
        return Expect(false, "lease-boundary task should allocate");
    }
    ok &= ExpectStatus(
        controller.ReportTaskState(
            "lease-boundary-share",
            allocation.allocation->lease.generation, TaskState::kRunning,
            now),
        StatusCode::kOk, "lease-boundary task should enter running state");
    const auto update = controller.StageTaskComputeShareUpdate(
        {"lease-boundary-share", {}, 60, 0}, now);
    if (!update.update.has_value()) {
        return Expect(false, "lease-boundary update should stage");
    }

    ok &= ExpectStatus(
        controller.ResolveTaskComputeShareUpdate(
            "lease-boundary-share",
            allocation.allocation->allocation_id, update.update->revision,
            true, now + 10ms),
        StatusCode::kOk,
        "acknowledgement at the exact deadline should reconcile as expiry");
    const auto task = controller.GetTask("lease-boundary-share");
    const auto node = controller.GetNode("node-a");
    ok &= Expect(
        task.has_value() && task->state == TaskState::kExpired &&
            !task->allocation.has_value() &&
            task->compute_share_update.has_value() &&
            task->compute_share_update->state ==
                TaskComputeShareUpdateState::kSuperseded &&
            node.has_value() &&
            node->compute_resources.front().used.utilization_percent == 0,
        "expired acknowledgement should supersede its update and release the reserved increase");

    ok &= ExpectStatus(
        controller.SubmitTask(
            MakeGpuTask("request-deadline-share", 40)),
        StatusCode::kOk, "request-deadline task should submit");
    const auto request_deadline_allocation = controller.Allocate(
        "request-deadline-share", 10ms, now + 10ms);
    if (!request_deadline_allocation.allocation.has_value()) {
        return Expect(false, "request-deadline task should allocate");
    }
    ok &= ExpectStatus(
        controller.ReportTaskState(
            "request-deadline-share",
            request_deadline_allocation.allocation->lease.generation,
            TaskState::kRunning, now + 10ms),
        StatusCode::kOk,
        "request-deadline task should enter running state");
    ok &= ExpectStatus(
        controller.StageTaskComputeShareUpdate(
                      {"request-deadline-share", {}, 60, 0},
                      now + 20ms)
            .status,
        StatusCode::kFailedPrecondition,
        "share request at the exact deadline should expire the allocation");
    const auto request_deadline_task =
        controller.GetTask("request-deadline-share");
    const auto request_deadline_node = controller.GetNode("node-a");
    ok &= Expect(
        request_deadline_task.has_value() &&
            request_deadline_task->state == TaskState::kExpired &&
            request_deadline_node.has_value() &&
            request_deadline_node->compute_resources.front()
                    .used.utilization_percent == 0,
        "expired share request should release its allocation immediately");
    return ok;
}

bool TestRuntimeComputeShareRequiresUnambiguousResource() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    NodeDescriptor node = MakeGpuNode();
    node.compute_resources.push_back(MakeComputeResource(
        "gpu-1", ComputeKind::kGpu, "gpu-medium", ComputeTier::kMedium));
    TaskSpec task = MakeGpuTask("multi-resource-share", 20);
    task.compute_resources.front().count = 2;

    bool ok = ExpectStatus(
        controller.RegisterNode(node, kAgentInstance, 1, now),
        StatusCode::kOk, "multi-resource node should register");
    ok &= ExpectStatus(controller.SubmitTask(task), StatusCode::kOk,
                       "multi-resource task should submit");
    const auto allocation =
        controller.Allocate("multi-resource-share", 30s, now);
    if (!allocation.allocation.has_value()) {
        return Expect(false, "multi-resource task should allocate");
    }
    ok &= ExpectStatus(
        controller.ReportTaskState(
            "multi-resource-share", allocation.allocation->lease.generation,
            TaskState::kRunning, now),
        StatusCode::kOk, "multi-resource task should enter running state");
    ok &= ExpectStatus(
        controller.StageTaskComputeShareUpdate(
                      {"multi-resource-share", {}, 40, 0}, now)
            .status,
        StatusCode::kInvalidArgument,
        "multi-resource update should require an explicit resource ID");
    const auto selected = controller.StageTaskComputeShareUpdate(
        {"multi-resource-share", "gpu-1", 40, 0}, now);
    ok &= ExpectStatus(selected.status, StatusCode::kOk,
                       "explicit accelerator update should stage");
    ok &= Expect(selected.update.has_value() &&
                     selected.update->resource_id == "gpu-1",
                 "explicit update should select the requested accelerator");
    return ok;
}

bool TestLeaseRenewalAndExpiry() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    ok &= ExpectStatus(controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now), StatusCode::kOk,
                       "node registration should succeed");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("leased-task", 40)), StatusCode::kOk, "leased task submission should succeed");
    const auto allocation = controller.Allocate("leased-task", 10ms, now);
    if (!allocation.allocation.has_value()) {
        return Expect(false, "leased task should allocate");
    }

    const auto generation = allocation.allocation->lease.generation;
    const auto renewal = controller.RenewLease("leased-task", generation, 20ms, now + 5ms);
    ok &= ExpectStatus(renewal.status, StatusCode::kOk, "active lease should renew");
    ok &= Expect(renewal.lease.has_value() && renewal.lease->expires_at == now + 25ms, "renewal should extend from renewal time");
    ok &= Expect(controller.ExpireLeases(now + 24ms) == 0, "renewed lease should remain active before its deadline");
    ok &= Expect(controller.ExpireLeases(now + 25ms) == 1, "lease should expire at its deadline");
    ok &= Expect(controller.ExpireLeases(now + 30ms) == 0, "expired lease should be released only once");

    const auto task = controller.GetTask("leased-task");
    if (!task.has_value()) {
        return Expect(false, "expired task should remain queryable");
    }
    ok &= Expect(task->state == TaskState::kExpired, "lease expiry should move task to expired state");
    ok &= Expect(!task->allocation.has_value(), "expired task should not retain an active allocation");

    const auto node = controller.GetNode("node-a");
    if (!node.has_value()) {
        return Expect(false, "node should remain queryable after expiry");
    }
    ok &= Expect(node->used_cpu_core_count == 0 && node->compute_resources[0].used.utilization_percent == 0,
                 "lease expiry should release all reserved resources");

    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("late-report-task", 40)), StatusCode::kOk,
                       "late-report task submission should succeed");
    const auto late_allocation = controller.Allocate("late-report-task", 10ms, now + 30ms);
    if (!late_allocation.allocation.has_value()) {
        return Expect(false, "late-report task should allocate");
    }
    ok &= ExpectStatus(controller.ReportTaskState("late-report-task", late_allocation.allocation->lease.generation,
                                                  TaskState::kSucceeded, now + 40ms),
                       StatusCode::kFailedPrecondition, "state report at the lease deadline should be rejected");
    const auto late_task = controller.GetTask("late-report-task");
    ok &= Expect(late_task.has_value() && late_task->state == TaskState::kExpired,
                 "late state report should atomically expire its allocation");

    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("expiry-report-task", 40)), StatusCode::kOk,
                       "expiry-report task submission should succeed");
    const auto expiry_report_allocation = controller.Allocate("expiry-report-task", 10ms, now + 40ms);
    if (!expiry_report_allocation.allocation.has_value()) {
        return Expect(false, "expiry-report task should allocate");
    }
    ok &= ExpectStatus(controller.ReportTaskState("expiry-report-task",
                                                  expiry_report_allocation.allocation->lease.generation,
                                                  TaskState::kExpired, now + 49ms),
                       StatusCode::kRetryLater,
                       "Agent must not expire an allocation before the Controller deadline");
    ok &= ExpectStatus(controller.ReportTaskState("expiry-report-task",
                                                  expiry_report_allocation.allocation->lease.generation,
                                                  TaskState::kExpired, now + 50ms,
                                                  "local lease deadline reached"),
                       StatusCode::kOk,
                       "Agent expiry report should be acknowledged at the exact deadline");
    const auto expiry_report_task = controller.GetTask("expiry-report-task");
    ok &= Expect(expiry_report_task.has_value() && expiry_report_task->state == TaskState::kExpired &&
                     expiry_report_task->status_message == "local lease deadline reached",
                 "acknowledged expiry report should retain the Agent result");
    return ok;
}

bool TestHeartbeatHealthAndGeneration() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    ok &= ExpectStatus(controller.RegisterNode(MakeGpuNode(), kAgentInstance, 2, now), StatusCode::kOk,
                       "node registration should succeed");
    ok &= Expect(controller.MarkStaleNodes(now + 100ms, 100ms) == 1, "heartbeat timeout should mark node stale");

    const auto stale_node = controller.GetNode("node-a");
    ok &= Expect(stale_node.has_value() && stale_node->health == NodeHealth::kStale, "node health should expose stale state");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("waiting-task", 10)), StatusCode::kOk, "waiting task submission should succeed");
    ok &= ExpectStatus(controller.Allocate("waiting-task", 1s, now + 100ms).status, StatusCode::kResourceExhausted,
                       "stale node must not receive new work");

    ok &= ExpectStatus(controller.Heartbeat("node-a", kAgentInstance, 1, now + 101ms), StatusCode::kFailedPrecondition,
                       "heartbeat generation must not move backwards");
    ok &= ExpectStatus(controller.Heartbeat("node-a", kAgentInstance, 3, now + 101ms), StatusCode::kOk,
                       "new heartbeat generation should restore node health");
    ok &= ExpectStatus(controller.Allocate("waiting-task", 1s, now + 101ms).status, StatusCode::kOk,
                       "healthy node should receive pending work");
    return ok;
}

bool TestNodeTaskAdmissionCapability() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    NodeDescriptor node = MakeGpuNode();
    node.accepts_tasks = false;
    bool ok = true;
    ok &= ExpectStatus(controller.RegisterNode(node, kAgentInstance, 1, now),
                       StatusCode::kOk,
                       "status-only node registration should succeed");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("admission-task", 10)),
                       StatusCode::kOk,
                       "task should remain valid without an execution node");
    ok &= ExpectStatus(controller.Allocate("admission-task", 1s, now).status,
                       StatusCode::kResourceExhausted,
                       "Controller must not allocate to a status-only Agent");

    node.accepts_tasks = true;
    ok &= ExpectStatus(controller.RegisterNode(node, kAgentInstance, 2, now),
                       StatusCode::kOk,
                       "same Agent should enable task admission before allocation");
    ok &= ExpectStatus(controller.Allocate("admission-task", 1s, now).status,
                       StatusCode::kOk,
                       "Controller should allocate after task admission is enabled");
    ok &= ExpectStatus(
        controller.Heartbeat("node-a", kAgentInstance, 3, now + 1ms, false,
                             "task isolation cleanup is blocked"),
        StatusCode::kOk,
        "dynamic admission should change while an allocation is active");
    const auto draining = controller.GetNode("node-a");
    ok &= Expect(draining.has_value() &&
                     !draining->descriptor.accepts_tasks &&
                     draining->workload_health_error ==
                         "task isolation cleanup is blocked",
                 "dynamic workload health should be visible without inventory mutation");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("drained-task", 10)),
                       StatusCode::kOk,
                       "work should remain pending while a node is draining");
    ok &= ExpectStatus(controller.Allocate("drained-task", 1s, now + 1ms).status,
                       StatusCode::kResourceExhausted,
                       "a dynamically degraded node must reject new allocations");
    return ok;
}

bool TestAgentTakeoverAndInventoryReconciliation() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    NodeDescriptor inventory = MakeGpuNode();
    ok &= ExpectStatus(controller.RegisterNode(inventory, "agent-instance-old", 1, now), StatusCode::kOk,
                       "initial agent instance should register");
    ok &= ExpectStatus(controller.RegisterNode(inventory, "agent-instance-old", 1, now + 1ms), StatusCode::kOk,
                       "repeated registration from the same instance should be idempotent");

    inventory.endpoint = "127.0.0.1:50061";
    inventory.memory_bytes += 1'024;
    ok &= ExpectStatus(controller.RegisterNode(inventory, "agent-instance-old", 2, now + 2ms), StatusCode::kOk,
                       "the owning agent should reconcile idle inventory");
    const auto reconciled = controller.GetNode("node-a");
    ok &= Expect(reconciled.has_value() && reconciled->descriptor.endpoint == inventory.endpoint &&
                     reconciled->agent_instance_id == "agent-instance-old",
                 "reconciled inventory should retain its owning agent instance");

    ok &= ExpectStatus(controller.RegisterNode(inventory, "agent-instance-new", 1, now + 3ms),
                       StatusCode::kFailedPrecondition,
                       "a second process must not take over a healthy device node");

    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("takeover-task", 20)), StatusCode::kOk,
                       "takeover test task should be accepted");
    const auto allocation = controller.Allocate("takeover-task", 10ms, now + 3ms);
    if (!allocation.allocation.has_value()) {
        return Expect(false, "takeover test task should allocate");
    }
    ok &= Expect(controller.MarkStaleNodes(now + 20ms, 10ms) == 1,
                 "silent old agent should become stale");
    ok &= ExpectStatus(controller.RegisterNode(inventory, "agent-instance-new", 1, now + 20ms),
                       StatusCode::kFailedPrecondition,
                       "new agent must not replace inventory while an allocation is active");

    ok &= Expect(controller.ExpireLeases(now + 20ms) == 1,
                 "lease expiry should clear the stale node's active allocation");
    NodeDescriptor replacement = inventory;
    replacement.endpoint = "127.0.0.1:50062";
    replacement.cpu_core_count = 8;
    ok &= ExpectStatus(controller.RegisterNode(replacement, "agent-instance-new", 1, now + 21ms), StatusCode::kOk,
                       "new agent should take over a stale idle device node");
    ok &= ExpectStatus(controller.Heartbeat("node-a", "agent-instance-old", 3, now + 22ms),
                       StatusCode::kFailedPrecondition,
                       "heartbeats from the replaced process should be fenced");
    ok &= ExpectStatus(controller.Heartbeat("node-a", "agent-instance-new", 2, now + 22ms), StatusCode::kOk,
                       "heartbeats from the replacement process should succeed");

    const auto replaced = controller.GetNode("node-a");
    ok &= Expect(replaced.has_value() && replaced->descriptor.endpoint == replacement.endpoint &&
                     replaced->descriptor.cpu_core_count == 8 &&
                     replaced->agent_instance_id == "agent-instance-new" &&
                     replaced->heartbeat_generation == 2,
                 "replacement inventory and session should be visible atomically");
    return ok;
}

bool TestSixComputeKindsProfilesAndNetworkPooling() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    NodeDescriptor node;
    node.node_id = "heterogeneous-node";
    node.endpoint = "127.0.0.1:50052";
    node.accepts_tasks = true;
    node.cpu_core_count = 32;
    node.memory_bytes = 1'048'576;

    const std::vector<std::pair<ComputeKind, std::string>> tiered_kinds = {
        {ComputeKind::kCpu, "cpu"}, {ComputeKind::kGpu, "gpu"}, {ComputeKind::kNpu, "npu"}};
    const std::vector<std::pair<ComputeTier, std::string>> profile_tiers = {
        {ComputeTier::kLow, "low"}, {ComputeTier::kMedium, "medium"}, {ComputeTier::kHigh, "high"}};
    for (const auto &[kind, name] : tiered_kinds) {
        for (const auto &[tier, tier_name] : profile_tiers) {
            std::string profile = name;
            profile += '-';
            profile += tier_name;
            node.compute_resources.push_back(
                MakeComputeResource(profile, kind, profile, tier));
        }
    }
    node.compute_resources.push_back(MakeComputeResource("fpga-medium", ComputeKind::kFpga, "fpga-medium", ComputeTier::kMedium));
    node.compute_resources.push_back(MakeComputeResource("dpu-medium", ComputeKind::kDpu, "dpu-medium", ComputeTier::kMedium));
    node.compute_resources.push_back(MakeComputeResource("asic-medium", ComputeKind::kAsic, "asic-medium", ComputeTier::kMedium));

    NetworkChannelDescriptor ethernet;
    ethernet.channel_id = "eth0";
    ethernet.kind = NetworkKind::kEthernet;
    ethernet.fabric_id = "management";
    ethernet.bandwidth_mbps = 10'000;
    ethernet.latency_us = 100;
    node.network_channels.push_back(ethernet);

    NetworkChannelDescriptor infiniband;
    infiniband.channel_id = "ib0";
    infiniband.kind = NetworkKind::kInfiniBand;
    infiniband.fabric_id = "compute-fabric";
    infiniband.bandwidth_mbps = 100'000;
    infiniband.latency_us = 2;
    infiniband.labels.emplace("rdma", "true");
    node.network_channels.push_back(infiniband);

    NodeDescriptor gpu_edge = MakeGpuNode();
    gpu_edge.node_id = "gpu-edge-node";
    gpu_edge.endpoint = "127.0.0.1:50053";
    gpu_edge.network_channels.push_back(ethernet);
    ok &= ExpectStatus(controller.RegisterNode(gpu_edge, "gpu-edge-agent", 1, now), StatusCode::kOk,
                       "second simulated node should join the resource pool");
    ok &= ExpectStatus(controller.RegisterNode(node, "heterogeneous-agent", 1, now), StatusCode::kOk,
                       "heterogeneous simulated inventory should register");
    const auto inventory = controller.GetNode("heterogeneous-node");
    if (!inventory.has_value()) {
        return Expect(false, "heterogeneous inventory should be queryable");
    }

    std::map<ComputeKind, std::set<ComputeTier>> tiers_by_kind;
    for (const auto &resource : inventory->compute_resources) {
        tiers_by_kind[resource.descriptor.kind].insert(resource.descriptor.tier);
    }
    ok &= Expect(tiers_by_kind.size() == 6, "inventory should represent six built-in compute kinds");
    ok &= Expect(tiers_by_kind[ComputeKind::kCpu].size() == 3 && tiers_by_kind[ComputeKind::kGpu].size() == 3 &&
                     tiers_by_kind[ComputeKind::kNpu].size() == 3,
                 "CPU, GPU, and NPU should each expose low, medium, and high profiles");

    TaskSpec heterogeneous_task;
    heterogeneous_task.task_id = "six-kind-task";
    heterogeneous_task.process = ProcessSpec{{"/bin/true"}, {}, "/tmp"};
    heterogeneous_task.cpu_core_count = 2;
    heterogeneous_task.memory_bytes = 1'024;
    const std::vector<ComputeKind> all_kinds = {ComputeKind::kCpu, ComputeKind::kGpu, ComputeKind::kNpu,
                                                ComputeKind::kFpga, ComputeKind::kDpu, ComputeKind::kAsic};
    for (const ComputeKind kind : all_kinds) {
        ComputeRequirement requirement = MakeComputeRequirement(kind, 10);
        requirement.memory_bytes = 512;
        requirement.compute_units = 5;
        requirement.required_labels.emplace("backend", "simulated");
        if (kind == ComputeKind::kCpu || kind == ComputeKind::kGpu || kind == ComputeKind::kNpu) {
            requirement.minimum_tier = ComputeTier::kHigh;
        }
        heterogeneous_task.compute_resources.push_back(std::move(requirement));
    }
    NetworkRequirement network;
    network.kind = NetworkKind::kInfiniBand;
    network.fabric_id = "compute-fabric";
    network.required_labels.emplace("rdma", "true");
    network.bandwidth_mbps = 60'000;
    network.max_latency_us = 5;
    heterogeneous_task.network = network;

    ok &= ExpectStatus(controller.SubmitTask(heterogeneous_task), StatusCode::kOk,
                       "six-kind task should pass validation");
    const auto allocation = controller.Allocate("six-kind-task", 30s, now);
    ok &= ExpectStatus(allocation.status, StatusCode::kOk,
                       "compute and network resources should be allocated atomically");
    if (!allocation.allocation.has_value()) {
        return Expect(false, "six-kind task should include allocation data");
    }
    ok &= Expect(allocation.allocation->node_id == "heterogeneous-node",
                 "scheduler should skip pooled nodes that cannot satisfy the complete request");
    std::set<ComputeKind> allocated_kinds;
    for (const auto &resource : allocation.allocation->compute_resources) {
        allocated_kinds.insert(resource.kind);
        if (resource.kind == ComputeKind::kCpu || resource.kind == ComputeKind::kGpu || resource.kind == ComputeKind::kNpu) {
            ok &= Expect(resource.tier == ComputeTier::kHigh, "minimum high tier should exclude lower profiles");
        }
    }
    ok &= Expect(allocated_kinds.size() == 6, "allocation should contain all six compute kinds");
    ok &= Expect(allocation.allocation->network.has_value() && allocation.allocation->network->channel_id == "ib0" &&
                     allocation.allocation->network->bandwidth_mbps == 60'000,
                 "allocation should contain the selected heterogeneous network channel");
    const auto active_task = controller.GetTask("six-kind-task");
    ok &= Expect(active_task.has_value() &&
                     active_task->allocation.has_value() &&
                     !active_task->last_allocation.has_value(),
                 "active tasks should not duplicate their allocation as history");

    for (const auto &[kind, name] : tiered_kinds) {
        for (const auto &[tier, tier_name] : profile_tiers) {
            TaskSpec profile_task;
            std::string profile = name;
            profile += '-';
            profile += tier_name;
            profile_task.task_id = profile;
            profile_task.task_id += "-profile-task";
            profile_task.process = ProcessSpec{{"/bin/true"}, {}, "/tmp"};
            profile_task.cpu_core_count = 1;
            profile_task.memory_bytes = 1'024;
            ComputeRequirement requirement = MakeComputeRequirement(kind, 1);
            requirement.profile = std::move(profile);
            requirement.memory_bytes = 128;
            requirement.compute_units = 1;
            profile_task.compute_resources.push_back(requirement);
            ok &= ExpectStatus(controller.SubmitTask(profile_task), StatusCode::kOk,
                               "profile-specific task should pass validation");
            const auto profile_allocation = controller.Allocate(profile_task.task_id, 30s, now);
            ok &= ExpectStatus(profile_allocation.status, StatusCode::kOk,
                               "each low, medium, and high profile should be schedulable");
            if (!profile_allocation.allocation.has_value() || profile_allocation.allocation->compute_resources.size() != 1) {
                return Expect(false, "profile-specific task should return one compute allocation");
            }
            ok &= Expect(profile_allocation.allocation->compute_resources[0].profile == requirement.profile &&
                             profile_allocation.allocation->compute_resources[0].tier == tier,
                         "profile-specific allocation should match the requested profile and tier");
        }
    }

    TaskSpec competing_network_task;
    competing_network_task.task_id = "competing-network-task";
    competing_network_task.process = ProcessSpec{{"/bin/true"}, {}, "/tmp"};
    competing_network_task.cpu_core_count = 1;
    competing_network_task.memory_bytes = 1'024;
    network.bandwidth_mbps = 50'000;
    competing_network_task.network = network;
    ok &= ExpectStatus(controller.SubmitTask(competing_network_task), StatusCode::kOk,
                       "network reservation with a host runtime should be accepted");
    ok &= ExpectStatus(controller.Allocate("competing-network-task", 30s, now).status, StatusCode::kResourceExhausted,
                       "network bandwidth must not be overcommitted");

    ok &= ExpectStatus(controller.ReportTaskState("six-kind-task", allocation.allocation->lease.generation,
                                                  TaskState::kSucceeded, now),
                       StatusCode::kOk, "terminal task should release compute and network capacity");
    const auto terminal_task = controller.GetTask("six-kind-task");
    ok &= Expect(terminal_task.has_value() &&
                     !terminal_task->allocation.has_value() &&
                     terminal_task->last_allocation.has_value() &&
                     terminal_task->last_allocation->node_id ==
                         "heterogeneous-node" &&
                     terminal_task->last_allocation->compute_resources.size() == 6 &&
                     terminal_task->last_allocation->network.has_value(),
                 "terminal task should retain its released placement for observation");
    const auto competing = controller.Allocate("competing-network-task", 30s, now);
    ok &= ExpectStatus(competing.status, StatusCode::kOk, "released network bandwidth should be reusable");
    return ok;
}

bool TestValidationAndTaskTransitions() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    NodeDescriptor duplicate_resources = MakeGpuNode();
    duplicate_resources.compute_resources.push_back(duplicate_resources.compute_resources.front());
    ok &= ExpectStatus(controller.RegisterNode(duplicate_resources, kAgentInstance, 1, now), StatusCode::kInvalidArgument,
                       "duplicate compute resource IDs should be rejected");
    ok &= ExpectStatus(controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now), StatusCode::kOk,
                       "valid node should register");

    TaskSpec invalid_process = MakeGpuTask("invalid-process", 10);
    invalid_process.process.argv.front() = "bin/true";
    ok &= ExpectStatus(controller.SubmitTask(invalid_process),
                       StatusCode::kInvalidArgument,
                       "task executable path should be absolute");

    TaskSpec invalid_custom_kind;
    invalid_custom_kind.task_id = "invalid-task";
    invalid_custom_kind.process = ProcessSpec{{"/bin/true"}, {}, "/tmp"};
    invalid_custom_kind.cpu_core_count = 1;
    invalid_custom_kind.memory_bytes = 1'024;
    invalid_custom_kind.compute_resources.push_back(MakeComputeRequirement(ComputeKind::kCustom, 10));
    ok &= ExpectStatus(controller.SubmitTask(invalid_custom_kind), StatusCode::kInvalidArgument,
                       "custom compute kind should require a stable name");

    TaskSpec missing_host_memory = MakeGpuTask("missing-host-memory", 10);
    missing_host_memory.memory_bytes = 0;
    ok &= ExpectStatus(controller.SubmitTask(missing_host_memory),
                       StatusCode::kInvalidArgument,
                       "executable task should require positive host memory");

    TaskSpec pending;
    pending.task_id = "pending-task";
    pending.process = ProcessSpec{{"/bin/true"}, {}, "/tmp"};
    pending.cpu_core_count = 1;
    pending.memory_bytes = 1'024;
    ok &= ExpectStatus(controller.SubmitTask(pending), StatusCode::kOk, "CPU task should be accepted");
    ok &= ExpectStatus(controller.CancelTask({"pending-task", "client canceled"}), StatusCode::kOk, "pending task should be cancelable");
    ok &= ExpectStatus(controller.CancelTask({"pending-task", "client canceled again"}), StatusCode::kOk,
                       "repeated cancellation should be idempotent");
    ok &= ExpectStatus(controller.Allocate("pending-task", 1s, now).status, StatusCode::kFailedPrecondition,
                       "canceled task must not be allocated");
    ok &= ExpectStatus(controller.ReportTaskState("pending-task", 1, TaskState::kRunning, now), StatusCode::kFailedPrecondition,
                       "task report must carry a matching allocation generation");
    return ok;
}

bool TestBoundedIdentifiersAndDiagnostics() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    NodeDescriptor oversized_node = MakeGpuNode();
    oversized_node.node_id = std::string(
        drex::control_limits::kMaximumStableIdentifierBytes + 1, 'n');
    ok &= ExpectStatus(
        controller.RegisterNode(oversized_node, kAgentInstance, 1, now),
        StatusCode::kInvalidArgument,
        "oversized node identifiers should be rejected");

    NodeDescriptor oversized_resource = MakeGpuNode();
    oversized_resource.compute_resources.front().resource_id =
        std::string(
            drex::control_limits::kMaximumStableIdentifierBytes + 1, 'r');
    ok &= ExpectStatus(
        controller.RegisterNode(oversized_resource, kAgentInstance, 1, now),
        StatusCode::kInvalidArgument,
        "oversized resource identifiers should be rejected");

    ok &= ExpectStatus(
        controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now,
                                std::string(
                                    drex::control_limits::kMaximumDiagnosticBytes +
                                        1,
                                    'd')),
        StatusCode::kInvalidArgument,
        "oversized registration diagnostics should be rejected");
    ok &= ExpectStatus(
        controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now),
        StatusCode::kOk, "bounded node metadata should register");
    ok &= ExpectStatus(
        controller.Heartbeat("node-a", kAgentInstance, 2, now, false,
                             std::string(
                                 drex::control_limits::kMaximumDiagnosticBytes +
                                     1,
                                 'd')),
        StatusCode::kInvalidArgument,
        "oversized heartbeat diagnostics should be rejected");

    TaskSpec oversized_task = MakeGpuTask(
        std::string(drex::control_limits::kMaximumStableIdentifierBytes + 1,
                    't'),
        10);
    ok &= ExpectStatus(controller.SubmitTask(oversized_task),
                       StatusCode::kInvalidArgument,
                       "oversized task identifiers should be rejected");

    TaskSpec task = MakeGpuTask("bounded-task", 10);
    ok &= ExpectStatus(controller.SubmitTask(task), StatusCode::kOk,
                       "bounded task metadata should submit");
    const auto allocation = controller.Allocate(task.task_id, 30s, now);
    if (!allocation.allocation.has_value()) {
        return Expect(false, "bounded task should allocate");
    }
    const std::string oversized_diagnostic(
        drex::control_limits::kMaximumDiagnosticBytes + 1, 'd');
    ok &= ExpectStatus(
        controller.ReportTaskState(
            task.task_id, allocation.allocation->lease.generation,
            TaskState::kRunning, now, oversized_diagnostic),
        StatusCode::kInvalidArgument,
        "oversized task-state diagnostics should be rejected");
    ok &= ExpectStatus(
        controller.CancelTask({task.task_id, oversized_diagnostic}),
        StatusCode::kInvalidArgument,
        "oversized cancellation diagnostics should be rejected");
    const auto snapshot = controller.GetTask(task.task_id);
    ok &= Expect(snapshot.has_value() &&
                     snapshot->state == TaskState::kAllocated &&
                     snapshot->status_message.empty(),
                 "rejected diagnostics must not mutate task state");
    return ok;
}

bool TestBoundedResourceMetadata() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    bool ok = true;

    NodeDescriptor too_many_resources = MakeGpuNode();
    too_many_resources.compute_resources.resize(
        drex::control_limits::kMaximumComputeResourcesPerNode + 1);
    ok &= ExpectStatus(
        controller.RegisterNode(too_many_resources, kAgentInstance, 1, now),
        StatusCode::kInvalidArgument,
        "node compute resource counts should be bounded");

    NodeDescriptor too_many_implicit_cpus = MakeGpuNode();
    too_many_implicit_cpus.cpu_core_count =
        drex::control_limits::kMaximumCpuCoreIds + 1;
    ok &= ExpectStatus(
        controller.RegisterNode(too_many_implicit_cpus, kAgentInstance, 1,
                                now),
        StatusCode::kInvalidArgument,
        "implicit node CPU counts should be bounded");

    NodeDescriptor oversized_node_label = MakeGpuNode();
    oversized_node_label.compute_resources.front().labels["backend"] =
        std::string(drex::control_limits::kMaximumLabelValueBytes + 1, 'v');
    ok &= ExpectStatus(
        controller.RegisterNode(oversized_node_label, kAgentInstance, 1, now),
        StatusCode::kInvalidArgument,
        "node label values should be bounded");

    NodeDescriptor oversized_inventory = MakeGpuNode();
    oversized_inventory.compute_resources.clear();
    for (std::size_t index = 0; index < 600; ++index) {
        auto resource = MakeComputeResource(
            "gpu-" + std::to_string(index), ComputeKind::kGpu, "gpu-medium",
            ComputeTier::kMedium);
        resource.vendor.assign(drex::control_limits::kMaximumVendorBytes, 'v');
        resource.model.assign(drex::control_limits::kMaximumModelBytes, 'm');
        resource.labels["description"].assign(
            drex::control_limits::kMaximumLabelValueBytes, 'd');
        oversized_inventory.compute_resources.push_back(std::move(resource));
    }
    ok &= ExpectStatus(
        controller.RegisterNode(oversized_inventory, kAgentInstance, 1, now),
        StatusCode::kInvalidArgument,
        "node metadata should have an aggregate byte budget");

    TaskSpec too_many_requirements = MakeGpuTask("too-many-requirements", 10);
    too_many_requirements.compute_resources.resize(
        drex::control_limits::kMaximumComputeRequirementsPerTask + 1);
    ok &= ExpectStatus(controller.SubmitTask(too_many_requirements),
                       StatusCode::kInvalidArgument,
                       "task compute requirement counts should be bounded");

    TaskSpec too_many_cpus = MakeGpuTask("too-many-cpus", 10);
    too_many_cpus.cpu_core_count =
        drex::control_limits::kMaximumCpuCoreIds + 1;
    ok &= ExpectStatus(controller.SubmitTask(too_many_cpus),
                       StatusCode::kInvalidArgument,
                       "task CPU counts should be bounded");

    TaskSpec oversized_task_label = MakeGpuTask("oversized-task-label", 10);
    oversized_task_label.compute_resources.front()
        .required_labels["backend"] = std::string(
        drex::control_limits::kMaximumLabelValueBytes + 1, 'v');
    ok &= ExpectStatus(controller.SubmitTask(oversized_task_label),
                       StatusCode::kInvalidArgument,
                       "task label values should be bounded");

    TaskSpec oversized_task_metadata = MakeGpuTask("large-task-metadata", 10);
    oversized_task_metadata.compute_resources.clear();
    for (std::size_t resource_index = 0;
         resource_index <
         drex::control_limits::kMaximumComputeRequirementsPerTask;
         ++resource_index) {
        ComputeRequirement requirement =
            MakeComputeRequirement(ComputeKind::kGpu, 10);
        for (std::size_t label_index = 0; label_index < 4; ++label_index) {
            requirement.required_labels.emplace(
                "label-" + std::to_string(resource_index) + "-" +
                    std::to_string(label_index),
                std::string(drex::control_limits::kMaximumLabelValueBytes,
                            'v'));
        }
        oversized_task_metadata.compute_resources.push_back(
            std::move(requirement));
    }
    ok &= ExpectStatus(controller.SubmitTask(oversized_task_metadata),
                       StatusCode::kInvalidArgument,
                       "task metadata should have an aggregate byte budget");
    ok &= Expect(controller.ListNodesPage({}, 1).nodes.empty() &&
                     controller.ListTasksPage({}, 1).tasks.empty(),
                 "rejected metadata must not enter Controller state");
    return ok;
}

bool TestLargeImplicitCpuInventoryAllocatesNarrowly() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    NodeDescriptor node = MakeGpuNode();
    node.cpu_core_count = drex::control_limits::kMaximumCpuCoreIds;
    bool ok = ExpectStatus(
        controller.RegisterNode(node, kAgentInstance, 1, now), StatusCode::kOk,
        "maximum bounded implicit CPU inventory should register");

    TaskSpec task = MakeGpuTask("narrow-cpu-allocation", 10);
    task.cpu_core_count = 1;
    ok &= ExpectStatus(controller.SubmitTask(task), StatusCode::kOk,
                       "small task should submit against a large CPU inventory");
    const auto allocation = controller.Allocate(task.task_id, 30s, now);
    ok &= ExpectStatus(allocation.status, StatusCode::kOk,
                       "small task should allocate without materializing all CPUs");
    ok &= Expect(allocation.allocation.has_value() &&
                     allocation.allocation->cpu_core_ids ==
                         std::vector<std::uint32_t>{0},
                 "allocation should contain only the requested implicit CPU ID");
    return ok;
}

bool TestExplicitCpuCoreIds() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    NodeDescriptor node = MakeGpuNode();
    node.cpu_core_ids = {2, 3, 8, 10};
    bool ok = ExpectStatus(
        controller.RegisterNode(node, kAgentInstance, 1, now), StatusCode::kOk,
        "node with non-contiguous CPU IDs should register");

    TaskSpec task = MakeGpuTask("explicit-cpu-task", 10);
    const Status submitted = controller.SubmitTask(task);
    const auto allocated = controller.Allocate(task.task_id, 30s, now);
    ok &= ExpectStatus(submitted, StatusCode::kOk,
                       "task using explicit CPU inventory should submit");
    ok &= ExpectStatus(allocated.status, StatusCode::kOk,
                       "task using explicit CPU inventory should allocate");
    ok &= Expect(allocated.allocation.has_value() &&
                     allocated.allocation->cpu_core_ids ==
                         std::vector<std::uint32_t>({2, 3}),
                 "allocation should use physical CPU IDs rather than dense ordinals");

    ResourceController invalid_controller;
    node.cpu_core_ids = {2, 3};
    ok &= ExpectStatus(
        invalid_controller.RegisterNode(node, kAgentInstance, 1, now),
        StatusCode::kInvalidArgument,
        "explicit CPU IDs must match the advertised CPU count");
    return ok;
}

bool TestTerminalTaskRetentionBound() {
    ResourceController controller(1);
    const auto now = MonotonicClock::time_point{};
    bool ok = ExpectStatus(
        controller.RegisterNode(MakeGpuNode(), kAgentInstance, 1, now),
        StatusCode::kOk, "retention test node should register");

    for (std::uint64_t index = 1; index <= 2; ++index) {
        const std::string task_id = "retained-task-" + std::to_string(index);
        ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask(task_id, 10)),
                           StatusCode::kOk,
                           "retention test task should submit");
        const auto allocation = controller.Allocate(task_id, 30s, now);
        ok &= ExpectStatus(allocation.status, StatusCode::kOk,
                           "retention test task should allocate");
        if (!allocation.allocation.has_value()) {
            return false;
        }
        ok &= ExpectStatus(
            controller.ReportTaskState(
                task_id, allocation.allocation->lease.generation,
                TaskState::kSucceeded, now),
            StatusCode::kOk, "retention test task should finish");
    }

    controller.PruneTerminalTasks({"retained-task-1"});
    ok &= Expect(controller.GetTask("retained-task-1").has_value() &&
                     !controller.GetTask("retained-task-2").has_value(),
                 "an unacknowledged command must protect its terminal task tombstone");

    const std::string final_task_id = "retained-task-3";
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask(final_task_id, 10)),
                       StatusCode::kOk, "final retention task should submit");
    const auto final_allocation = controller.Allocate(final_task_id, 30s, now);
    if (!final_allocation.allocation.has_value()) {
        return false;
    }
    ok &= ExpectStatus(
        controller.ReportTaskState(
            final_task_id, final_allocation.allocation->lease.generation,
            TaskState::kSucceeded, now),
        StatusCode::kOk, "final retention task should finish");
    controller.PruneTerminalTasks();
    ok &= Expect(!controller.GetTask("retained-task-1").has_value() &&
                     controller.GetTask(final_task_id).has_value(),
                 "unprotected terminal history should evict its oldest tombstone");
    return ok;
}

bool TestFirstSubmissionOwnsLeaseDuration() {
    ResourceController controller;
    TaskSpec task = MakeGpuTask("lease-owner-task", 10);
    bool ok = ExpectStatus(controller.SubmitTask(task, 10s), StatusCode::kOk,
                           "first lease-bearing submission should succeed");
    ok &= ExpectStatus(controller.SubmitTask(task, 90s),
                       StatusCode::kAlreadyExists,
                       "duplicate submission should preserve the original task");
    const auto snapshot = controller.GetTask(task.task_id);
    ok &= Expect(snapshot.has_value() && snapshot->lease_duration == 10s,
                 "the first accepted submission must own the scheduling lease duration");
    return ok;
}

bool TestStableInventorySnapshots() {
    ResourceController controller;
    const auto now = MonotonicClock::time_point{};
    NodeDescriptor node_b = MakeGpuNode();
    node_b.node_id = "node-b";
    node_b.endpoint = "127.0.0.1:50052";
    node_b.compute_resources.front().resource_id = "gpu-b";
    NodeDescriptor node_a = MakeGpuNode();

    bool ok = ExpectStatus(
        controller.RegisterNode(node_b, "agent-b", 1, now), StatusCode::kOk,
        "second inventory node should register");
    ok &= ExpectStatus(
        controller.RegisterNode(node_a, "agent-a", 1, now), StatusCode::kOk,
        "first inventory node should register");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("task-b", 10)),
                       StatusCode::kOk,
                       "second inventory task should submit");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("task-a", 10)),
                       StatusCode::kOk,
                       "first inventory task should submit");

    const auto nodes = controller.ListNodesPage({}, 64).nodes;
    const auto tasks = controller.ListTasksPage({}, 64).tasks;
    const auto first_node_page = controller.ListNodesPage({}, 1);
    const auto second_node_page = controller.ListNodesPage("node-a", 1);
    const auto first_task_page = controller.ListTasksPage({}, 1);
    const auto second_task_page = controller.ListTasksPage("task-a", 1);
    ok &= Expect(nodes.size() == 2 &&
                     nodes[0].descriptor.node_id == "node-a" &&
                     nodes[0].agent_instance_id == "agent-a" &&
                     nodes[1].descriptor.node_id == "node-b",
                 "node inventory snapshots should be ordered by stable ID");
    ok &= Expect(tasks.size() == 2 && tasks[0].spec.task_id == "task-a" &&
                     tasks[1].spec.task_id == "task-b",
                 "task inventory snapshots should be ordered by stable ID");
    ok &= Expect(
        first_node_page.nodes.size() == 1 &&
            first_node_page.nodes.front().descriptor.node_id == "node-a" &&
            first_node_page.next_node_id == std::optional<std::string>("node-a") &&
            second_node_page.nodes.size() == 1 &&
            second_node_page.nodes.front().descriptor.node_id == "node-b" &&
            !second_node_page.next_node_id.has_value(),
        "node inventory pages should advance by stable node ID");
    ok &= Expect(
        first_task_page.tasks.size() == 1 &&
            first_task_page.tasks.front().spec.task_id == "task-a" &&
            first_task_page.next_task_id == std::optional<std::string>("task-a") &&
            second_task_page.tasks.size() == 1 &&
            second_task_page.tasks.front().spec.task_id == "task-b" &&
            !second_task_page.next_task_id.has_value(),
        "task inventory pages should advance by stable task ID");
    return ok;
}

class LastFitPlacementPolicy final : public PlacementPolicy {
  public:
    [[nodiscard]] PlacementDecision Consider(
        const TaskSpec &, const PlacementCandidate &candidate,
        const PlacementCandidate *) const override {
        saw_complete_candidate_ =
            saw_complete_candidate_ ||
            (!candidate.node.descriptor.node_id.empty() &&
             !candidate.node.compute_resources.empty() &&
             !candidate.proposed_allocation.compute_resources.empty());
        ++candidate_count_;
        return PlacementDecision::kSelectCandidate;
    }

    [[nodiscard]] bool saw_complete_candidate() const {
        return saw_complete_candidate_;
    }

    [[nodiscard]] std::size_t candidate_count() const {
        return candidate_count_;
    }

  private:
    mutable bool saw_complete_candidate_{false};
    mutable std::size_t candidate_count_{0};
};

bool TestReplaceablePlacementPolicy() {
    const auto policy = std::make_shared<LastFitPlacementPolicy>();
    ResourceController controller(4'096, policy);
    const auto now = MonotonicClock::time_point{};
    NodeDescriptor first = MakeGpuNode();
    NodeDescriptor second = MakeGpuNode();
    second.node_id = "node-b";
    second.endpoint = "127.0.0.1:50052";
    second.compute_resources.front().resource_id = "gpu-1";

    bool ok = ExpectStatus(
        controller.RegisterNode(first, "agent-a", 1, now), StatusCode::kOk,
        "first placement-policy node should register");
    ok &= ExpectStatus(
        controller.RegisterNode(second, "agent-b", 1, now), StatusCode::kOk,
        "second placement-policy node should register");
    ok &= ExpectStatus(controller.SubmitTask(MakeGpuTask("policy-task", 10)),
                       StatusCode::kOk,
                       "placement-policy task should submit");
    const auto allocation = controller.Allocate("policy-task", 30s, now);
    ok &= ExpectStatus(allocation.status, StatusCode::kOk,
                       "placement-policy task should allocate");
    ok &= Expect(allocation.allocation.has_value() &&
                     allocation.allocation->node_id == "node-b",
                 "ResourceController should honor its replaceable placement policy");
    ok &= Expect(
        policy->saw_complete_candidate() && policy->candidate_count() == 2,
        "placement policy should consider complete candidates one at a time");
    return ok;
}

} // namespace

int main() {
    if (!TestCpuUtilizationPlacementAndAccounting()) {
        return 1;
    }
    const bool ok = TestIndependentDeviceAdmission() && TestAllocationAccountingAndIdempotentRelease() &&
                    TestRuntimeComputeShareAccounting() &&
                    TestRuntimeComputeShareAcknowledgementAtLeaseDeadline() &&
                    TestRuntimeComputeShareRequiresUnambiguousResource() &&
                    TestLeaseRenewalAndExpiry() &&
                    TestHeartbeatHealthAndGeneration() && TestNodeTaskAdmissionCapability() &&
                    TestAgentTakeoverAndInventoryReconciliation() &&
                    TestSixComputeKindsProfilesAndNetworkPooling() &&
                    TestValidationAndTaskTransitions() &&
                    TestBoundedIdentifiersAndDiagnostics() &&
                    TestBoundedResourceMetadata() &&
                    TestLargeImplicitCpuInventoryAllocatesNarrowly() &&
                    TestExplicitCpuCoreIds() &&
                    TestTerminalTaskRetentionBound() &&
                    TestFirstSubmissionOwnsLeaseDuration() &&
                    TestStableInventorySnapshots() &&
                    TestReplaceablePlacementPolicy();
    if (ok) {
        std::cout << "resource_controller_test: PASS\n";
        return 0;
    }
    return 1;
}
