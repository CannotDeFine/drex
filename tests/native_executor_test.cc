#include "application/pool_demo/executor.h"

#include <iostream>
#include <stdexcept>

namespace {
namespace api = drex::control::v1;
using drex::resource::ComputeKind;

void Check(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

// Exercise allocation and dispatch across logical resource kinds. These
// fixtures all use the CPU, never a vendor driver for the advertised kind.
void CheckKind(ComputeKind kind, api::ComputeKind wire) {
    drex::resource::NodeDescriptor node;
    node.node_id = "fixture";
    node.cpu_core_count = 2;
    node.memory_bytes = 1U << 24U;
    auto &resource = node.compute_resources.emplace_back();
    resource.kind = kind;
    resource.resource_id = "sim";
    resource.profile = "software-test";
    resource.labels["simulated"] = "true";
    auto backend = drex::compute::MakeBackend("cpu");
    drex::demo::Executor executor(node, *backend, "/benchmark");

    api::LaunchTaskCommand launch;
    launch.mutable_process()->add_argv("/benchmark");
    auto &a = *launch.mutable_allocation();
    a.set_node_id(node.node_id);
    a.set_task_id("fg");
    a.set_allocation_id("first");
    a.add_cpu_core_ids(0);
    a.set_memory_bytes(1U << 20U);
    a.mutable_lease()->set_lease_id("lease");
    a.mutable_lease()->set_generation(1);
    a.mutable_lease()->set_remaining_duration_ms(30'000);
    auto &slot = *a.add_compute_resources();
    slot.set_resource_id(resource.resource_id);
    slot.set_profile(resource.profile);
    slot.set_tier(api::COMPUTE_TIER_MEDIUM);
    slot.set_utilization_percent(2);
    slot.set_kind(wire == api::COMPUTE_KIND_CPU ? api::COMPUTE_KIND_GPU : api::COMPUTE_KIND_CPU);
    Check(!executor.Launch(launch).applied() && !executor.RunBatch(), "mismatched device accepted");
    slot.set_kind(wire);
    Check(executor.Launch(launch).applied() && executor.Launch(launch).applied(), "launch replay");
    launch.mutable_process()->add_argv("--double-batch");
    Check(!executor.Launch(launch).applied(), "conflicting launch replay");
    a.set_task_id("bg");
    a.set_allocation_id("second");
    a.set_cpu_core_ids(0, 1);
    a.mutable_lease()->set_lease_id("other");
    slot.set_utilization_percent(1);
    Check(executor.Launch(launch).applied(), "second queue rejected");
    Check(executor.RunBatch() && executor.RunBatch(), "no work");
    const auto counts = executor.Sample();
    Check(counts.find(" fg:2:0:1:") != std::string::npos &&
              counts.find(" bg:1:0:1:") != std::string::npos,
          "both queues should complete their first batch");

    if (kind != ComputeKind::kCpu) {
        api::UpdateTaskComputeShareCommand update;
        update.set_task_id("fg");
        update.set_allocation_id("first");
        update.set_resource_id("sim");
        update.set_lease_generation(1);
        update.set_revision(2);
        update.set_utilization_percent(3);
        Check(executor.UpdateComputeShare(update).applied() && executor.UpdateComputeShare(update).applied(),
              "share replay");
        update.set_utilization_percent(4);
        Check(!executor.UpdateComputeShare(update).applied(), "inconsistent revision");
        update.set_revision(1);
        Check(!executor.UpdateComputeShare(update).applied(), "stale revision");
        Check(executor.Sample().find(" fg:3:2:1:") != std::string::npos, "update reset work");
    }

    api::CancelTaskCommand cancel;
    cancel.set_task_id("fg");
    cancel.set_allocation_id("first");
    cancel.set_lease_generation(2);
    Check(!executor.Cancel(cancel).applied(), "stale cancellation");
    cancel.set_lease_generation(1);
    Check(executor.Cancel(cancel).applied() && executor.Cancel(cancel).applied(), "cancel replay");
    Check(executor.RunBatch() && executor.Sample().find(" bg:1:0:2:") != std::string::npos, "surviving queue");
    cancel.set_task_id("bg");
    cancel.set_allocation_id("second");
    Check(executor.Cancel(cancel).applied() && !executor.RunBatch(), "queue leaked");
}
} // namespace

int main() {
    try {
        CheckKind(ComputeKind::kCpu, api::COMPUTE_KIND_CPU);
        CheckKind(ComputeKind::kFpga, api::COMPUTE_KIND_FPGA);
        CheckKind(ComputeKind::kGpu, api::COMPUTE_KIND_GPU);
        CheckKind(ComputeKind::kDpu, api::COMPUTE_KIND_DPU);
        CheckKind(ComputeKind::kNpu, api::COMPUTE_KIND_NPU);
        CheckKind(ComputeKind::kAsic, api::COMPUTE_KIND_ASIC);
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
