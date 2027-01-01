#include "controller/resource_controller.h"
#include "controller/placement_policy.h"

#include "common/control_limits.h"
#include "compute/shape.h"

#include <algorithm>
#include <chrono>
#include <exception>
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
using drex::controller::ComputeProgress;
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

bool TestPhysicalGpuOwnership() {
    const auto now = MonotonicClock::now();
    ResourceController pool;
    auto owner = MakeGpuNode();
    owner.compute_resources.front().resource_id = "gpu:GPU-abcd";
    owner.compute_resources.front().labels["uuid"] = "GPU-abcd";
    auto other = MakeGpuNode();
    other.node_id = "second-host";
    other.compute_sessions_only = true;
    bool ok = ExpectStatus(pool.RegisterNode(other, "other", 1, now), StatusCode::kInvalidArgument,
                           "GPU compute slots must advertise physical identity");
    other.compute_resources.front().labels["uuid"] = "GPU-ABCD";
    auto duplicate = other;
    duplicate.compute_resources.push_back(owner.compute_resources.front());
    ok &= ExpectStatus(pool.RegisterNode(duplicate, "other", 1, now), StatusCode::kInvalidArgument,
                       "two local names cannot claim the same GPU");
    ok &= Expect(pool.RegisterNode(owner, kAgentInstance, 1, now).ok() &&
                     pool.RegisterNode(owner, kAgentInstance, 1, now).ok(),
                 "same Agent registration must remain idempotent");
    ok &= ExpectStatus(pool.RegisterNode(other, "other", 1, now), StatusCode::kFailedPrecondition,
                       "a compute Agent cannot double count a process GPU");
    ok &= Expect(!pool.GetNode(other.node_id), "failed admission must not leave a node behind");
    ok &= Expect(pool.SubmitTask(MakeGpuTask("live", 100)).ok() &&
                     pool.Allocate("live", 30s, now).status.ok(),
                 "owner should remain usable");
    ok &= Expect(pool.MarkStaleNodes(now + 10s, 10s) == 1, "owner went offline");
    ok &= ExpectStatus(pool.RegisterNode(other, "other", 1, now + 10s), StatusCode::kFailedPrecondition,
                       "a stale owner retains GPU ownership through lease expiry");
    ok &= Expect(pool.ExpireLeases(now + 30s) == 1 &&
                     pool.RegisterNode(other, "other", 1, now + 30s).ok(),
                 "the new Agent can take over once the old lease expires");
    ok &= Expect(!pool.Heartbeat(owner.node_id, kAgentInstance, 2, now + 31s).ok() &&
                     !pool.RegisterNode(owner, kAgentInstance, 2, now + 31s).ok(),
                 "a stale heartbeat or registration cannot undo takeover");
    owner.compute_resources.front().resource_id = "gpu:GPU-another";
    owner.compute_resources.front().labels["uuid"] = "GPU-another";
    ok &= Expect(pool.RegisterNode(owner, kAgentInstance, 2, now + 31s).ok(),
                 "identical GPU models with distinct UUIDs must be admitted");
    return ok;
}

bool StatusContains(const std::optional<drex::controller::TaskSnapshot> &task, const std::string &reason) {
    return task && task->status_message.find(reason) != std::string::npos;
}

bool TestActiveQueueLimit() {
    ResourceController pool;
    const drex::controller::TimePoint now{};
    auto task = MakeGpuTask("active", 100);
    task.compute_queue_seconds = 12;
    bool ok = Expect(!pool.SubmitTask(task, 30s, now).ok(), "ordinary jobs cannot change the compute queue limit");
    task.process = {};
    task.process.compute_session_digest.assign(32, 'q');
    task.compute_queue_seconds = 301;
    ok &= Expect(!pool.SubmitTask(task, 30s, now).ok(), "reject waits over 300 seconds");
    task.compute_queue_seconds = 12;
    ok &= Expect(pool.SubmitTask(task, 30s, now).ok() &&
                     !pool.Allocate("active", 30s, now).status.ok(),
                 "start an extended wait");
    task.task_id = "orphan";
    task.compute_queue_seconds = 300;
    ok &= Expect(pool.SubmitTask(task, 30s, now).ok() &&
                     !pool.Allocate("orphan", 30s, now).status.ok(),
                 "queue an inactive client");
    task.task_id = "brief";
    task.compute_queue_seconds = 1;
    ok &= Expect(pool.SubmitTask(task, 30s, now).ok() &&
                     !pool.Allocate("brief", 30s, now + 999ms).status.ok() &&
                     pool.ExpireLeases(now + 1s) == 1,
                 "the shorter absolute deadline wins");
    ok &= Expect(!pool.Allocate("active", 30s, now + 4s).status.ok() &&
                     pool.GetTask("orphan").has_value() && pool.ExpireLeases(now + 5s) == 1 &&
                     StatusContains(pool.GetTask("orphan"), "timed out"),
                 "observation must not extend an idle request");
    ok &= Expect(!pool.Allocate("active", 30s, now + 8s).status.ok() &&
                     !pool.Allocate("active", 30s, now + 11s).status.ok() &&
                     pool.ExpireLeases(now + 11999ms) == 0 &&
                     pool.ExpireLeases(now + 12s) == 1 &&
                     StatusContains(pool.GetTask("active"), "timed out"),
                 "client retries cannot extend the original queue limit");
    return ok;
}

bool TestComputeQueueDeadline() {
    ResourceController pool;
    const drex::controller::TimePoint now{};
    auto task = MakeGpuTask("abandoned", 100);
    task.process = {};
    task.process.compute_session_digest.assign(32, 'q');
    bool ok = Expect(pool.SubmitTask(task, 60s, now).ok(), "queue a compute request");
    ok &= Expect(!pool.Allocate(task.task_id, 60s, now).status.ok() &&
                     StatusContains(pool.GetTask(task.task_id), "no ready Agent"),
                 "explain a missing Agent during the acquisition wait");
    ok &= Expect(pool.SubmitTask(MakeGpuTask("ordinary", 100), 60s, now).ok(), "queue a process");
    const auto active = pool.ListTasksPage({}, 1, true);
    ok &= Expect(active.tasks.size() == 1 && active.tasks.front().spec.task_id == "abandoned" &&
                     !active.next_task_id,
                 "an ordinary pending process does not count toward compute pagination");
    ok &= Expect(pool.ExpireLeases(now + 4999ms) == 0, "queue deadline is not early");
    auto node = MakeGpuNode();
    node.compute_sessions_only = true;
    node.compute_resources.front().resource_id = "gpu:GPU-test";
    ok &= Expect(pool.RegisterNode(node, kAgentInstance, 1, now + 5s).ok() &&
                     !pool.Allocate(task.task_id, 60s, now + 5s).status.ok(),
                 "placement at deadline must fail even before the next sweep");
    const auto abandoned = pool.GetTask(task.task_id);
    ok &= Expect(abandoned && abandoned->state == TaskState::kExpired && !abandoned->allocation &&
                     abandoned->status_message.find("no ready Agent") != std::string::npos,
                 "a dead queued client never receives capacity");
    task.task_id = "late";
    task.compute_resources.front().minimum_tier = ComputeTier::kHigh;
    ok &= Expect(pool.SubmitTask(task, 60s, now + 6s).ok() &&
                     !pool.Allocate(task.task_id, 60s, now + 6s).status.ok() &&
                     pool.ExpireLeases(now + 12s) == 1 &&
                     StatusContains(pool.GetTask(task.task_id), "minimum tier"),
                 "maintenance also reaps pending sessions");
    task.compute_resources.front().minimum_tier.reset();
    auto batch = task;
    batch.task_id = "query-batch";
    batch.compute_resources.front().required_labels["drex.compute.query-batch"] = "columns-f32-v1";
    ok &= Expect(pool.SubmitTask(batch, 60s, now + 12s).ok() &&
                     !pool.Allocate(batch.task_id, 60s, now + 12s).status.ok() &&
                     StatusContains(pool.GetTask(batch.task_id), "drex.compute.query-batch") &&
                     pool.CancelTask({batch.task_id, "done"}).ok(),
                 "explain why a legacy Agent cannot accept a search batch");
    const auto ordinary = pool.GetTask("ordinary");
    ok &= Expect(ordinary && ordinary->state == TaskState::kPending, "ordinary queued work must be retained");
    task.task_id = "fresh";
    ok &= Expect(pool.ListTasksPage({}, 64, true).tasks.empty(), "skip expired, canceled and ordinary tasks");
    ok &= Expect(pool.SubmitTask(task, 60s, now + 12s).ok() &&
                     pool.Allocate(task.task_id, 60s, now + 13s).status.ok() &&
                     pool.ExpireLeases(now + 18s) == 0,
                 "allocated sessions have a separate deadline");
    const auto assigned = pool.ListTasksPage({}, 1, true);
    ok &= Expect(assigned.tasks.size() == 1 && assigned.tasks.front().state == TaskState::kAllocated &&
                     !assigned.next_task_id && pool.CancelTask({"fresh", "stop"}).ok(),
                 "filter before taking a page even when history comes first");
    const auto releasing = pool.ListTasksPage({}, 1, true);
    ok &= Expect(releasing.tasks.size() == 1 && releasing.tasks.front().state == TaskState::kCanceling,
                 "a canceling allocation remains active pending release");
    return ok;
}

bool TestComputeSessionPlacement() {
    ResourceController pool;
    const auto now = MonotonicClock::now();
    auto session = MakeGpuTask("session", 100);
    session.process.compute_session_digest.assign(32, 'd');
    bool ok = Expect(!pool.SubmitTask(session).ok(), "sessions must not include commands");
    session.process.argv.clear();
    session.process.working_directory.clear();
    auto bad = session;
    bad.process.compute_session_digest.pop_back();
    ok &= Expect(!pool.SubmitTask(bad).ok(), "malformed digest must fail");
    bad = session;
    bad.compute_resources.front().utilization_percent = 50;
    ok &= Expect(!pool.SubmitTask(bad).ok(), "malformed fractional compute session must fail");
    auto compute = MakeGpuNode();
    compute.compute_sessions_only = true;
    compute.compute_resources.front().resource_id = "gpu:GPU-test";
    ok &= Expect(pool.RegisterNode(compute, kAgentInstance, 1, now).ok(), "compute registration");
    ok &= Expect(pool.SubmitTask(MakeGpuTask("process", 100)).ok(), "process submission");
    ok &= Expect(!pool.Allocate("process", 30s, now).status.ok(), "no processes on a compute node");
    auto standard = MakeGpuNode();
    standard.node_id = "node-b";
    ok &= Expect(pool.RegisterNode(standard, "agent-b", 1, now).ok(), "process registration");
    ok &= Expect(!pool.ComputeAdmission(standard.node_id, true).status.ok() &&
                     !pool.ComputeAdmission("missing", false).status.ok(),
                 "compute admission must not change a process or unknown node");
    ok &= Expect(pool.ComputeAgentInstance(compute.node_id) == kAgentInstance &&
                     !pool.ComputeAgentInstance(standard.node_id) && !pool.ComputeAgentInstance("missing"),
                 "only compute Agents participate in relay routing");
    ok &= Expect(pool.SubmitTask(session).ok(), "session submission");
    const auto allocated = pool.Allocate("session", 30s, now);
    if (!allocated.allocation || allocated.allocation->node_id != compute.node_id) {
        return Expect(false, "must allocate on compute Agent");
    }
    session.task_id = "second";
    ok &= Expect(pool.SubmitTask(session).ok() && !pool.Allocate("second", 30s, now).status.ok(),
                 "no sessions on a process node");
    ok &= Expect(!pool.RenewLease("session", allocated.allocation->lease.generation, 60s, now).status.ok(),
                 "fixed compute lease cannot be extended");
    ok &= Expect(pool.ReportTaskState("session", allocated.allocation->lease.generation, TaskState::kRunning, now).ok() &&
                     !pool.RefreshComputeLease(*allocated.allocation, now + 1s),
                 "compute session must opt in to refresh at submission");
    ok &= Expect(pool.ExpireLeases(now + 31s) == 2 && !pool.Allocate("second", 30s, now + 31s).status.ok(),
                 "an expired request cannot take the released slot");
    session.task_id = "third";
    ok &= Expect(pool.SubmitTask(session, 30s, now + 31s).ok() && pool.Allocate("third", 30s, now + 31s).status.ok(),
                 "expiry returns the computing slot");
    ok &= Expect(pool.Heartbeat(compute.node_id, kAgentInstance, 2, now + 31s, false).ok() &&
                     pool.ComputeAgentInstance(compute.node_id) == kAgentInstance,
                 "draining must not interrupt existing sessions");
    const auto held = pool.ComputeAdmission(compute.node_id, true);
    ok &= Expect(held.status.ok() && !held.idle && held.node.compute_drain_requested &&
                     pool.Heartbeat(compute.node_id, kAgentInstance, 2, now + 32s, true).ok() &&
                     !pool.ComputeAdmission(compute.node_id, std::nullopt).node.descriptor.accepts_tasks,
                 "operator drain holds across Agent heartbeats and still accounts for leases");
    pool.MarkStaleNodes(now + 45s, 10s);
    ok &= Expect(!pool.ComputeAgentInstance(compute.node_id), "stale Agent must not receive compute calls");
    ok &= Expect(!pool.RetireComputeNode(standard.node_id, "agent-b", 2, now + 45s).ok() &&
                     !pool.RetireComputeNode(compute.node_id, "agent-b", 3, now + 45s).ok() &&
                     !pool.RetireComputeNode(compute.node_id, kAgentInstance, 2, now + 45s).ok(),
                 "only a new generation of the owning compute Agent may confirm shutdown");
    ok &= Expect(pool.CancelTask({"third", "stopping"}).ok() &&
                     pool.RetireComputeNode(compute.node_id, kAgentInstance, 3, now + 45s).ok() &&
                     pool.RetireComputeNode(compute.node_id, kAgentInstance, 3, now + 45s).ok(),
                 "final heartbeat must be idempotent");
    const auto retired = pool.GetNode(compute.node_id);
    const auto canceled = pool.GetTask("third");
    ok &= Expect(retired && retired->compute_retired && !retired->descriptor.accepts_tasks &&
                     retired->used_cpu_core_count == 0 && canceled && !canceled->allocation &&
                     canceled->state == TaskState::kCanceled,
                 "retiring a computing device must honor an accepted cancellation");
    ok &= Expect(!pool.Heartbeat(compute.node_id, kAgentInstance, 4, now + 45s, true).ok() &&
                     !pool.RegisterNode(compute, kAgentInstance, 5, now + 45s).ok() &&
                     pool.RegisterNode(compute, "replacement", 1, now + 45s).ok() &&
                     !pool.RetireComputeNode(compute.node_id, kAgentInstance, 3, now + 45s).ok() &&
                     pool.ComputeAgentInstance(compute.node_id) == "replacement",
                 "late messages must not revive a retired instance or stop its replacement");
    const auto restarted = pool.ComputeAdmission(compute.node_id, std::nullopt);
    ok &= Expect(restarted.status.ok() && restarted.idle && restarted.node.compute_drain_requested &&
                     !restarted.node.descriptor.accepts_tasks && !restarted.node.compute_retired,
                 "operator drain applies to the stable node across compute instance replacement");
    ok &= Expect(pool.Heartbeat(compute.node_id, "replacement", 2, now + 46s, false).ok() &&
                     !pool.ComputeAdmission(compute.node_id, false).node.descriptor.accepts_tasks &&
                     pool.Heartbeat(compute.node_id, "replacement", 3, now + 47s, true).ok() &&
                     pool.ComputeAdmission(compute.node_id, std::nullopt).node.descriptor.accepts_tasks,
                 "resume cannot override a non-accepting Agent");
    return ok;
}

bool TestSharedComputeSessions(ComputeKind kind) {
    using namespace drex::compute;
    ResourceController pool;
    const auto now = MonotonicClock::now();
    auto node = MakeGpuNode();
    node.compute_sessions_only = true;
    node.memory_bytes = 3 * kHostBytes;
    auto &slot = node.compute_resources.front();
    slot.resource_id = kind == ComputeKind::kCpu ? "cpu-0" : "gpu:GPU-weighted";
    slot.kind = kind;
    slot.capacity = {3 * kSessionBytes, 3, 100};
    slot.profile = kProfile;
    auto task = MakeGpuTask("a", 60);
    slot.labels[kLeaseLabel] = kLeaseMode;
    task.cpu_core_count = 1;
    task.memory_bytes = kHostBytes;
    task.process = {};
    task.process.compute_session_digest.assign(32, 'w');
    auto &requirement = task.compute_resources.front();
    requirement.kind = kind;
    requirement.profile = kProfile;
    requirement.required_labels[kLeaseLabel] = kLeaseMode;
    requirement.compute_units = 1;
    requirement.memory_bytes = kSessionBytes;
    slot.labels["simulated"] = "true";
    bool ok = Expect(!pool.RegisterNode(node, kAgentInstance, 1, now).ok(), "native profile cannot advertise simulation");
    slot.labels.erase("simulated");
    slot.labels["hardware_backed"] = "false";
    ok &= Expect(!pool.RegisterNode(node, kAgentInstance, 1, now).ok(), "native profile cannot deny hardware");
    slot.labels.erase("hardware_backed");
    slot.labels[kNodeLabel] = "not-this-agent";
    ok &= Expect(!pool.RegisterNode(node, kAgentInstance, 1, now).ok(), "Agent cannot claim another node's label");
    slot.labels.erase(kNodeLabel);
    slot.profile = kReferenceProfile;
    slot.labels["simulated"] = "true";
    ok &= Expect(!pool.RegisterNode(node, kAgentInstance, 1, now).ok() && pool.GetComputePool(now).empty(),
                 "CPU and GPU reference targets do not exist");
    slot.profile = kProfile;
    slot.labels.erase("simulated");
    ok &= Expect(pool.RegisterNode(node, kAgentInstance, 1, now).ok(), "legacy registration");
    ok &= Expect(!pool.SubmitTask(task, 61s, now).ok(), "compute lease is capped at 60 seconds");
    ok &= Expect(pool.SubmitTask(task, 30s, now).ok() && !pool.Allocate("a", 30s, now).status.ok(),
                 "a legacy Agent cannot enforce shared sessions");
    slot.labels[kSharingLabel] = kSharingMode;
    ok &= Expect(pool.RegisterNode(node, kAgentInstance, 2, now).ok(), "shared registration");
    const auto first = pool.Allocate("a", 30s, now);
    if (!first.allocation) {
        return Expect(false, "first shared session should allocate");
    }
    const auto &allocation = first.allocation.value();
    ok &= Expect(!pool.RefreshComputeLease(allocation, now), "no refresh before launch acknowledgement");
    ok &= Expect(pool.ReportTaskState("a", allocation.lease.generation, TaskState::kRunning, now).ok(),
                 "shared session should run");
    const ComputeProgress batch{32, 1, 2, 450, "host", 240, 128};
    auto stale = allocation;
    ++stale.lease.generation;
    ok &= Expect(!pool.RecordComputeProgress(stale, batch, now) &&
                     !pool.RecordComputeProgress(allocation, batch, now + 30s) &&
                     !pool.RecordComputeProgress(allocation, {0, 1, 1, 1, "unknown"}, now) &&
                     !pool.RecordComputeProgress(allocation, {0, 1, 1, 1, "host", 2}, now) &&
                     !pool.RecordComputeProgress(allocation, {0, 0, 0, 0, "", 0}, now) &&
                     !pool.RecordComputeProgress(allocation, {4, 0, 0, 0, "", {}, 1}, now) &&
                     !pool.RecordComputeProgress(allocation, {4, 1, 1, 1, "host", {}, 0}, now) &&
                     !pool.RecordComputeProgress(allocation, {4, 1, 1, 1, "host", {}, 17'179'869'185ULL}, now) &&
                     pool.RecordComputeProgress(allocation, batch, now) &&
                     !pool.RecordComputeProgress(allocation, {0, 1, 1, 1, "device-event"}, now),
                 "accept only current compute receipts with a consistent timer");
    const auto running = pool.GetTask("a");
    ok &= Expect(running && running->compute_progress.completed_batches == 1 &&
                     running->compute_progress.input_bytes == 32 && running->compute_progress.compute_ns == 450 &&
                     running->compute_progress.contended_ns == 240 && running->compute_progress.macs == 128,
                 "rejected metrics do not change the session");
    const auto measurements_are = [&](std::optional<std::uint64_t> contention, std::optional<std::uint64_t> macs) {
        const auto task_record = pool.GetTask("a");
        return task_record && task_record->compute_progress.contended_ns == contention &&
               task_record->compute_progress.macs == macs;
    };
    ok &= Expect(pool.RecordComputeProgress(allocation, {16, 0, 0, 0, ""}, now) &&
                     pool.RecordComputeProgress(allocation, batch, now) &&
                     measurements_are(480, 256) &&
                     pool.RecordComputeProgress(allocation, {0, 1, 1, 1, "host"}, now) &&
                     pool.RecordComputeProgress(allocation, batch, now) &&
                     measurements_are(std::nullopt, std::nullopt),
                 "uploads preserve measured contention; mixed legacy measurements stay unknown");
    task.task_id = "b";
    requirement.utilization_percent = 40;
    ok &= Expect(pool.SubmitTask(task, 30s, now).ok(), "second task submission");
    const auto second = pool.Allocate("b", 30s, now);
    if (!second.allocation) {
        return Expect(false, "60 + 40 fits one device");
    }
    ok &= Expect(pool.ReportTaskState("b", second.allocation->lease.generation, TaskState::kRunning, now).ok(),
                 "second session should run");
    ok &= Expect(!pool.StageTaskComputeShareUpdate({"a", {}, 61, 0}, now).status.ok(),
                 "61 + 40 exceeds one device");
    task.task_id = "c";
    requirement.utilization_percent = 20;
    ok &= Expect(pool.SubmitTask(task, 30s, now).ok(), "queue third session");
    const auto decrease = pool.StageTaskComputeShareUpdate({"a", {}, 40, 0}, now);
    if (!decrease.update || !decrease.command_required) {
        return Expect(false, "shared session should support live weight decreases");
    }
    ok &= Expect(!pool.Allocate("c", 30s, now).status.ok(), "do not spend unacknowledged capacity");
    ok &= Expect(StatusContains(pool.GetTask("c"), "free slot"),
                 "explain matching but busy capacity");
    const auto pending = pool.GetComputePool(now);
    ok &= Expect(pending.size() == 1 && pending.front().kind == kind && !pending.front().reference &&
                     pending.front().completed_batches_total == 4 &&
                     pending.front().service.timed_batches == 4 && pending.front().service.compute_ns == 1351 &&
                     pending.front().service.contention_samples == 3 && pending.front().service.contended_ns == 720 &&
                     pending.front().ready_medium == 1 && pending.front().reserved_slots == 2 &&
                     pending.front().slots == 3 && pending.front().reserved_weight == 100 &&
                     pending.front().max_available_weight == 0 && pending.front().pending_sessions == 1 &&
                     pending.front().pending_weight == 20,
                 "capacity shows pending demand and conservatively reserved shares");
    ok &= Expect(pool.ResolveTaskComputeShareUpdate("a", allocation.allocation_id, decrease.update->revision,
                                                    true, now)
                         .ok() &&
                     pool.Allocate("c", 30s, now).status.ok(),
                 "acknowledged decrease admits third session");
    const auto after = pool.GetComputePool(now);
    const auto admitted = pool.GetTask("c");
    ok &= Expect(after.size() == 1 && after.front().reserved_slots == 3 && after.front().pending_sessions == 0 &&
                     admitted && admitted->status_message.empty(),
                 "admission transfers demand from pending to reserved");
    ok &= Expect(!pool.RefreshComputeLease(stale, now + 2s) &&
                     !pool.RenewLease("a", allocation.lease.generation, 30s, now + 2s).status.ok() &&
                     pool.RefreshComputeLease(allocation, now + 2s) == now + 32s &&
                     pool.RefreshComputeLease(allocation, now + 4s) == now + 34s &&
                     !pool.RefreshComputeLease(*second.allocation, now + 30s),
                 "refresh is generation-bound, not cumulative, and cannot revive an expired allocation");
    ok &= Expect(pool.ReportTaskState("a", allocation.lease.generation, TaskState::kSucceeded, now + 31s).ok() &&
                     !pool.RecordComputeProgress(allocation, batch, now + 32s) &&
                     !pool.RefreshComputeLease(allocation, now + 32s),
                 "terminal counters are immutable");
    const auto finished = pool.GetComputePool(now + 32s);
    ok &= Expect(finished.size() == 1 && finished.front().completed_batches_total == 4 &&
                     finished.front().service.compute_ns == 1351 && finished.front().service.contended_ns == 720,
                 "pool completion totals survive release without counting stale or upload-only receipts");
    return ok;
}

TaskSpec MakeWeightedSession(const std::string &id, std::uint32_t weight, ComputeTier tier, std::uint32_t priority) {
    using namespace drex::compute;
    auto task = MakeGpuTask(id, weight);
    task.cpu_core_count = 1;
    task.memory_bytes = kHostBytes;
    task.compute_priority = priority;
    task.process = {};
    task.process.compute_session_digest.assign(32, 's');
    auto &request = task.compute_resources.front();
    request.minimum_tier = tier;
    request.profile = kProfile;
    request.memory_bytes = kSessionBytes;
    request.compute_units = 1;
    return task;
}

bool TestVoluntaryYield() {
    using drex::controller::ComputeYield;
    using namespace drex::compute;
    ResourceController pool;
    const auto now = MonotonicClock::now();
    auto node = MakeGpuNode();
    node.compute_sessions_only = true;
    node.memory_bytes = 3 * kHostBytes;
    auto &device = node.compute_resources.front();
    device.resource_id = "gpu:GPU-yield";
    device.capacity = {3 * kSessionBytes, 3, 100};
    device.profile = kProfile;
    device.labels[kSharingLabel] = kSharingMode;
    auto offer = [&](const std::string &id, std::uint32_t weight, std::uint32_t priority,
                     ComputeTier tier = ComputeTier::kLow) {
        const auto task = MakeWeightedSession(id, weight, tier, priority);
        return pool.SubmitTask(task, 30s, now).ok();
    };
    auto acquire = [&](const std::string &id) { return pool.Allocate(id, 30s, now).status.ok(); };
    bool ok = Expect(pool.RegisterNode(node, kAgentInstance, 1, now).ok() && offer("a", 40, 1) && acquire("a") &&
                         offer("b", 60, 1) && acquire("b"),
                     "set up shared sessions");
    const auto owner = pool.GetTask("a");
    if (!owner || !owner->allocation) {
        return Expect(false, "missing yield candidate");
    }
    const auto allocation = *owner->allocation;
    ok &= Expect(pool.ReportTaskState("a", allocation.lease.generation, TaskState::kRunning, now).ok(),
                 "start yield candidate");
    auto check = [&](std::chrono::milliseconds elapsed, ComputeYield expected) {
        auto hint = ComputeYield::kDrain;
        return pool.RecordComputeProgress(allocation, {4, 1, 1, 45, "host"}, now + elapsed, &hint) && hint == expected;
    };
    auto idle = MakeWeightedSession("idle", 40, ComputeTier::kLow, 9);
    idle.compute_idle_only = true;
    ok &= Expect(pool.SubmitTask(idle, 30s, now).ok() && !acquire("idle") &&
                     offer("tier", 40, 9, ComputeTier::kHigh) && !acquire("tier") &&
                     offer("large", 80, 8) && !acquire("large") && offer("equal", 40, 1) && !acquire("equal") &&
                     check(0ms, ComputeYield::kNone),
                 "unreachable tier, excessive weight and equal priority must not interrupt work");
    ok &= Expect(offer("small", 40, 8) && !acquire("small") && check(50ms, ComputeYield::kPriority) &&
                     check(100ms, ComputeYield::kNone) && check(500ms, ComputeYield::kNone),
                 "hint once for a live compatible waiter, never on behalf of an abandoned claim");
    const auto before = pool.ComputeAdmission(node.node_id, true);
    ok &= Expect(before.status.ok() && !before.idle && before.node.used_cpu_core_count == 2 &&
                     before.node.compute_resources.front().used.utilization_percent == 100 &&
                     check(501ms, ComputeYield::kDrain),
                 "advice does not release reservations; explicit drain takes precedence");
    return ok;
}

bool TestJointYield(bool abandon) {
    using drex::controller::ComputeYield;
    using namespace drex::compute;
    ResourceController pool;
    auto now = MonotonicClock::now();
    auto node = MakeGpuNode();
    node.compute_sessions_only = true;
    node.memory_bytes = 2 * kHostBytes;
    auto &device = node.compute_resources.front();
    device.resource_id = "gpu:GPU-joint";
    device.capacity = {2 * kSessionBytes, 2, 100};
    device.profile = kProfile;
    device.labels[kSharingLabel] = kSharingMode;
    auto submit = [&](const TaskSpec &task) { return pool.SubmitTask(task, 30s, now).ok(); };
    auto acquire = [&](const std::string &id) { return pool.Allocate(id, 30s, now).status.ok(); };
    if (!pool.RegisterNode(node, kAgentInstance, 1, now).ok() ||
        !submit(MakeWeightedSession("a", 40, ComputeTier::kLow, 1)) || !acquire("a") ||
        !submit(MakeWeightedSession("b", 60, ComputeTier::kLow, 1)) || !acquire("b")) {
        return Expect(false, "two shared allocations required");
    }
    const auto a = pool.GetTask("a");
    const auto b = pool.GetTask("b");
    if (!a || !a->allocation || !b || !b->allocation) {
        return false;
    }
    const auto small = *a->allocation;
    const auto large = *b->allocation;
    auto report = [&](const auto &slot, TaskState state) {
        return pool.ReportTaskState(slot.task_id, slot.lease.generation, state, now).ok();
    };
    auto check = [&](const auto &slot, ComputeYield expected) {
        auto hint = ComputeYield::kDrain;
        return pool.RecordComputeProgress(slot, {4, 1, 1, 50, "host"}, now, &hint) && hint == expected;
    };
    bool ok = Expect(report(small, TaskState::kRunning) && report(large, TaskState::kRunning) &&
                         check(large, ComputeYield::kNone),
                     "volunteer when there is no demand");
    now += kClaimWindow;
    ok &= Expect(submit(MakeWeightedSession("full", 100, ComputeTier::kLow, 8)) && !acquire("full") &&
                     check(small, ComputeYield::kNone),
                 "a stale offer cannot justify releasing the remaining worker");
    ok &= Expect(check(large, ComputeYield::kPriority), "two live offers make the request feasible");
    now += 25ms;
    ok &= Expect(check(small, ComputeYield::kNone) && check(large, ComputeYield::kNone) && !acquire("full"),
                 "no second hint or reservation until the first volunteer really leaves");
    ok &= Expect(report(large, TaskState::kSucceeded) &&
                     submit(MakeWeightedSession("new", 60, ComputeTier::kLow, 1)) && !acquire("new"),
                 "lower priority work cannot steal the partial release");
    if (abandon) {
        now += kClaimWindow;
        return Expect(check(small, ComputeYield::kNone) && acquire("new"),
                      "an abandoned handoff must stop holding the slot") &&
               ok;
    }
    now += 25ms;
    ok &= Expect(check(small, ComputeYield::kPriority) && report(small, TaskState::kSucceeded) &&
                     !acquire("new") && acquire("full"),
                 "admit the original waiter after all releases");
    return ok;
}

bool TestBestFitYield() {
    using drex::controller::ComputeYield;
    using namespace drex::compute;
    ResourceController pool;
    auto now = MonotonicClock::now();
    auto node = MakeGpuNode();
    node.compute_sessions_only = true;
    node.memory_bytes = 4 * kHostBytes;
    auto &device = node.compute_resources.front();
    device.resource_id = "gpu:GPU-best";
    device.capacity = {4 * kSessionBytes, 4, 100};
    device.profile = kProfile;
    device.labels[kSharingLabel] = kSharingMode;
    if (!pool.RegisterNode(node, kAgentInstance, 1, now).ok()) {
        return false;
    }
    auto check = [&](const auto &slot, ComputeYield expected) {
        auto hint = ComputeYield::kDrain;
        return pool.RecordComputeProgress(slot, {4, 1, 1, 50, "host"}, now, &hint) && hint == expected;
    };
    std::vector<drex::controller::Allocation> slots;
    for (const auto weight : {40U, 30U, 20U, 10U}) {
        const auto task = MakeWeightedSession(std::to_string(weight), weight, ComputeTier::kLow, weight == 40 ? 5 : 1);
        if (!pool.SubmitTask(task, 30s, now).ok() || !pool.Allocate(task.task_id, 30s, now).status.ok()) {
            return false;
        }
        const auto owner = pool.GetTask(task.task_id);
        if (!owner || !owner->allocation ||
            !pool.ReportTaskState(task.task_id, owner->allocation->lease.generation, TaskState::kRunning, now).ok() ||
            !check(*owner->allocation, ComputeYield::kNone)) {
            return false;
        }
        slots.push_back(*owner->allocation);
    }
    auto queue = [&](const TaskSpec &task) {
        return pool.SubmitTask(task, 30s, now).ok() && !pool.Allocate(task.task_id, 30s, now).status.ok();
    };
    auto idle = MakeWeightedSession("idle", 100, ComputeTier::kLow, 9);
    idle.compute_idle_only = true;
    bool ok = Expect(queue(idle) && check(slots[0], ComputeYield::kNone) && check(slots[1], ComputeYield::kNone) &&
                         check(slots[2], ComputeYield::kNone) && check(slots[3], ComputeYield::kNone),
                     "even a complete set of volunteers must not yield to an idle-only request");
    now += 25ms;
    ok &= Expect(queue(MakeWeightedSession("single", 18, ComputeTier::kLow, 8)) &&
                     check(slots[0], ComputeYield::kNone) && check(slots[1], ComputeYield::kNone) &&
                     check(slots[2], ComputeYield::kPriority),
                 "yield 20, not 40 or a pair, for a share of 18");
    now += 25ms;
    ok &= Expect(pool.CancelTask({"single", "withdrawn"}).ok() &&
                     queue(MakeWeightedSession("pair", 50, ComputeTier::kLow, 8)) &&
                     check(slots[0], ComputeYield::kNone) && check(slots[1], ComputeYield::kPriority),
                 "prefer lower-priority 30+20 to 40+10 when both fit exactly");
    return ok;
}

bool TestSessionAdmissionOrder() {
    using namespace drex::compute;
    ResourceController pool;
    const auto now = MonotonicClock::now();
    auto node = MakeGpuNode();
    node.compute_sessions_only = true;
    node.memory_bytes = kHostBytes;
    auto &device = node.compute_resources.front();
    device.resource_id = "gpu:GPU-priority";
    device.capacity = {kSessionBytes, 1, 100};
    device.profile = kProfile;
    auto submit = [&](const std::string &id, std::uint32_t priority, ComputeTier tier = ComputeTier::kLow) {
        const auto task = MakeWeightedSession(id, 100, tier, priority);
        return pool.SubmitTask(task, 30s, now).ok();
    };
    auto acquire = [&](const std::string &id, std::chrono::milliseconds offset = 0ms) {
        return pool.Allocate(id, 30s, now + offset).status.ok();
    };
    auto finish = [&](const std::string &id) {
        const auto task = pool.GetTask(id);
        return task && task->allocation &&
               pool.ReportTaskState(id, task->allocation->lease.generation, TaskState::kSucceeded, now).ok();
    };
    auto process = MakeGpuTask("process", 100);
    process.compute_priority = 1;
    bool ok = Expect(!submit("invalid", 10) && !pool.SubmitTask(process).ok(), "invalid compute priority");
    ok &= Expect(pool.RegisterNode(node, kAgentInstance, 1, now).ok() && submit("owner", 0) && acquire("owner"),
                 "fill the device");
    ok &= Expect(submit("z-first", 2) && !acquire("z-first") && submit("a-second", 2) && !acquire("a-second") &&
                     submit("high", 8) && !acquire("high") && submit("ineligible", 9, ComputeTier::kHigh) &&
                     !acquire("ineligible"),
                 "no preemption of an existing allocation");
    auto idle = MakeWeightedSession("idle", 100, ComputeTier::kLow, 9);
    idle.compute_idle_only = true;
    process.compute_priority = 0;
    process.compute_idle_only = true;
    idle.compute_queue_seconds = 10;
    ok &= Expect(!pool.SubmitTask(process).ok() && !pool.SubmitTask(idle).ok(),
                 "only immediate compute requests support idle-only placement");
    idle.compute_queue_seconds = 0;
    ok &= Expect(pool.SubmitTask(idle, 30s, now).ok() && finish("owner") && !acquire("idle"),
                 "opportunistic requests cannot jump ahead of a waiting regular claim");
    ok &= Expect(!acquire("a-second") && !acquire("z-first") && acquire("high"),
                 "highest feasible request wins regardless of retry order");
    ok &= Expect(finish("high") && !acquire("a-second") && acquire("z-first"), "FIFO tie break, not task ID");
    ok &= Expect(finish("z-first") && submit("fresh", 0) && !acquire("fresh") && acquire("fresh", kClaimWindow),
                 "an absent client must not block new work beyond the live claim window");
    ok &= Expect(finish("fresh") && acquire("idle", kClaimWindow + 1ms),
                 "an idle device without live claims can be borrowed");
    return ok;
}

bool TestBoardOwnership() {
    const auto now = MonotonicClock::now();
    bool ok = true;
    for (const auto kind : {ComputeKind::kNpu, ComputeKind::kFpga, ComputeKind::kDpu, ComputeKind::kAsic}) {
        ResourceController pool;
        auto node = MakeGpuNode();
        node.compute_sessions_only = true;
        auto &slot = node.compute_resources.front();
        slot.kind = kind;
        slot.resource_id = "board-0";
        slot.profile = drex::compute::kProfile;
        slot.labels["hardware_backed"] = "true";
        ok &= ExpectStatus(pool.RegisterNode(node, kAgentInstance, 1, now), StatusCode::kInvalidArgument,
                           "a native board must have a stable identity");
        slot.labels["drex.device.uid"] = "board-xyz";
        ok &= Expect(pool.RegisterNode(node, kAgentInstance, 1, now).ok(), "board registration");
        auto other = node;
        other.node_id = "node-b";
        auto &copy = other.compute_resources.front();
        copy.resource_id = "renamed";
        ok &= ExpectStatus(pool.RegisterNode(other, "agent-b", 1, now), StatusCode::kFailedPrecondition,
                           "physical UID cannot be shared by two Agents");
        copy.labels["drex.device.uid"] = "board-abc";
        ok &= Expect(pool.RegisterNode(other, "agent-b", 1, now).ok(), "distinct boards with identical models");
        ok &= Expect(pool.MarkStaleNodes(now + 10s, 10s) == 2, "board owners stale");
        other.node_id = "node-c";
        copy.labels["drex.device.uid"] = "board-xyz";
        ok &= Expect(pool.RegisterNode(other, "agent-c", 1, now + 10s).ok() &&
                         !pool.Heartbeat(node.node_id, kAgentInstance, 2, now + 11s).ok(),
                     "stale owner cannot reclaim a transferred board by heartbeat");
    }
    return ok;
}

bool TestComputeReferenceIsolation() {
    using namespace drex::compute;
    const auto now = MonotonicClock::now();
    for (const auto kind : {ComputeKind::kNpu, ComputeKind::kFpga, ComputeKind::kDpu, ComputeKind::kAsic}) {
        ResourceController pool;
        auto node = MakeGpuNode();
        node.compute_sessions_only = true;
        node.memory_bytes = kHostBytes;
        auto &slot = node.compute_resources.front();
        slot.kind = kind;
        slot.resource_id = "sim-0";
        slot.profile = kReferenceProfile;
        slot.capacity = {kSessionBytes, 1, 100};
        if (pool.RegisterNode(node, kAgentInstance, 1, now).ok()) {
            return Expect(false, "reference devices must identify simulation");
        }
        slot.labels["simulated"] = "true";
        slot.labels["hardware_backed"] = "true";
        if (pool.RegisterNode(node, kAgentInstance, 1, now).ok() || !pool.GetComputePool(now).empty()) {
            return Expect(false, "reference device cannot simultaneously advertise hardware");
        }
        slot.labels["hardware_backed"] = "false";
        auto task = MakeGpuTask("real", 100);
        task.cpu_core_count = 1;
        task.memory_bytes = kHostBytes;
        task.process = {};
        task.process.compute_session_digest.assign(32, 'r');
        auto &request = task.compute_resources.front();
        request.kind = kind;
        request.compute_units = 1;
        request.memory_bytes = kSessionBytes;
        request.profile = kProfile;
        if (!pool.RegisterNode(node, kAgentInstance, 1, now).ok() ||
            !pool.SubmitTask(task, 30s, now).ok() || pool.Allocate("real", 30s, now).status.ok()) {
            return Expect(false, "native request must never acquire a simulated slot");
        }
        task.task_id = "reference";
        request.profile = kReferenceProfile;
        if (pool.SubmitTask(task, 30s, now).ok()) {
            return Expect(false, "reference profile must require explicit simulation mode");
        }
        request.required_labels["simulated"] = "true";
        if (!pool.SubmitTask(task, 30s, now).ok() || !pool.Allocate("reference", 30s, now).status.ok()) {
            return Expect(false, "reference request should acquire reference slot");
        }
        const auto groups = pool.GetComputePool(now);
        if (groups.size() != 2 || groups[0].reference || groups[0].pending_sessions != 1 ||
            groups[0].registered_devices != 0 || !groups[1].reference || groups[1].pending_sessions != 0 ||
            groups[1].reserved_slots != 1 || groups[1].max_available_weight != 0 ||
            pool.GetComputePool(now + 5s).size() != 1) {
            return Expect(false, "unavailable native demand must not be mapped to reference capacity");
        }
    }
    return true;
}

// The Controller has no table of device types or operations. It must place
// both by what Agents advertise, without mixing hardware and simulation.
bool TestOperatorPlacement() {
    using namespace drex::compute;
    const auto now = MonotonicClock::now();
    const std::string label = std::string(kOperatorLabel) + "example.transform";
    ResourceController pool;
    const auto device = [&](const std::string &name, bool simulated) {
        auto node = MakeGpuNode();
        node.node_id = name;
        node.compute_sessions_only = true;
        node.memory_bytes = kHostBytes;
        auto &slot = node.compute_resources.front();
        slot.kind = ComputeKind::kCustom;
        slot.custom_kind = "example-dsp";
        slot.resource_id = name;
        slot.vendor = "example";
        slot.profile = simulated ? kOperatorReferenceProfile : kOperatorProfile;
        slot.capacity = {kSessionBytes, 1, 100};
        slot.labels = {{label, "2"},
                       {"simulated", simulated ? "true" : "false"},
                       {"hardware_backed", simulated ? "false" : "true"}};
        return node;
    };
    const auto request = [&](const std::string &id, std::uint32_t version, bool simulated) {
        auto task = MakeGpuTask(id, 100);
        task.cpu_core_count = 1;
        task.memory_bytes = kHostBytes;
        task.process = {};
        task.process.compute_session_digest.assign(32, 'o');
        auto &slot = task.compute_resources.front();
        slot.kind = ComputeKind::kCustom;
        slot.custom_kind = "example-dsp";
        slot.profile.clear();
        slot.compute_units = 1;
        slot.memory_bytes = kSessionBytes;
        slot.required_labels = {{label, std::to_string(version)}};
        if (simulated) {
            slot.required_labels["simulated"] = "true";
        }
        return task;
    };
    const auto placed = [&](const TaskSpec &task) {
        return pool.SubmitTask(task, 30s, now).ok() && pool.Allocate(task.task_id, 30s, now).status.ok();
    };
    const auto node_of = [&](const std::string &id) {
        const auto task = pool.GetTask(id);
        return task && task->allocation ? task->allocation->node_id : std::string();
    };

    auto board = device("board", false);
    bool ok = Expect(!pool.RegisterNode(board, kAgentInstance, 1, now).ok(), "a physical device needs an identity");
    board.compute_resources.front().labels["drex.device.uid"] = "dsp-7";
    auto matrix = board;
    matrix.compute_resources.front().profile = kProfile;
    ok &= Expect(!pool.RegisterNode(matrix, kAgentInstance, 1, now).ok(), "an unknown kind must not claim matrix primitives");
    auto anonymous = board;
    anonymous.compute_resources.front().labels["simulated"] = "true";
    ok &= Expect(!pool.RegisterNode(anonymous, kAgentInstance, 1, now).ok(), "a device is either physical or simulated");

    ok &= Expect(pool.RegisterNode(device("model", true), kAgentInstance, 1, now).ok(), "simulated custom device");
    ok &= Expect(!placed(request("native", 2, false)), "a native request must not use the simulation");
    ok &= Expect(pool.RegisterNode(board, kAgentInstance, 1, now).ok(), "physical custom device");
    ok &= Expect(!placed(request("old", 1, false)), "operator versions are exact");
    ok &= Expect(placed(request("simulated", 2, true)) && node_of("simulated") == "model",
                 "a simulated request uses the simulation");
    ok &= Expect(pool.Allocate("native", 30s, now).status.ok() && node_of("native") == "board",
                 "the waiting native request uses the board");
    auto other = request("other", 2, false);
    other.compute_resources.front().custom_kind = "example-other";
    ok &= Expect(!placed(other), "custom kinds are distinct");
    auto wildcard = request("wildcard", 2, false);
    wildcard.compute_resources.front().required_labels.clear();
    ok &= Expect(!pool.SubmitTask(wildcard, 30s, now).ok(), "an unnamed operation must be rejected");

    const auto groups = pool.GetComputePool(now);
    const auto reserved = std::count_if(groups.begin(), groups.end(), [](const auto &group) {
        return group.custom_kind == "example-dsp" && group.registered_devices == 1 && group.reserved_slots == 1;
    });
    ok &= Expect(reserved == 2, "the pool view keeps the physical and simulated device apart");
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
    ok &= Expect(controller.ReportTaskState("leased-task", generation, TaskState::kRunning, now + 6ms).ok() &&
                     controller.CancelTask({"leased-task", "stop"}).ok(),
                 "cancel a running job before its next Agent renewal");
    ok &= ExpectStatus(controller.RenewLease("leased-task", generation, 30s, now + 7ms).status,
                       StatusCode::kFailedPrecondition, "a delayed cancel command must not let the Agent keep renewing");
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

int main() try {
    const bool ok = TestIndependentDeviceAdmission() && TestCpuUtilizationPlacementAndAccounting() &&
                    TestPhysicalGpuOwnership() && TestComputeQueueDeadline() &&
                    TestActiveQueueLimit() && TestComputeSessionPlacement() && TestVoluntaryYield() &&
                    TestJointYield(false) && TestJointYield(true) && TestBestFitYield() &&
                    TestSessionAdmissionOrder() &&
                    TestSharedComputeSessions(ComputeKind::kCpu) &&
                    TestSharedComputeSessions(ComputeKind::kGpu) && TestComputeReferenceIsolation() && TestOperatorPlacement() &&
                    TestBoardOwnership() &&
                    TestAllocationAccountingAndIdempotentRelease() &&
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
} catch (const std::exception &error) {
    std::cerr << "resource_controller_test: " << error.what() << '\n';
    return 1;
} catch (...) {
    std::cerr << "resource_controller_test: unknown exception\n";
    return 1;
}
