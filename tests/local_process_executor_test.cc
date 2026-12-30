#include "agent/local_process_executor.h"
#include "tests/test_task_isolator.h"

#include "drex/control/v1/controller.pb.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>
#include <sys/prctl.h>
#include <sys/wait.h>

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
using drex::agent::SchedulingRuntimeUpdate;
using drex::agent::SchedulingRuntimeUpdateResult;
using drex::agent::SchedulingRuntimeWorkload;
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
        prepare_calls_.fetch_add(1);
        SchedulingLaunchConfig launch;
        launch.environment.emplace("DREX_SCHED_TEST", "enabled");
        return SchedulingPreparationResult::Success(std::move(launch));
    }

    [[nodiscard]] std::size_t prepare_calls() const {
        return prepare_calls_.load();
    }

    void TrackRuntimeWorkload(
        const SchedulingRuntimeWorkload &workload) const override {
        if (!runtime_tracking_available_.load()) {
            throw std::runtime_error("injected runtime tracking failure");
        }
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        tracked_workloads_.push_back(workload);
    }

    void ForgetRuntimeWorkload(
        std::string_view allocation_id) const override {
        if (!runtime_forget_available_.load()) {
            throw std::runtime_error("injected runtime forget failure");
        }
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        forgotten_allocations_.emplace_back(allocation_id);
    }

    SchedulingRuntimeUpdateResult UpdateRuntimeShare(
        const SchedulingRuntimeUpdate &update) const override {
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        runtime_updates_.push_back(update);
        return SchedulingRuntimeUpdateResult::Applied();
    }

    [[nodiscard]] std::vector<SchedulingRuntimeWorkload>
    tracked_workloads() const {
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        return tracked_workloads_;
    }

    void SetRuntimeTrackingAvailable(bool available) {
        runtime_tracking_available_.store(available);
    }

    void SetRuntimeForgetAvailable(bool available) {
        runtime_forget_available_.store(available);
    }

    [[nodiscard]] bool WaitUntilTracked(
        std::string_view allocation_id) const {
        for (int attempt = 0; attempt < 200; ++attempt) {
            {
                std::lock_guard<std::mutex> lock(runtime_mutex_);
                if (std::any_of(
                        tracked_workloads_.begin(),
                        tracked_workloads_.end(),
                        [allocation_id](const auto &workload) {
                            return workload.allocation_id == allocation_id;
                        })) {
                    return true;
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

    [[nodiscard]] std::vector<SchedulingRuntimeUpdate> runtime_updates() const {
        std::lock_guard<std::mutex> lock(runtime_mutex_);
        return runtime_updates_;
    }

    [[nodiscard]] bool WaitUntilForgotten(
        std::string_view allocation_id) const {
        for (int attempt = 0; attempt < 200; ++attempt) {
            {
                std::lock_guard<std::mutex> lock(runtime_mutex_);
                if (std::find(forgotten_allocations_.begin(),
                              forgotten_allocations_.end(), allocation_id) !=
                    forgotten_allocations_.end()) {
                    return true;
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

  protected:
    [[nodiscard]] std::string ProbeReadiness() override { return {}; }

  private:
    mutable std::atomic<std::size_t> prepare_calls_{0};
    mutable std::atomic<bool> runtime_tracking_available_{true};
    mutable std::atomic<bool> runtime_forget_available_{true};
    mutable std::mutex runtime_mutex_;
    mutable std::vector<SchedulingRuntimeWorkload> tracked_workloads_;
    mutable std::vector<SchedulingRuntimeUpdate> runtime_updates_;
    mutable std::vector<std::string> forgotten_allocations_;
};

class UnavailableSchedulingBackend final : public SchedulingBackend {
  public:
    [[nodiscard]] std::string_view Name() const override {
        return "unavailable-scheduler";
    }

    SchedulingPreparationResult Prepare(
        const ValidatedSchedulingRequest &) const override {
        return SchedulingPreparationResult::Unavailable(
            "scheduler service is unavailable");
    }

  protected:
    [[nodiscard]] std::string ProbeReadiness() override {
        return "scheduler service is unavailable";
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

struct RecoverableCleanupState {
    std::atomic<bool> allow_cleanup{false};
    std::atomic<std::size_t> attempts{0};
    std::string unblock_on;
};

class RecoverableCleanupIsolation final
    : public drex::agent::PreparedTaskIsolation {
  public:
    RecoverableCleanupIsolation(int attach_file, RecoverableCleanupState *state, bool unblock)
        : attach_file_(attach_file), state_(state), unblock_(unblock) {}

    ~RecoverableCleanupIsolation() override { CloseAttachFile(); }

    [[nodiscard]] int attach_file_descriptor() const override {
        return attach_file_;
    }

    void CloseAttachFile() override {
        if (attach_file_ >= 0) {
            (void)close(attach_file_);
            attach_file_ = -1;
        }
    }

    [[nodiscard]] bool Kill(std::string *) override { return true; }

    [[nodiscard]] drex::agent::TaskIsolationCleanupResult Cleanup() override {
        CloseAttachFile();
        state_->attempts.fetch_add(1);
        if (unblock_) {
            state_->allow_cleanup.store(true);
        }
        if (!state_->allow_cleanup.load()) {
            return drex::agent::TaskIsolationCleanupResult::Failed(
                "injected cleanup failure");
        }
        return drex::agent::TaskIsolationCleanupResult::Complete();
    }

  private:
    int attach_file_{-1};
    RecoverableCleanupState *state_;
    bool unblock_;
};

class RecoverableCleanupIsolator final : public drex::agent::TaskIsolator {
  public:
    explicit RecoverableCleanupIsolator(RecoverableCleanupState *state)
        : state_(state) {}

    [[nodiscard]] drex::agent::TaskIsolationPrepareResult Prepare(
        const drex::agent::TaskIsolationRequest &request) override {
        const int attach_file = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (attach_file < 0) {
            return drex::agent::TaskIsolationPrepareResult::Failure(
                "failed to open test task isolation sink");
        }
        return drex::agent::TaskIsolationPrepareResult::Success(
            std::make_unique<RecoverableCleanupIsolation>(attach_file, state_, request.allocation_id == state_->unblock_on));
    }

  private:
    RecoverableCleanupState *state_;
};

NodeDescriptor MakeInventory() {
    NodeDescriptor node;
    node.node_id = "process-node";
    node.endpoint = "127.0.0.1:8063";
    node.cpu_core_count = 4;
    node.memory_bytes = 64ULL * 1'024ULL;
    drex::resource::ComputeResourceDescriptor cpu;
    cpu.resource_id = "cpu:host";
    cpu.kind = drex::resource::ComputeKind::kCpu;
    cpu.labels["drex.control.cpu-utilization"] = "cpu.max";
    node.compute_resources.push_back(std::move(cpu));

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

void AddTestAccelerator(api::LaunchTaskCommand *launch) {
    auto *accelerator =
        launch->mutable_allocation()->add_compute_resources();
    accelerator->set_resource_id("test-accelerator-0");
    accelerator->set_kind(api::COMPUTE_KIND_CUSTOM);
    accelerator->set_custom_kind("test-accelerator");
    accelerator->set_profile("test-medium");
    accelerator->set_tier(api::COMPUTE_TIER_MEDIUM);
    accelerator->set_compute_units(1);
    accelerator->set_utilization_percent(100);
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
    if (child.mode == "--child-group") {
        int ready[2]{};
        if (pipe(ready) != 0) {
            return 22;
        }
        const pid_t descendant = fork();
        if (descendant < 0) {
            close(ready[0]);
            close(ready[1]);
            return 23;
        }
        if (descendant == 0) {
            close(ready[0]);
            // Real accelerator workloads are multithreaded. A killed main thread
            // can become a zombie while its workers still hold device files.
            constexpr int kWorkers = 32;
            for (int i = 0; i < kWorkers; ++i) {
                std::thread([] {
                    while (true) {
                        pause();
                    }
                }).detach();
            }
            {
                std::ofstream output(std::filesystem::path(child.expected_directory) / "descendant.pid");
                output << getpid();
            }
            const char byte = '1';
            if (write(ready[1], &byte, 1) != 1) {
                _exit(24);
            }
            close(ready[1]);
            while (true) {
                pause();
            }
        }
        close(ready[1]);
        char byte = 0;
        const auto received = read(ready[0], &byte, 1);
        close(ready[0]);
        return received == 1 ? 0 : 25;
    }
    if (child.mode == "--child-check" ||
        child.mode == "--child-check-scheduler") {
        std::error_code error;
        const auto current = std::filesystem::current_path(error);
        const auto expected =
            std::filesystem::canonical(child.expected_directory, error);
        const char *user_environment = std::getenv("DREX_CHILD_TEST");
        const char *scheduler_environment = std::getenv("DREX_SCHED_TEST");
        const bool scheduler_matches =
            child.mode == "--child-check-scheduler"
                ? scheduler_environment != nullptr &&
                      std::string_view(scheduler_environment) == "enabled"
                : scheduler_environment == nullptr;
        return !error && current == expected && user_environment != nullptr &&
                       std::string_view(user_environment) == "enabled" &&
                       scheduler_matches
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

    LocalProcessExecutorOptions options;
    options.workspace_root = workspace;
    options.executable_roots.push_back(self.parent_path());
    options.termination_grace = 200ms;
    options.reap_interval = 5ms;
    options.max_retained_processes = 2;
    options.scheduling_backend = &scheduling_backend;
    options.task_isolator = &task_isolator;
    options.unix_now_ms = [&now_ms]() { return now_ms.load(); };
    options.monotonic_now = [&now_ms]() {
        return std::chrono::steady_clock::time_point(
            std::chrono::milliseconds(now_ms.load()));
    };
    options.exit_observer = [&exits](const ProcessExitEvent &event) {
        exits.Record(event);
        return true;
    };

    bool ok = true;
    {
        LocalProcessExecutor executor(MakeInventory(), std::move(options));
        api::LaunchTaskCommand successful = MakeLaunch(
            {"allocation-success", "task-success", 1,
             now_ms.load() + 10'000, self, workspace, "--child-check"});
        successful.mutable_allocation()->set_cpu_utilization_percent(25);
        const auto first_launch = executor.Launch(successful);
        const auto duplicate_launch = executor.Launch(successful);
        auto changed_utilization = successful;
        changed_utilization.mutable_allocation()->set_cpu_utilization_percent(75);
        ok &= Expect(!executor.Launch(changed_utilization).applied(),
                     "redelivery cannot silently bind an allocation to another CPU utilization");
        ok &= Expect(first_launch.applied() && duplicate_launch.applied(),
                     "launch should start once and accept an idempotent retry");
        ok &= Expect(exits.WaitFor(ProcessExitKind::kSucceeded, 1),
                     "successful child should be reaped and reported");
        ok &= Expect(scheduling_backend.prepare_calls() == 0,
                     "CPU-only work should bypass an accelerator backend");
        now_ms.fetch_add(10'001);
        ok &= Expect(executor.Launch(successful).applied(),
                     "completed allocation retry should stay idempotent after lease expiry");
        std::this_thread::sleep_for(20ms);
        ok &= Expect(exits.size() == 1,
                     "idempotent launch retry must not create a second child");

        api::LaunchTaskCommand scheduled = MakeLaunch(
            {"allocation-scheduled", "task-scheduled", 2,
             now_ms.load() + 10'000, self, workspace,
             "--child-check-scheduler"});
        AddTestAccelerator(&scheduled);
        ok &= Expect(executor.Launch(scheduled).applied() &&
                         exits.WaitFor(ProcessExitKind::kSucceeded, 2) &&
                         scheduling_backend.prepare_calls() == 1,
                     "accelerator work should receive backend launch configuration");

        api::LaunchTaskCommand escaped = MakeLaunch(
            {"allocation-escape", "task-escape", 3,
             now_ms.load() + 10'000, self, "/", "--child-check"});
        ok &= Expect(!executor.Launch(escaped).applied(),
                     "working directory outside workspace root must be rejected");

        const api::LaunchTaskCommand cancelable = MakeLaunch(
            {"allocation-cancel", "task-cancel", 4,
             now_ms.load() + 10'000, self, workspace, "--child-wait"});
        ok &= Expect(executor.Launch(cancelable).applied(),
                     "long-running child should launch");
        api::LaunchTaskCommand conflicting = cancelable;
        conflicting.mutable_process()->set_argv(1, "--child-check");
        ok &= Expect(!executor.Launch(conflicting).applied(),
                     "an allocation ID must not bind to a different process");
        const auto cancellation = MakeCancellation(cancelable);
        api::CancelTaskCommand wrong_cancellation = cancellation;
        wrong_cancellation.set_lease_generation(99);
        ok &= Expect(!executor.Cancel(wrong_cancellation).applied(),
                     "cancellation must match the allocation generation");
        ok &= Expect(executor.Cancel(cancellation).applied() &&
                         executor.Cancel(cancellation).applied(),
                     "cancellation should stop the process group idempotently");
        ok &= Expect(exits.WaitFor(ProcessExitKind::kCanceled, 1),
                     "canceled child should be reaped with cancellation reason");

        api::LaunchTaskCommand runtime_scheduled = MakeLaunch(
            {"allocation-runtime-share", "task-runtime-share", 9,
             now_ms.load() + 10'000, self, workspace, "--child-wait"});
        AddTestAccelerator(&runtime_scheduled);
        scheduling_backend.SetRuntimeTrackingAvailable(false);
        ok &= Expect(executor.Launch(runtime_scheduled).applied(),
                     "post-launch runtime tracking failure must not misreport the child as unstarted");
        api::UpdateTaskComputeShareCommand share_update;
        share_update.set_task_id("task-runtime-share");
        share_update.set_allocation_id("allocation-runtime-share");
        share_update.set_lease_generation(9);
        share_update.set_revision(1);
        share_update.set_resource_id("test-accelerator-0");
        share_update.set_utilization_percent(70);
        ok &= Expect(executor.UpdateComputeShare(share_update).retry_later(),
                     "runtime updates should retry while backend tracking is unavailable");
        scheduling_backend.SetRuntimeTrackingAvailable(true);
        ok &= Expect(scheduling_backend.WaitUntilTracked(
                         "allocation-runtime-share"),
                     "executor should recover runtime tracking in the background");
        const auto tracked = scheduling_backend.tracked_workloads();
        ok &= Expect(
            !tracked.empty() &&
                tracked.back().task_id == "task-runtime-share" &&
                tracked.back().allocation_id == "allocation-runtime-share" &&
                tracked.back().process_id > 0 &&
                tracked.back().compute_resources.size() == 1 &&
                tracked.back().compute_resources.front().resource_id ==
                    "test-accelerator-0",
            "executor should bind the launched process to its scheduling backend allocation");

        ok &= Expect(executor.UpdateComputeShare(share_update).applied() &&
                         executor.UpdateComputeShare(share_update).applied(),
                     "runtime-share update should be idempotent by revision");
        auto recorded_updates = scheduling_backend.runtime_updates();
        ok &= Expect(recorded_updates.size() == 1 &&
                         recorded_updates.front().revision == 1 &&
                         recorded_updates.front().utilization_percent == 70,
                     "idempotent delivery should invoke the backend once");
        api::UpdateTaskComputeShareCommand conflicting_update = share_update;
        conflicting_update.set_utilization_percent(60);
        ok &= Expect(!executor.UpdateComputeShare(conflicting_update).applied(),
                     "one revision must not bind to conflicting share values");
        api::UpdateTaskComputeShareCommand stale_update = share_update;
        stale_update.set_revision(0);
        ok &= Expect(!executor.UpdateComputeShare(stale_update).applied(),
                     "runtime-share update should require a positive revision");
        api::UpdateTaskComputeShareCommand wrong_resource = share_update;
        wrong_resource.set_revision(2);
        wrong_resource.set_resource_id("test-accelerator-1");
        ok &= Expect(!executor.UpdateComputeShare(wrong_resource).applied(),
                     "runtime-share update should be fenced to an assigned resource");
        scheduling_backend.SetRuntimeForgetAvailable(false);
        now_ms.fetch_add(10'000);
        api::UpdateTaskComputeShareCommand expired_update = share_update;
        expired_update.set_revision(2);
        ok &= Expect(!executor.UpdateComputeShare(expired_update).applied(),
                     "runtime-share updates must stop at the local lease boundary");
        ok &= Expect(exits.WaitFor(ProcessExitKind::kLeaseExpired, 1),
                     "expired accelerator work should be reaped");
        scheduling_backend.SetRuntimeForgetAvailable(true);
        ok &= Expect(scheduling_backend.WaitUntilForgotten(
                         "allocation-runtime-share"),
                     "runtime tracking cleanup should recover after backend exceptions");

        const api::LaunchTaskCommand leased = MakeLaunch(
            {"allocation-lease", "task-lease", 5, now_ms.load() + 20,
             self, workspace, "--child-wait"});
        ok &= Expect(executor.Launch(leased).applied(),
                     "leased child should launch before its deadline");
        const auto active_leases = executor.ActiveLeases();
        ok &= Expect(active_leases.size() == 1 &&
                         active_leases.front().task_id == "task-lease" &&
                         executor.ApplyLeaseRenewal(active_leases.front(), 100ms),
                     "running lease should be discoverable and accept a Controller renewal");
        now_ms.fetch_add(20);
        std::this_thread::sleep_for(20ms);
        ok &= Expect(executor.Snapshot().running_processes == 1,
                     "renewal should prevent termination at the original deadline");
        now_ms.fetch_add(80);
        ok &= Expect(exits.WaitFor(ProcessExitKind::kLeaseExpired, 2),
                     "executor should kill and reap work at the renewed lease boundary");
        const auto snapshot = executor.Snapshot();
        ok &= Expect(snapshot.running_processes == 0 &&
                         snapshot.retained_processes <= 2,
                     "finished process tombstones should respect their retention bound");
    }
    ok &= Expect(task_isolator.requests.size() == 5 &&
                     task_isolator.requests.front().cpu_core_ids ==
                         std::vector<std::uint32_t>({0}) &&
                     task_isolator.requests.front().cpu_utilization_percent == 25 &&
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
        {"allocation-accelerator", "task-accelerator", 6,
         now_ms.load() + 10'000, self, workspace, "--child-check"});
    AddTestAccelerator(&accelerator_launch);
    ok &= Expect(!restricted.Launch(accelerator_launch).applied(),
                 "executor without a backend must reject accelerator work");

    UnavailableSchedulingBackend unavailable_backend;
    LocalProcessExecutorOptions unavailable_options;
    unavailable_options.workspace_root = workspace;
    unavailable_options.executable_roots.push_back(self.parent_path());
    unavailable_options.unix_now_ms = [&now_ms]() { return now_ms.load(); };
    unavailable_options.task_isolator = &task_isolator;
    unavailable_options.scheduling_backend = &unavailable_backend;
    LocalProcessExecutor unavailable(MakeInventory(),
                                     std::move(unavailable_options));
    const auto unavailable_launch = unavailable.Launch(accelerator_launch);
    ok &= Expect(!unavailable_launch.applied() &&
                     unavailable_launch.retry_later(),
                 "temporary backend failure should keep accelerator work retryable");

    api::LaunchTaskCommand network_launch = MakeLaunch(
        {"allocation-network", "task-network", 7, now_ms.load() + 10'000,
         self, workspace, "--child-check"});
    auto *network = network_launch.mutable_allocation()->mutable_network();
    network->set_channel_id("test-network-0");
    network->set_kind(api::NETWORK_KIND_CUSTOM);
    network->set_custom_kind("test-network");
    network->set_fabric_id("test-fabric");
    network->set_bandwidth_mbps(100);
    ok &= Expect(!restricted.Launch(network_launch).applied(),
                 "executor must reject unenforced network allocations");

    LocalProcessExecutorOptions unhealthy_options;
    unhealthy_options.workspace_root = workspace;
    unhealthy_options.executable_roots.push_back(self.parent_path());
    unhealthy_options.unix_now_ms = [&now_ms]() { return now_ms.load(); };
    unhealthy_options.task_isolator = &task_isolator;
    unhealthy_options.admission_error = []() {
        return "task result outbox requires reconciliation";
    };
    LocalProcessExecutor unhealthy(MakeInventory(),
                                   std::move(unhealthy_options));
    api::LaunchTaskCommand unhealthy_launch = MakeLaunch(
        {"allocation-unhealthy", "task-unhealthy", 8,
         now_ms.load() + 10'000, self, workspace, "--child-check"});
    ok &= Expect(!unhealthy.Launch(unhealthy_launch).applied(),
                 "unhealthy result delivery must block new task admission");

    std::error_code cleanup_error;
    std::filesystem::remove_all(workspace, cleanup_error);
    ok &= Expect(!cleanup_error, "test workspace should be removable");
    return ok;
}

bool TestAcceleratorWithoutCgroup(const std::filesystem::path &self) {
    char directory_template[] = "/tmp/drex-device-process.XXXXXX";
    char *created = mkdtemp(directory_template);
    if (!Expect(created != nullptr, "device test workspace should be created")) {
        return false;
    }
    const std::filesystem::path workspace(created);
    std::atomic<std::int64_t> now_ms{1'700'000'000'000};
    TestSchedulingBackend backend;
    ExitRecorder exits;
    LocalProcessExecutorOptions options;
    options.workspace_root = workspace;
    options.executable_roots.push_back(self.parent_path());
    options.scheduling_backend = &backend;
    options.reap_interval = 5ms;
    options.termination_grace = 500ms;
    options.unix_now_ms = [&now_ms]() { return now_ms.load(); };
    options.monotonic_now = [&now_ms]() {
        return std::chrono::steady_clock::time_point(std::chrono::milliseconds(now_ms.load()));
    };
    options.exit_observer = [&exits](const auto &event) { exits.Record(event); return true; };
    int original_subreaper = 0;
    if (!Expect(prctl(PR_GET_CHILD_SUBREAPER, &original_subreaper) == 0 &&
                    prctl(PR_SET_CHILD_SUBREAPER, 1) == 0,
                "test process should reap its fixture descendants")) {
        std::filesystem::remove_all(workspace);
        return false;
    }
    bool ok = true;
    {
        LocalProcessExecutor executor(MakeInventory(), std::move(options));
        auto launch = MakeLaunch({"device-1", "device-task-1", 1, now_ms.load() + 10'000,
                                  self, workspace, "--child-check-scheduler"});
        ok &= Expect(!executor.Launch(launch).applied(), "CPU work must still require a task isolator");
        launch.mutable_allocation()->clear_cpu_core_ids();
        launch.mutable_allocation()->set_memory_bytes(0);
        ok &= Expect(!executor.Launch(launch).applied(), "empty resource request must not execute");
        AddTestAccelerator(&launch);
        ok &= Expect(executor.Launch(launch).applied() && exits.WaitFor(ProcessExitKind::kSucceeded, 1),
                     "accelerator-only work must launch and complete without a cgroup");
        launch.mutable_allocation()->set_allocation_id("device-group");
        launch.mutable_allocation()->set_task_id("device-task-group");
        launch.mutable_process()->set_argv(1, "--child-group");
        ok &= Expect(executor.Launch(launch).applied() && exits.WaitFor(ProcessExitKind::kSucceeded, 2),
                     "completion must terminate remaining accelerator process-group members");
        pid_t descendant = -1;
        std::ifstream pid_file(workspace / "descendant.pid");
        pid_file >> descendant;
        int descendant_status = 0;
        ok &= Expect(descendant > 1 && waitpid(descendant, &descendant_status, WNOHANG) == descendant &&
                         WIFSIGNALED(descendant_status) && WTERMSIG(descendant_status) == SIGKILL,
                     "descendant must already be dead when the allocation terminal event is reported");
        launch.mutable_allocation()->set_allocation_id("device-2");
        launch.mutable_allocation()->set_task_id("device-task-2");
        launch.mutable_process()->set_argv(1, "--child-wait");
        ok &= Expect(executor.Launch(launch).applied() && executor.Cancel(MakeCancellation(launch)).applied() &&
                         exits.WaitFor(ProcessExitKind::kCanceled, 1),
                     "accelerator-only cancellation must reap the process group");
        launch.mutable_allocation()->set_allocation_id("device-3");
        launch.mutable_allocation()->set_task_id("device-task-3");
        ok &= Expect(executor.Launch(launch).applied(), "accelerator lease fixture should launch");
        now_ms.fetch_add(10'000);
        ok &= Expect(exits.WaitFor(ProcessExitKind::kLeaseExpired, 1), "accelerator-only lease expiry must kill the workload");
        launch.mutable_allocation()->set_allocation_id("device-4");
        launch.mutable_allocation()->set_task_id("device-task-4");
        launch.mutable_allocation()->mutable_lease()->set_expires_at_unix_ms(now_ms.load() + 10'000);
        ok &= Expect(executor.Launch(launch).applied(), "accelerator shutdown fixture should launch");
    }
    ok &= Expect(exits.WaitFor(ProcessExitKind::kAgentShutdown, 1), "Agent shutdown must reap accelerator-only work");
    ok &= Expect(prctl(PR_SET_CHILD_SUBREAPER, original_subreaper) == 0,
                 "test subreaper setting should be restored");
    std::filesystem::remove_all(workspace);
    return ok;
}

bool TestCancelDuringHistoryEviction(const std::filesystem::path &self) {
    RecoverableCleanupState state;
    state.unblock_on = "a";
    RecoverableCleanupIsolator isolator(&state);
    LocalProcessExecutorOptions options;
    options.workspace_root = self.parent_path();
    options.executable_roots.push_back(self.parent_path());
    options.max_retained_processes = 1;
    options.reap_interval = 5ms;
    options.task_isolator = &isolator;
    options.unix_now_ms = [] { return 0; };
    LocalProcessExecutor executor(MakeInventory(), std::move(options));
    const auto first = MakeLaunch({"a", "first", 1, 10'000, self, self.parent_path(), "--child-wait"});
    auto second = MakeLaunch({"b", "second", 2, 10'000, self, self.parent_path(), "--child-check"});
    second.mutable_allocation()->set_cpu_core_ids(0, 1);
    bool ok = Expect(executor.Launch(first).applied() && executor.Launch(second).applied(), "launch two children");
    // Hold B's cleanup until A exits. The same reaper pass completes A,
    // completes B and evicts A before the cancellation waiter can wake.
    const auto limit = std::chrono::steady_clock::now() + 3s;
    while (state.attempts.load() == 0 && std::chrono::steady_clock::now() < limit) {
        std::this_thread::sleep_for(5ms);
    }
    ok &= Expect(state.attempts.load() != 0, "second child must be waiting for cleanup");
    ok &= Expect(executor.Cancel(MakeCancellation(first)).applied(), "evicted completion must satisfy cancellation");
    state.allow_cleanup.store(true);
    ok &= Expect(executor.Snapshot().retained_processes <= 1 && executor.Cancel(MakeCancellation(first)).applied(),
                 "history stays bounded and cancellation is idempotent");
    return ok;
}

bool TestCleanupFailureBlocksAdmission(const std::filesystem::path &self) {
    char directory_template[] = "/tmp/drex-process-cleanup.XXXXXX";
    char *created_directory = mkdtemp(directory_template);
    if (!Expect(created_directory != nullptr,
                "cleanup test workspace should be created")) {
        return false;
    }
    const std::filesystem::path workspace = created_directory;
    std::int64_t now_ms = 1'700'000'000'000;
    RecoverableCleanupState cleanup_state;
    RecoverableCleanupIsolator task_isolator(&cleanup_state);
    TestSchedulingBackend scheduling_backend;
    ExitRecorder exits;

    LocalProcessExecutorOptions options;
    options.workspace_root = workspace;
    options.executable_roots.push_back(self.parent_path());
    options.termination_grace = 200ms;
    options.reap_interval = 5ms;
    options.task_isolator = &task_isolator;
    options.scheduling_backend = &scheduling_backend;
    options.unix_now_ms = [now_ms]() { return now_ms; };
    options.exit_observer = [&exits](const ProcessExitEvent &event) {
        exits.Record(event);
        return true;
    };

    bool ok = true;
    {
        LocalProcessExecutor executor(MakeInventory(), std::move(options));
        const api::LaunchTaskCommand blocked = MakeLaunch(
            {"allocation-cleanup-blocked", "task-cleanup-blocked", 10,
             now_ms + 10'000, self, workspace, "--child-check"});
        ok &= Expect(executor.Launch(blocked).applied(),
                     "cleanup failure fixture should launch");
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (cleanup_state.attempts.load() == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(5ms);
        }
        ok &= Expect(cleanup_state.attempts.load() > 0 && exits.size() == 0,
                     "cleanup failure must retain the terminal event");
        ok &= Expect(!executor.Cancel(MakeCancellation(blocked)).applied(),
                     "cancellation must not report success while cleanup is blocked");

        const api::LaunchTaskCommand held = MakeLaunch(
            {"allocation-cleanup-held", "task-cleanup-held", 11,
             now_ms + 10'000, self, workspace, "--child-check"});
        ok &= Expect(!executor.Launch(held).applied(),
                     "unresolved cleanup failure must block new admission");

        cleanup_state.allow_cleanup.store(true);
        ok &= Expect(exits.WaitFor(ProcessExitKind::kSucceeded, 1),
                     "terminal result should be emitted after cleanup recovers");
        ok &= Expect(executor.Launch(held).applied(),
                     "admission should recover after isolation cleanup succeeds");
        ok &= Expect(exits.WaitFor(ProcessExitKind::kSucceeded, 2),
                     "post-recovery workload should complete normally");
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(workspace, cleanup_error);
    ok &= Expect(!cleanup_error,
                 "cleanup test workspace should be removable");
    return ok;
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 3 && (std::string_view(argv[1]) == "--child-group" ||
                      std::string_view(argv[1]) == "--child-check" ||
                      std::string_view(argv[1]) ==
                          "--child-check-scheduler" ||
                      std::string_view(argv[1]) == "--child-wait")) {
        return RunChild({argv[1], argv[2]});
    }
    std::error_code error;
    const std::filesystem::path self =
        std::filesystem::canonical("/proc/self/exe", error);
    const bool ok = Expect(!error, "test executable path should resolve") &&
                    TestLocalProcessLifecycle(self) &&
                    TestAcceleratorWithoutCgroup(self) &&
                    TestCleanupFailureBlocksAdmission(self) && TestCancelDuringHistoryEviction(self);
    if (ok) {
        std::cout << "local_process_executor_test: PASS\n";
        return 0;
    }
    return 1;
}
