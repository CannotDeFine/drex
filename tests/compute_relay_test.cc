#include "compute/capability.h"
#include "compute/target.h"
#include "controller/compute_relay.h"

#include <brpc/controller.h>

#include <array>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace {
using namespace std::chrono_literals;
namespace control = drex::controller;
namespace data = drex::compute::v1;
namespace compute = drex::compute;

constexpr std::array kTargets{"cpu", "gpu", "sim-fpga", "sim-npu", "sim-dpu", "sim-asic"};
constexpr auto kSlots = compute::kMaxSessions;

void Check(bool condition, const std::string &message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

data::ComputeRequest Start(control::ResourceController &pool, std::size_t ordinal, std::chrono::seconds lease = 30s) {
    const auto agent = ordinal / kSlots;
    const auto target = compute::Target::Parse(kTargets[agent % kTargets.size()]);
    const auto node = "node-" + std::to_string(agent);
    const auto now = control::MonotonicClock::now();
    if (ordinal % kSlots == 0) {
        control::NodeDescriptor host;
        host.node_id = node;
        host.endpoint = "127.0.0.1:8080";
        host.cpu_core_count = kSlots;
        host.memory_bytes = kSlots * compute::kHostBytes;
        host.accepts_tasks = true;
        host.compute_sessions_only = true;
        auto &slot = host.compute_resources.emplace_back();
        slot.resource_id = target.kind == compute::Kind::kGpu ? "gpu:GPU-" + node : "device";
        slot.kind = target.kind;
        slot.profile = target.Profile();
        slot.capacity = {kSlots * compute::kSessionBytes, kSlots, 100};
        slot.labels[compute::kSharingLabel] = compute::kSharingMode;
        slot.labels["simulated"] = target.simulated ? "true" : "false";
        slot.labels["fixture"] = node;
        Check(pool.RegisterNode(host, "agent-" + node, 1, now).ok(), "fixture registration");
    }
    control::TaskSpec spec;
    spec.task_id = "task-" + std::to_string(ordinal);
    spec.cpu_core_count = 1;
    spec.memory_bytes = compute::kHostBytes;
    const std::string capability(32, 'r');
    spec.process.compute_session_digest = compute::Digest(capability);
    auto &slot = spec.compute_resources.emplace_back();
    slot.kind = target.kind;
    slot.count = 1;
    slot.profile = target.Profile();
    slot.required_labels["fixture"] = node;
    if (target.simulated) {
        slot.required_labels["simulated"] = "true";
    }
    slot.compute_units = 1;
    slot.memory_bytes = compute::kSessionBytes;
    slot.utilization_percent = 100 / kSlots;
    Check(pool.SubmitTask(spec, lease, now).ok(), "fixture submission");
    const auto allocation = pool.Allocate(spec.task_id, lease, now).allocation;
    if (!allocation || allocation->node_id != node) {
        throw std::runtime_error("fixture allocation");
    }
    const auto &active = *allocation;
    Check(pool.ReportTaskState(spec.task_id, active.lease.generation, control::TaskState::kRunning, now).ok(),
          "fixture launch");
    data::ComputeRequest request;
    request.set_task_id(spec.task_id);
    request.set_allocation_id(active.allocation_id);
    request.set_lease_generation(active.lease.generation);
    request.set_capability(capability);
    request.mutable_allocate()->set_elements(static_cast<std::uint32_t>(ordinal + 1));
    return request;
}

std::string Invoke(control::ComputeRelay &relay, const data::ComputeRequest &request) {
    brpc::Controller rpc;
    data::ComputeResponse reply;
    relay.Invoke(&rpc, &request, &reply, nullptr);
    if (rpc.Failed()) {
        return rpc.ErrorText();
    }
    Check(reply.buffer() == request.allocate().elements(), "reply delivered to the wrong caller");
    Check(reply.yield_hint() == data::YIELD_HINT_NONE, "Agent advice must not reach a caller");
    return {};
}

void CheckLongIterations() {
    control::ResourceController pool;
    control::ComputeRelay relay(pool);
    auto submit = [&](std::size_t ordinal, std::chrono::seconds lease = 30s) {
        auto request = Start(pool, ordinal, lease);
        request.mutable_iterate()->set_steps(128);
        request.set_request_yield_hint(true);
        return std::async(std::launch::async, [&relay, request] { return Invoke(relay, request); });
    };
    auto take = [&] {
        data::Completion completion;
        completion.mutable_agent()->set_node_id("node-0");
        completion.mutable_agent()->set_agent_instance_id("agent-node-0");
        data::Work work;
        brpc::Controller rpc;
        relay.Poll(&rpc, &completion.agent(), &work, nullptr);
        Check(!rpc.Failed() && work.request().has_iterate() && !work.request().request_yield_hint(),
              "iteration handoff must not forward Controller-only fields");
        completion.set_operation_id(work.operation_id());
        auto *metrics = completion.mutable_result()->mutable_metrics();
        metrics->set_timer("host");
        metrics->set_slices(128);
        metrics->set_compute_ns(1234);
        return completion;
    };
    auto complete = [&](const data::Completion &completion) {
        brpc::Controller rpc;
        data::CompletionAck ack;
        relay.Complete(&rpc, &completion, &ack, nullptr);
        return !rpc.Failed();
    };
    auto running = submit(0);
    const auto active = take();
    auto canceled = submit(1);
    const auto dropped = take();
    auto expiring = submit(2, 1s);
    const auto expired = take();
    auto unclaimed = submit(3);
    Check(pool.CancelTask({"task-1", "client canceled"}).ok(), "cancel long iteration");
    Check(canceled.wait_for(1500ms) == std::future_status::ready && !canceled.get().empty() &&
              !complete(dropped),
          "canceled iteration leaked or accepted late completion");
    Check(expiring.wait_for(2s) == std::future_status::ready && !expiring.get().empty() &&
              !complete(expired),
          "long iteration survived its lease");
    Check(unclaimed.wait_for(5s) == std::future_status::ready &&
              unclaimed.get().find("timed out") != std::string::npos,
          "extended an unclaimed request");
    Check(running.wait_for(250ms) == std::future_status::timeout && complete(active) && running.get().empty(),
          "delivered iteration cannot finish after the ordinary handoff deadline");
}

void CheckBurst() {
    control::ResourceController pool;
    control::ComputeRelay relay(pool);
    std::vector<std::future<std::string>> callers;
    std::vector<data::Completion> replies;
    // Keep every operation outstanding until the last Agent has received
    // its request. No hardware or mock clock is needed to reproduce bursts.
    constexpr std::size_t kConcurrent = 64;
    for (std::size_t i = 0; i < kConcurrent; ++i) {
        const auto request = Start(pool, i);
        callers.push_back(std::async(std::launch::async, [&relay, request] { return Invoke(relay, request); }));
        data::PollRequest poll;
        poll.set_node_id("node-" + std::to_string(i / kSlots));
        poll.set_agent_instance_id("agent-" + poll.node_id());
        data::Work work;
        brpc::Controller rpc;
        relay.Poll(&rpc, &poll, &work, nullptr);
        Check(!rpc.Failed() && work.has_request() && work.request().task_id() == request.task_id() &&
                  work.request().capability().empty(),
              "handoff failed at operation " + std::to_string(i + 1));
        if (i == 0) {
            Check(Invoke(relay, request).find("busy") != std::string::npos, "one operation per allocation");
        }
        auto &completion = replies.emplace_back();
        *completion.mutable_agent() = poll;
        completion.set_operation_id(work.operation_id());
        completion.mutable_result()->set_buffer(work.request().allocate().elements());
        completion.mutable_result()->set_yield_hint(data::YIELD_HINT_DRAIN);
    }
    const auto excess = Start(pool, kConcurrent);
    Check(Invoke(relay, excess).find("busy") != std::string::npos, "relay must still bound total calls");
    while (!replies.empty()) {
        brpc::Controller rpc;
        data::CompletionAck ack;
        relay.Complete(&rpc, &replies.back(), &ack, nullptr);
        Check(!rpc.Failed(), "reverse order completion");
        replies.pop_back();
    }
    for (auto &caller : callers) {
        Check(caller.get().empty(), "completion did not reach the original caller");
    }
}

void CheckDirectProgress() {
    control::ResourceController pool;
    control::ComputeRelay relay(pool);
    const auto mine = Start(pool, 0);
    const auto other = Start(pool, kSlots); // on node-1
    data::ProgressReport report;
    report.mutable_agent()->set_node_id("node-0");
    report.mutable_agent()->set_agent_instance_id("agent-node-0");
    const auto add = [&report](const data::ComputeRequest &session, std::uint64_t bytes) {
        auto &item = *report.add_operations();
        item.set_task_id(session.task_id());
        item.set_allocation_id(session.allocation_id());
        item.set_lease_generation(session.lease_generation());
        item.set_input_bytes(bytes);
        item.set_completed_batch(true);
        item.mutable_metrics()->set_timer("host");
        item.mutable_metrics()->set_slices(1);
        item.mutable_metrics()->set_compute_ns(10);
    };
    const auto send = [&] {
        brpc::Controller rpc;
        data::ProgressAck ack;
        relay.ReportProgress(&rpc, &report, &ack, nullptr);
        Check(rpc.Failed() || ack.yield_hints_size() == report.operations_size(), "one answer per operation");
        return !rpc.Failed();
    };
    add(mine, compute::kMaxDirectBytes); // more than the relay would carry
    add(other, 1);                       // another Agent's session
    add(mine, compute::kMaxDirectBytes + 1);
    add(mine, 2);
    Check(send(), "valid report refused");
    const auto account = [&pool](const data::ComputeRequest &session) {
        return pool.GetTask(session.task_id())->compute_progress;
    };
    Check(account(mine).completed_batches == 2 && account(mine).input_bytes == compute::kMaxDirectBytes + 2 &&
              account(mine).compute_ns == 20 && account(other).completed_batches == 0,
          "wrong account for a mixed report");
    report.mutable_operations(0)->set_lease_generation(99);
    report.mutable_operations()->DeleteSubrange(1, 3);
    Check(send() && account(mine).completed_batches == 2, "stale lease was accounted");
    report.mutable_agent()->set_agent_instance_id("replaced");
    Check(!send(), "a replaced Agent can still report");
    report.mutable_agent()->set_agent_instance_id("agent-node-0");
    for (std::size_t i = 0; i < compute::kMaxProgressReport; ++i) {
        add(mine, 1);
    }
    Check(!send() && account(mine).completed_batches == 2, "unbounded report");
}
} // namespace

int main() {
    try {
        CheckBurst();
        CheckDirectProgress();
        CheckLongIterations();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
