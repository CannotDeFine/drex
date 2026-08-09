#include "agent/local_process_executor.h"
#include "tests/test_task_isolator.h"

#include "drex/control/v1/controller.pb.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

namespace api = ::drex::control::v1;
using namespace std::chrono_literals;
using drex::agent::LocalProcessExecutor;
using drex::agent::LocalProcessExecutorOptions;
using drex::agent::ProcessExitEvent;
using drex::agent::ProcessExitKind;
using drex::agent::SchedulingBackend;
using drex::agent::SchedulingLaunchConfig;
using drex::agent::SchedulingPreparationResult;
using drex::agent::ValidatedSchedulingRequest;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

class TestSchedulingBackend final : public SchedulingBackend {
  public:
    std::string_view Name() const override { return "test-scheduler"; }

    SchedulingPreparationResult Prepare(
        const ValidatedSchedulingRequest &) const override {
        SchedulingLaunchConfig launch;
        launch.environment.emplace("DREX_SCHED_TEST", "enabled");
        return SchedulingPreparationResult::Success(std::move(launch));
    }
};

class ExitRecorder {
  public:
    void Record(const ProcessExitEvent &event) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            events_.push_back(event);
        }
        wakeup_.notify_all();
    }

    bool WaitFor(ProcessExitKind kind, std::size_t expected_count) {
        std::unique_lock<std::mutex> lock(mutex_);
        return wakeup_.wait_for(lock, 2s, [&]() {
            std::size_t count = 0;
            for (const auto &event : events_) {
                if (event.kind == kind) {
                    ++count;
                }
            }
            return count >= expected_count;
        });
    }

    [[nodiscard]] std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return events_.size();
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    std::vector<ProcessExitEvent> events_;
};

NodeDescriptor MakeInventory() {
    NodeDescriptor node;
    node.node_id = "process-node";
    node.endpoint = "127.0.0.1:8063";
    node.cpu_core_count = 4;
    node.memory_bytes = 64ULL * 1'024ULL;

    drex::resource::ComputeResourceDescriptor accelerator;
    accelerator.resource_id = "test-accelerator-0";
    accelerator.kind = drex::resource::ComputeKind::kCustom;
    accelerator.custom_kind = "test-accelerator";
    accelerator.profile = "test-medium";
    accelerator.tier = drex::resource::ComputeTier::kMedium;
    accelerator.capacity.compute_units = 1;
    accelerator.capacity.utilization_percent = 100;
    node.compute_resources.push_back(std::move(accelerator));

    drex::resource::NetworkChannelDescriptor network;
    network.channel_id = "test-network-0";
    network.kind = drex::resource::NetworkKind::kCustom;
    network.custom_kind = "test-network";
    network.fabric_id = "test-fabric";
    network.bandwidth_mbps = 1'000;
    node.network_channels.push_back(std::move(network));
    return node;
}

struct TestLaunchSpec {
    std::string allocation_id;
    std::string task_id;
    std::uint64_t generation{0};
    std::int64_t lease_expiry_unix_ms{0};
    std::filesystem::path executable;
    std::filesystem::path working_directory;
    std::string child_mode;
};

api::LaunchTaskCommand MakeLaunch(TestLaunchSpec spec) {
    api::LaunchTaskCommand launch;
    auto *allocation = launch.mutable_allocation();
    allocation->set_allocation_id(std::move(spec.allocation_id));
    allocation->set_task_id(std::move(spec.task_id));
    allocation->set_node_id("process-node");
    allocation->add_cpu_core_ids(0);
    allocation->set_memory_bytes(1'024);
    allocation->mutable_lease()->set_lease_id(
        "lease-" + std::to_string(spec.generation));
    allocation->mutable_lease()->set_generation(spec.generation);
    allocation->mutable_lease()->set_expires_at_unix_ms(
        spec.lease_expiry_unix_ms);

    auto *process = launch.mutable_process();
    process->add_argv(spec.executable.string());
    process->add_argv(std::move(spec.child_mode));
    process->add_argv(spec.working_directory.string());
    (*process->mutable_environment())["DREX_CHILD_TEST"] = "enabled";
    process->set_working_directory(spec.working_directory.string());
    return launch;
}

api::CancelTaskCommand MakeCancellation(
    const api::LaunchTaskCommand &launch) {
    api::CancelTaskCommand cancellation;
    cancellation.set_task_id(launch.allocation().task_id());
    cancellation.set_allocation_id(launch.allocation().allocation_id());
    cancellation.set_lease_generation(launch.allocation().lease().generation());
    return cancellation;
}

struct ChildInvocation {
    std::string_view mode;
    std::string_view expected_directory;
};

int RunChild(const ChildInvocation &child) {
    if (child.mode == "--child-check") {
        std::error_code error;
        const auto current = std::filesystem::current_path(error);
        const auto expected =
            std::filesystem::canonical(child.expected_directory, error);
        const char *user_environment = std::getenv("DREX_CHILD_TEST");
        const char *scheduler_environment = std::getenv("DREX_SCHED_TEST");
        return !error && current == expected && user_environment != nullptr &&
                       std::string_view(user_environment) == "enabled" &&
                       scheduler_environment != nullptr &&
                       std::string_view(scheduler_environment) == "enabled"
                   ? 0
                   : 20;
    }
    if (child.mode == "--child-wait") {
        while (true) {
            pause();
        }
    }
    return 21;
}

bool TestLocalProcessLifecycle(const std::filesystem::path &self) {
    char directory_template[] = "/tmp/drex-process-executor.XXXXXX";
    char *created_directory = mkdtemp(directory_template);
    if (!Expect(created_directory != nullptr,
                "test workspace should be created")) {
        return false;
    }
    const std::filesystem::path workspace = created_directory;
    std::atomic<std::int64_t> now_ms{1'700'000'000'000};
    TestSchedulingBackend scheduling_backend;
    ExitRecorder exits;
    drex::test::TestTaskIsolator task_isolator;

    bool missing_isolation_rejected = false;
    try {
        LocalProcessExecutorOptions unsafe_options;
        unsafe_options.workspace_root = workspace;
        unsafe_options.executable_roots.push_back(self.parent_path());
        LocalProcessExecutor unsafe_executor(MakeInventory(),
                                             std::move(unsafe_options));
    } catch (const std::invalid_argument &) {
        missing_isolation_rejected = true;
    }

    LocalProcessExecutorOptions options;
    options.workspace_root = workspace;
    options.executable_roots.push_back(self.parent_path());
    options.termination_grace = 200ms;
    options.reap_interval = 5ms;
    options.scheduling_backend = &scheduling_backend;
    options.task_isolator = &task_isolator;
    options.unix_now_ms = [&now_ms]() { return now_ms.load(); };
    options.exit_observer = [&exits](const ProcessExitEvent &event) {
        exits.Record(event);
        return true;
    };

    bool ok = Expect(missing_isolation_rejected,
                     "process executor must fail closed without task isolation");
    {
        LocalProcessExecutor executor(MakeInventory(), std::move(options));
        const api::LaunchTaskCommand successful = MakeLaunch(
            {"allocation-success", "task-success", 1,
             now_ms.load() + 10'000, self, workspace, "--child-check"});
        const auto first_launch = executor.Launch(successful);
        const auto duplicate_launch = executor.Launch(successful);
        ok &= Expect(first_launch.applied && duplicate_launch.applied,
                     "launch should start once and accept an idempotent retry");
        ok &= Expect(exits.WaitFor(ProcessExitKind::kSucceeded, 1),
                     "successful child should be reaped and reported");
        now_ms.fetch_add(10'001);
        ok &= Expect(executor.Launch(successful).applied,
                     "completed allocation retry should stay idempotent after lease expiry");
        std::this_thread::sleep_for(20ms);
        ok &= Expect(exits.size() == 1,
                     "idempotent launch retry must not create a second child");

        api::LaunchTaskCommand escaped = MakeLaunch(
            {"allocation-escape", "task-escape", 2,
             now_ms.load() + 10'000, self, "/", "--child-check"});
        ok &= Expect(!executor.Launch(escaped).applied,
                     "working directory outside workspace root must be rejected");

        const api::LaunchTaskCommand cancelable = MakeLaunch(
            {"allocation-cancel", "task-cancel", 3,
             now_ms.load() + 10'000, self, workspace, "--child-wait"});
        ok &= Expect(executor.Launch(cancelable).applied,
                     "long-running child should launch");
        api::LaunchTaskCommand conflicting = cancelable;
        conflicting.mutable_process()->set_argv(1, "--child-check");
        ok &= Expect(!executor.Launch(conflicting).applied,
                     "an allocation ID must not bind to a different process");
        const auto cancellation = MakeCancellation(cancelable);
        api::CancelTaskCommand wrong_cancellation = cancellation;
        wrong_cancellation.set_lease_generation(99);
        ok &= Expect(!executor.Cancel(wrong_cancellation).applied,
                     "cancellation must match the allocation generation");
        ok &= Expect(executor.Cancel(cancellation).applied &&
                         executor.Cancel(cancellation).applied,
                     "cancellation should stop the process group idempotently");
        ok &= Expect(exits.WaitFor(ProcessExitKind::kCanceled, 1),
                     "canceled child should be reaped with cancellation reason");

        const api::LaunchTaskCommand leased = MakeLaunch(
            {"allocation-lease", "task-lease", 4, now_ms.load() + 20,
             self, workspace, "--child-wait"});
        ok &= Expect(executor.Launch(leased).applied,
                     "leased child should launch before its deadline");
        now_ms.fetch_add(20);
        ok &= Expect(exits.WaitFor(ProcessExitKind::kLeaseExpired, 1),
                     "executor should kill and reap work at the exact lease boundary");
    }
    ok &= Expect(task_isolator.requests.size() == 3 &&
                     task_isolator.requests.front().cpu_core_ids ==
                         std::vector<std::uint32_t>({0}) &&
                     task_isolator.requests.front().memory_bytes == 1'024,
                 "executor should isolate each launched allocation with assigned CPU and memory");

    LocalProcessExecutorOptions restricted_options;
    restricted_options.workspace_root = workspace;
    restricted_options.executable_roots.push_back(self.parent_path());
    restricted_options.unix_now_ms = [&now_ms]() { return now_ms.load(); };
    restricted_options.task_isolator = &task_isolator;
    LocalProcessExecutor restricted(MakeInventory(),
                                    std::move(restricted_options));
    api::LaunchTaskCommand accelerator_launch = MakeLaunch(
        {"allocation-accelerator", "task-accelerator", 5,
         now_ms.load() + 10'000, self, workspace, "--child-check"});
    auto *accelerator =
        accelerator_launch.mutable_allocation()->add_compute_resources();
    accelerator->set_resource_id("test-accelerator-0");
    accelerator->set_kind(api::COMPUTE_KIND_CUSTOM);
    accelerator->set_custom_kind("test-accelerator");
    accelerator->set_profile("test-medium");
    accelerator->set_tier(api::COMPUTE_TIER_MEDIUM);
    accelerator->set_compute_units(1);
    accelerator->set_utilization_percent(100);
    ok &= Expect(!restricted.Launch(accelerator_launch).applied,
                 "executor without a backend must reject accelerator work");

    api::LaunchTaskCommand network_launch = MakeLaunch(
        {"allocation-network", "task-network", 6, now_ms.load() + 10'000,
         self, workspace, "--child-check"});
    auto *network = network_launch.mutable_allocation()->mutable_network();
    network->set_channel_id("test-network-0");
    network->set_kind(api::NETWORK_KIND_CUSTOM);
    network->set_custom_kind("test-network");
    network->set_fabric_id("test-fabric");
    network->set_bandwidth_mbps(100);
    ok &= Expect(!restricted.Launch(network_launch).applied,
                 "executor must reject unenforced network allocations");

    std::error_code cleanup_error;
    std::filesystem::remove_all(workspace, cleanup_error);
    ok &= Expect(!cleanup_error, "test workspace should be removable");
    return ok;
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 3 && (std::string_view(argv[1]) == "--child-check" ||
                      std::string_view(argv[1]) == "--child-wait")) {
        return RunChild({argv[1], argv[2]});
    }
    std::error_code error;
    const std::filesystem::path self =
        std::filesystem::canonical("/proc/self/exe", error);
    const bool ok = Expect(!error, "test executable path should resolve") &&
                    TestLocalProcessLifecycle(self);
    if (ok) {
        std::cout << "local_process_executor_test: PASS\n";
        return 0;
    }
    return 1;
}
