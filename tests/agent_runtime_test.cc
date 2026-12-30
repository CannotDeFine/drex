#include "agent/agent_runtime.h"
#include "agent/agent_service.h"
#include "agent/controller_client.h"
#include "agent/scheduling/scheduling_backend.h"
#include "agent/scheduling/scheduling_backend_health.h"
#include "controller/controller_service.h"

#include "common/control_limits.h"

#include "drex/control/v1/controller.pb.h"
#include "drex/agent/v1/agent.pb.h"

#include <brpc/channel.h>
#include <brpc/controller.h>
#include <brpc/closure_guard.h>
#include <brpc/server.h>

#include <chrono>
#include <cstdint>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace api = ::drex::control::v1;
using namespace std::chrono_literals;
using drex::agent::AgentHeartbeat;
using drex::agent::AgentRuntime;
using drex::agent::AgentRuntimeOptions;
using drex::agent::AgentServiceImpl;
using drex::agent::AgentSession;
using drex::agent::AgentStepKind;
using drex::agent::BrpcControllerClient;
using drex::agent::BrpcControllerClientOptions;
using drex::agent::ControllerCallResult;
using drex::agent::ControllerClient;
using drex::agent::NodeCommandAcknowledgement;
using drex::agent::NodeCommandPollRequest;
using drex::agent::NodeCommandPollResult;
using drex::agent::SchedulingBackend;
using drex::agent::SchedulingBackendHealthMonitor;
using drex::agent::SchedulingBackendHealthMonitorOptions;
using drex::agent::SchedulingPreparationResult;
using drex::agent::TaskStateReport;
using drex::controller::ControllerServiceClock;
using drex::controller::ControllerServiceImpl;
using drex::controller::NodeHealth;
using drex::controller::ResourceController;
using drex::controller::TimePoint;
using drex::resource::ComputeKind;
using drex::resource::ComputeResourceDescriptor;
using drex::resource::ComputeTier;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.substr(value.size() - suffix.size()) == suffix;
}

NodeDescriptor MakeNode(std::string node_id, std::string endpoint, std::string resource_id) {
    NodeDescriptor node;
    node.node_id = std::move(node_id);
    node.endpoint = std::move(endpoint);
    node.accepts_tasks = true;
    node.cpu_core_count = 8;
    node.memory_bytes = 64ULL * 1'024ULL;

    ComputeResourceDescriptor gpu;
    gpu.resource_id = std::move(resource_id);
    gpu.kind = ComputeKind::kGpu;
    gpu.vendor = "NVIDIA";
    gpu.model = "simulated-gpu";
    gpu.profile = "gpu-medium";
    gpu.tier = ComputeTier::kMedium;
    gpu.capacity.memory_bytes = 16ULL * 1'024ULL;
    gpu.capacity.compute_units = 80;
    gpu.capacity.utilization_percent = 100;
    node.compute_resources.push_back(std::move(gpu));
    return node;
}

NodeDescriptor MakeCpuNode(std::string node_id, std::string endpoint) {
    NodeDescriptor node;
    node.node_id = std::move(node_id);
    node.endpoint = std::move(endpoint);
    node.accepts_tasks = true;
    node.cpu_core_count = 4;
    node.memory_bytes = 64ULL * 1'024ULL;
    return node;
}

class ScriptedControllerClient final : public ControllerClient {
  public:
    ControllerCallResult RegisterNode(const NodeDescriptor &node, const std::string &,
                                      std::uint64_t heartbeat_generation,
                                      const drex::agent::AgentAdmissionStatus &admission) override {
        registration_generations.push_back(heartbeat_generation);
        registration_admission.push_back(admission.accepts_tasks);
        registration_health_errors.push_back(admission.health_error);
        (void)node;
        return Next(&registration_results);
    }

    ControllerCallResult Heartbeat(const AgentHeartbeat &heartbeat) override {
        heartbeat_generations.push_back(heartbeat.generation);
        heartbeat_admission.push_back(heartbeat.admission.accepts_tasks);
        heartbeat_health_errors.push_back(heartbeat.admission.health_error);
        return Next(&heartbeat_results);
    }

    NodeCommandPollResult PollNodeCommands(const NodeCommandPollRequest &) override {
        return {ControllerCallResult::Success(), {}};
    }

    ControllerCallResult AckNodeCommand(
        const NodeCommandAcknowledgement &) override {
        return ControllerCallResult::Success();
    }

    ControllerCallResult ReportTaskState(const TaskStateReport &) override {
        return ControllerCallResult::Success();
    }

    drex::agent::LeaseRenewalResult RenewLease(
        const drex::agent::LeaseRenewalRequest &) override {
        return {ControllerCallResult::Success(), 1, 30s};
    }

    std::deque<ControllerCallResult> registration_results;
    std::deque<ControllerCallResult> heartbeat_results;
    std::vector<std::uint64_t> registration_generations;
    std::vector<bool> registration_admission;
    std::vector<std::string> registration_health_errors;
    std::vector<std::uint64_t> heartbeat_generations;
    std::vector<bool> heartbeat_admission;
    std::vector<std::string> heartbeat_health_errors;

  private:
    static ControllerCallResult Next(std::deque<ControllerCallResult> *results) {
        if (results->empty()) {
            return ControllerCallResult::Success();
        }
        ControllerCallResult result = std::move(results->front());
        results->pop_front();
        return result;
    }
};

class MutableSchedulingBackend final : public SchedulingBackend {
  public:
    [[nodiscard]] std::string_view Name() const override {
        return "mutable-scheduling";
    }

    SchedulingPreparationResult Prepare(
        const drex::agent::ValidatedSchedulingRequest &) const override {
        return SchedulingPreparationResult::Failure("not used by this test");
    }

    void SetError(std::string error) {
        std::lock_guard<std::mutex> lock(mutex_);
        error_ = std::move(error);
    }

  protected:
    [[nodiscard]] std::string ProbeReadiness() override {
        std::lock_guard<std::mutex> lock(mutex_);
        return error_;
    }

  private:
    mutable std::mutex mutex_;
    std::string error_;
};

bool WaitForSchedulingHealth(SchedulingBackendHealthMonitor *monitor,
                             bool ready, std::uint64_t after_generation) {
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    while (std::chrono::steady_clock::now() < deadline) {
        const auto snapshot = monitor->Snapshot();
        if (snapshot.generation > after_generation &&
            snapshot.ready == ready) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return false;
}

bool TestSessionRetriesAndControllerRestart() {
    ScriptedControllerClient client;
    client.registration_results.push_back(ControllerCallResult::Success());
    client.registration_results.push_back(ControllerCallResult::Success());
    client.heartbeat_results.push_back(ControllerCallResult::Success());
    client.heartbeat_results.push_back(ControllerCallResult::Failure(111, "transport unavailable"));
    client.heartbeat_results.push_back(
        ControllerCallResult::Failure(api::ERROR_CODE_NOT_FOUND, "controller state was restarted"));

    AgentSession session(MakeNode("node-a", "127.0.0.1:8063", "gpu-a"), "instance-a", client);
    bool ok = true;
    ok &= Expect(session.Step().kind == AgentStepKind::kRegistered && session.registered(),
                 "first successful step should register the device node");
    ok &= Expect(session.Step().kind == AgentStepKind::kHeartbeatSent &&
                     session.heartbeat_generation() == 2,
                 "successful heartbeat should advance the session generation");
    ok &= Expect(session.Step().kind == AgentStepKind::kRetry && session.registered() &&
                     session.heartbeat_generation() == 2,
                 "transport failure should retry the same next generation without dropping registration");
    ok &= Expect(session.Step().kind == AgentStepKind::kRetry && !session.registered(),
                 "not-found response should detect lost Controller state");
    ok &= Expect(session.Step().kind == AgentStepKind::kRegistered && session.registered(),
                 "Agent should re-register after Controller state loss");
    ok &= Expect(client.heartbeat_generations == std::vector<std::uint64_t>({2, 3, 3}),
                 "failed heartbeat generation should be retried rather than skipped");
    ok &= Expect(client.registration_generations == std::vector<std::uint64_t>({1, 2}),
                 "re-registration should continue from the last acknowledged heartbeat generation");
    return ok;
}

bool TestSessionReconcilesAdmissionChanges() {
    ScriptedControllerClient client;
    bool accepts_tasks = true;
    AgentSession session(
        MakeCpuNode("admission-node", "127.0.0.1:8063"),
        "admission-instance", client,
        [&accepts_tasks]() {
            return drex::agent::AgentAdmissionStatus{accepts_tasks, {}};
        });

    bool ok = Expect(session.Step().kind == AgentStepKind::kRegistered,
                     "admission session should register initially");
    accepts_tasks = false;
    ok &= Expect(session.Step().kind == AgentStepKind::kHeartbeatSent,
                 "admission change should be published by heartbeat");
    ok &= Expect(client.registration_admission == std::vector<bool>({true}) &&
                     client.heartbeat_generations == std::vector<std::uint64_t>({2}),
                 "dynamic admission must not mutate inventory registration");
    return ok;
}

bool TestSessionBoundsAdmissionDiagnostic() {
    ScriptedControllerClient client;
    AgentSession session(
        MakeCpuNode("bounded-admission-node", "127.0.0.1:8063"),
        "bounded-admission-instance", client, []() {
            return drex::agent::AgentAdmissionStatus{
                false,
                std::string(
                    drex::control_limits::kMaximumDiagnosticBytes + 1'024,
                    'x')};
        });

    const auto registration = session.Step();
    constexpr std::string_view marker = "... [truncated]";
    return Expect(
        registration.kind == AgentStepKind::kRegistered &&
            client.registration_health_errors.size() == 1 &&
            client.registration_health_errors.front().size() ==
                drex::control_limits::kMaximumDiagnosticBytes &&
            EndsWith(client.registration_health_errors.front(), marker),
        "Agent registration should bound locally produced health diagnostics");
}

bool TestSchedulingHealthControlsAgentAdmission() {
    MutableSchedulingBackend backend;
    backend.SetError("scheduling backend is unavailable");
    SchedulingBackendHealthMonitorOptions health_options;
    health_options.check_interval = 10ms;
    SchedulingBackendHealthMonitor monitor(backend, health_options);
    if (!Expect(monitor.Start(),
                "scheduling health monitor should publish initial readiness")) {
        return false;
    }

    const auto admission = [&monitor]() {
        const auto health = monitor.Snapshot();
        return drex::agent::AgentAdmissionStatus{health.ready, health.error};
    };
    ScriptedControllerClient client;
    AgentSession session(
        MakeNode("scheduled-node", "127.0.0.1:8063", "gpu-scheduled"),
        "scheduled-instance", client, admission);
    bool ok = Expect(
        session.Step().kind == AgentStepKind::kRegistered &&
            client.registration_admission == std::vector<bool>({false}) &&
            client.registration_health_errors == std::vector<std::string>({"scheduling backend is unavailable"}),
        "Agent should register as draining when its scheduler is offline at startup");

    const auto unavailable_at_start = monitor.Snapshot();
    backend.SetError({});
    ok &= Expect(WaitForSchedulingHealth(&monitor, true,
                                         unavailable_at_start.generation),
                 "background scheduling probe should publish cold-start recovery");
    ok &= Expect(session.Step().kind == AgentStepKind::kHeartbeatSent &&
                     client.heartbeat_admission ==
                         std::vector<bool>({true}),
                 "Agent heartbeat should open admission after cold-start recovery");

    const auto ready = monitor.Snapshot();
    backend.SetError("scheduling backend is unavailable");
    ok &= Expect(WaitForSchedulingHealth(&monitor, false, ready.generation),
                 "background scheduling probe should publish a runtime outage");
    ok &= Expect(session.Step().kind == AgentStepKind::kHeartbeatSent &&
                     client.heartbeat_admission ==
                         std::vector<bool>({true, false}) &&
                     client.heartbeat_health_errors ==
                         std::vector<std::string>({{}, "scheduling backend is unavailable"}),
                 "Agent heartbeat should drain the node after a runtime outage");

    AgentRuntime runtime(session);
    AgentServiceImpl service(runtime, [&monitor]() {
        const auto health = monitor.Snapshot();
        return drex::agent::AgentWorkloadStatus{
            health.ready, health.error, 0, 0, 0};
    });
    ::drex::agent::v1::GetStatusRequest request;
    ::drex::agent::v1::GetStatusResponse response;
    brpc::Controller rpc;
    const auto status_started = std::chrono::steady_clock::now();
    service.GetStatus(&rpc, &request, &response, nullptr);
    const auto status_elapsed =
        std::chrono::steady_clock::now() - status_started;
    ok &= Expect(!response.accepts_tasks() &&
                     response.workload_health_error() ==
                         "scheduling backend is unavailable" &&
                     status_elapsed < 100ms,
                 "Agent status should return cached scheduling health promptly");

    const auto unavailable = monitor.Snapshot();
    backend.SetError({});
    ok &= Expect(WaitForSchedulingHealth(&monitor, true,
                                         unavailable.generation),
                 "background scheduling probe should publish recovery");
    ok &= Expect(session.Step().kind == AgentStepKind::kHeartbeatSent &&
                     client.heartbeat_admission ==
                         std::vector<bool>({true, false, true}),
                 "Agent heartbeat should reopen admission after recovery");
    monitor.Stop();
    return ok;
}

bool TestRuntimePreservesMutableObserverState() {
    ScriptedControllerClient client;
    AgentSession session(
        MakeNode("observer-node", "127.0.0.1:8063", "gpu-observer"),
        "observer-instance", client);
    std::mutex observer_mutex;
    std::condition_variable observer_wakeup;
    std::vector<int> observed_counts;
    AgentRuntimeOptions options;
    options.heartbeat_interval = 1ms;
    options.retry_interval = 1ms;
    AgentRuntime runtime(
        session, options,
        [count = 0, &observer_mutex, &observer_wakeup,
         &observed_counts](const auto &) mutable {
            std::lock_guard<std::mutex> lock(observer_mutex);
            observed_counts.push_back(++count);
            observer_wakeup.notify_one();
        });
    if (!Expect(runtime.Start(), "observer runtime should start")) {
        return false;
    }
    {
        std::unique_lock<std::mutex> lock(observer_mutex);
        observer_wakeup.wait_for(lock, 1s,
                                 [&]() { return observed_counts.size() >= 2; });
    }
    runtime.Stop();
    return Expect(observed_counts.size() >= 2 && observed_counts[0] == 1 &&
                      observed_counts[1] == 2,
                  "runtime should not reset mutable observer state between steps");
}

bool TestRuntimeStatusAndReachableAgentService() {
    ScriptedControllerClient client;
    client.registration_results.push_back(ControllerCallResult::Failure(111, "Controller unavailable"));
    client.registration_results.push_back(ControllerCallResult::Success());
    AgentSession session(MakeNode("status-node", "127.0.0.1:8063", "gpu-status"),
                         "status-instance", client);

    std::mutex observer_mutex;
    std::condition_variable observer_wakeup;
    bool saw_retry = false;
    bool saw_registration = false;
    AgentRuntimeOptions runtime_options;
    runtime_options.heartbeat_interval = 100ms;
    runtime_options.retry_interval = 500ms;
    AgentRuntime runtime(session, runtime_options, [&](const auto &result) {
        {
            std::lock_guard<std::mutex> lock(observer_mutex);
            saw_retry = saw_retry || result.kind == AgentStepKind::kRetry;
            saw_registration = saw_registration || result.kind == AgentStepKind::kRegistered;
        }
        observer_wakeup.notify_one();
    });
    if (!Expect(runtime.Start(), "Agent runtime should start with valid intervals")) {
        return false;
    }

    bool ok = true;
    {
        std::unique_lock<std::mutex> lock(observer_mutex);
        ok &= Expect(observer_wakeup.wait_for(lock, 1s, [&]() { return saw_retry; }),
                     "runtime should publish the initial registration failure");
    }
    const auto retrying = runtime.Snapshot();
    ok &= Expect(retrying.connection_state == drex::agent::AgentConnectionState::kRetrying &&
                     retrying.last_error_code == 111 && retrying.last_error == "Controller unavailable",
                 "status snapshot should retain the current Controller failure");
    {
        std::unique_lock<std::mutex> lock(observer_mutex);
        ok &= Expect(observer_wakeup.wait_for(lock, 1s, [&]() { return saw_registration; }),
                     "runtime should publish successful re-registration");
    }

    AgentServiceImpl service(runtime, []() {
        return drex::agent::AgentWorkloadStatus{
            false, "one task result requires reconciliation", 2, 1};
    });
    brpc::Server server;
    ok &= Expect(server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) == 0,
                 "Agent status service should register with bRPC");
    brpc::ServerOptions server_options;
    ok &= Expect(server.Start("127.0.0.1", brpc::PortRange(40'001, 45'000), &server_options) == 0,
                 "Agent status endpoint should listen on an available port");
    if (ok) {
        brpc::ChannelOptions channel_options;
        channel_options.protocol = "baidu_std";
        channel_options.timeout_ms = 5'000;
        brpc::Channel channel;
        const std::string target = "127.0.0.1:" + std::to_string(server.listen_address().port);
        ok &= Expect(channel.Init(target.c_str(), "", &channel_options) == 0,
                     "Agent status client should connect to the advertised endpoint");
        if (ok) {
            ::drex::agent::v1::AgentService_Stub stub(&channel);
            ::drex::agent::v1::GetStatusRequest request;
            ::drex::agent::v1::GetStatusResponse response;
            brpc::Controller rpc;
            stub.GetStatus(&rpc, &request, &response, nullptr);
            ok &= Expect(!rpc.Failed() && response.node_id() == "status-node" &&
                             response.agent_instance_id() == "status-instance" &&
                             response.connection_state() == ::drex::agent::v1::CONNECTION_STATE_REGISTERED &&
                             response.last_error().empty() &&
                             !response.accepts_tasks() &&
                             response.pending_task_results() == 2 &&
                             response.rejected_task_results() == 1 &&
                             response.workload_health_error() ==
                                 "one task result requires reconciliation",
                         "advertised Agent endpoint should return connection and workload health");
        }
    }

    server.Stop(0);
    server.Join();
    runtime.Stop();
    ok &= Expect(runtime.Snapshot().connection_state == drex::agent::AgentConnectionState::kStopped,
                 "stopped runtime should expose a stopped connection state");
    return ok;
}

ControllerServiceClock MakeClock(TimePoint *monotonic_now, std::int64_t *unix_now_ms) {
    ControllerServiceClock clock;
    clock.monotonic_now = [monotonic_now]() { return *monotonic_now; };
    clock.unix_now_ms = [unix_now_ms]() { return *unix_now_ms; };
    return clock;
}

class LegacyRegistrationService final : public api::ControllerService {
  public:
    bool saw_drained_registration{false};

    void RegisterNode(google::protobuf::RpcController *, const api::RegisterNodeRequest *request,
                      api::RegisterNodeResponse *response, google::protobuf::Closure *done) override {
        brpc::ClosureGuard guard(done);
        saw_drained_registration = !request->node().accepts_tasks() &&
                                   !request->runtime_status().accepts_tasks();
        response->mutable_node()->mutable_node()->set_node_id(request->node().node_id());
        // Simulates a legacy Controller's domain conversion discarding new fields.
    }
};

bool TestLegacyControllerRejectsDeviceModel() {
    LegacyRegistrationService service;
    brpc::Server server;
    if (server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) != 0 ||
        server.Start("127.0.0.1", brpc::PortRange(30'001, 40'000), nullptr) != 0) {
        return Expect(false, "legacy Controller fixture should start");
    }
    BrpcControllerClientOptions options;
    options.controller_address = "127.0.0.1:" + std::to_string(server.listen_address().port);
    BrpcControllerClient client(options);
    auto node = MakeNode("new-agent", "127.0.0.1:8063", "gpu-0");
    node.execution_model_version = 1;
    const auto result = client.RegisterNode(node, "new-agent-instance", 1,
                                            {true, {}, {{"gpu-0", true, {}}}});
    const bool ok = Expect(!result.ok() && result.error_code == api::ERROR_CODE_FAILED_PRECONDITION &&
                               service.saw_drained_registration,
                           "old Controllers must not receive work-admitting registration from device-aware Agents");
    server.Stop(0);
    server.Join();
    return ok;
}

bool TestTwoDeviceAgentsUseOneController() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(controller, MakeClock(&monotonic_now, &unix_now_ms));

    brpc::Server server;
    if (!Expect(server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) == 0,
                "central Controller should register its bRPC service")) {
        return false;
    }
    brpc::ServerOptions server_options;
    if (!Expect(server.Start("127.0.0.1", brpc::PortRange(30'001, 40'000), &server_options) == 0,
                "central Controller should start on an available loopback port")) {
        return false;
    }

    BrpcControllerClientOptions options;
    options.controller_address = "127.0.0.1:" + std::to_string(server.listen_address().port);
    options.timeout_ms = 5'000;
    BrpcControllerClient first_client(options);
    BrpcControllerClient second_client(options);
    bool ok = Expect(first_client.ready() && second_client.ready(),
                     "both device Agents should connect to the same Controller address");
    if (ok) {
        auto independent = MakeNode("independent", "10.0.0.13:8063", "gpu-c");
        independent.execution_model_version = 1;
        independent.cpu_core_count = 0;
        independent.memory_bytes = 0;
        drex::agent::AgentAdmissionStatus admission{true, {}, {{"gpu-c", true, {}}}};
        AgentSession device_session(independent, "independent-agent", first_client,
                                    [&admission]() { return admission; });
        auto step = device_session.Step();
        auto node = controller.GetNode("independent");
        ok &= Expect(step.kind == AgentStepKind::kRegistered && node &&
                         !node->descriptor.accepts_tasks,
                     "device model registration remains drained until compatibility handshake completes");
        step = device_session.Step();
        node = controller.GetNode("independent");
        ok &= Expect(step.kind == AgentStepKind::kHeartbeatSent && node &&
                         node->descriptor.accepts_tasks &&
                         node->device_status.front().accepts_tasks,
                     "device status should round-trip over bRPC after handshake");
        admission.device_status.front() = {"gpu-c", false, "backend unavailable"};
        step = device_session.Step();
        node = controller.GetNode("independent");
        ok &= Expect(step.kind == AgentStepKind::kHeartbeatSent && node &&
                         !node->device_status.front().accepts_tasks,
                     "device heartbeat updates must reach Controller without changing inventory");
        AgentSession first(MakeNode("device-node-a", "10.0.0.11:8063", "gpu-a"),
                           "device-agent-a", first_client);
        AgentSession second(MakeNode("device-node-b", "10.0.0.12:8063", "gpu-b"),
                            "device-agent-b", second_client);
        ok &= Expect(first.Step().kind == AgentStepKind::kRegistered &&
                         second.Step().kind == AgentStepKind::kRegistered,
                     "two independent device Agents should register with one central Controller");

        const auto first_node = controller.GetNode("device-node-a");
        const auto second_node = controller.GetNode("device-node-b");
        ok &= Expect(first_node.has_value() && second_node.has_value() &&
                         first_node->agent_instance_id == "device-agent-a" &&
                         second_node->agent_instance_id == "device-agent-b",
                     "Controller should retain separate ownership and inventory for every device node");

        monotonic_now += 100ms;
        unix_now_ms += 100;
        ok &= Expect(first.Step().kind == AgentStepKind::kHeartbeatSent,
                     "first device Agent should heartbeat independently");
        ok &= Expect(controller.MarkStaleNodes(monotonic_now, 50ms) == 2,
                     "only the silent device node should become stale");
        const auto healthy = controller.GetNode("device-node-a");
        const auto stale = controller.GetNode("device-node-b");
        ok &= Expect(healthy.has_value() && healthy->health == NodeHealth::kHealthy &&
                         stale.has_value() && stale->health == NodeHealth::kStale,
                     "one Agent heartbeat must not refresh another device node");
    }

    server.Stop(0);
    server.Join();
    return ok;
}

bool TestTaskStateReportingOverBrpc() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(
        controller, MakeClock(&monotonic_now, &unix_now_ms));

    bool ok = true;
    const NodeDescriptor node =
        MakeCpuNode("report-node", "127.0.0.1:8063");
    ok &= Expect(controller
                     .RegisterNode(node, "report-agent", 1, monotonic_now)
                     .ok(),
                 "CPU-only report node should register");

    drex::controller::TaskSpec task;
    task.task_id = "reported-task";
    task.process.argv = {"/bin/true"};
    task.process.working_directory = "/tmp";
    task.cpu_core_count = 1;
    task.memory_bytes = 1'024;
    ok &= Expect(controller.SubmitTask(task).ok(),
                 "CPU-only report task should be submitted");
    const auto allocation =
        controller.Allocate(task.task_id, 30s, monotonic_now);
    ok &= Expect(allocation.status.ok() && allocation.allocation.has_value(),
                 "CPU-only report task should be allocated");
    if (!ok || !allocation.allocation) {
        return false;
    }

    brpc::Server server;
    ok &= Expect(server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) ==
                     0,
                 "task-state Controller service should register with bRPC");
    brpc::ServerOptions server_options;
    ok &= Expect(server.Start("127.0.0.1", brpc::PortRange(50'001, 55'000),
                              &server_options) == 0,
                 "task-state Controller should listen on loopback");
    if (ok) {
        BrpcControllerClientOptions options;
        options.controller_address =
            "127.0.0.1:" + std::to_string(server.listen_address().port);
        options.timeout_ms = 5'000;
        BrpcControllerClient client(options);
        ok &= Expect(client.ready(),
                     "task-state Agent client should initialize");

        const std::uint64_t generation =
            allocation.allocation->lease.generation;
        const auto renewal = client.RenewLease(
            {task.task_id, generation, 40s});
        ok &= Expect(renewal.call.ok() &&
                         renewal.lease_generation == generation &&
                         renewal.remaining_duration == 40s,
                     "Agent client should renew and receive a relative lease deadline");
        const auto stale = client.ReportTaskState(
            {task.task_id, generation + 1, api::TASK_STATE_RUNNING,
             "stale generation"});
        ok &= Expect(!stale.ok() &&
                         stale.error_code ==
                             api::ERROR_CODE_FAILED_PRECONDITION,
                     "task-state client should preserve Controller errors");

        TaskStateReport running{task.task_id, generation,
                                api::TASK_STATE_RUNNING,
                                "CPU process started"};
        ok &= Expect(client.ReportTaskState(running).ok(),
                     "Agent should report a running CPU task");
        const auto running_task = controller.GetTask(task.task_id);
        ok &= Expect(running_task.has_value() &&
                         running_task->state ==
                             drex::controller::TaskState::kRunning,
                     "Controller should apply the running report");

        TaskStateReport succeeded = running;
        succeeded.state = api::TASK_STATE_SUCCEEDED;
        succeeded.message = "CPU process exited successfully";
        ok &= Expect(client.ReportTaskState(succeeded).ok() &&
                         client.ReportTaskState(succeeded).ok(),
                     "terminal task-state reports should be idempotent");
        const auto completed_task = controller.GetTask(task.task_id);
        const auto released_node = controller.GetNode(node.node_id);
        ok &= Expect(completed_task.has_value() &&
                         completed_task->state ==
                             drex::controller::TaskState::kSucceeded &&
                         !completed_task->allocation.has_value() &&
                         released_node.has_value() &&
                         released_node->used_cpu_core_count == 0,
                     "successful report should release CPU allocation once");
    }

    server.Stop(0);
    server.Join();
    return ok;
}

} // namespace

int main() {
    const bool ok =
        TestSessionRetriesAndControllerRestart() &&
        TestSessionReconcilesAdmissionChanges() &&
        TestSessionBoundsAdmissionDiagnostic() &&
        TestSchedulingHealthControlsAgentAdmission() &&
        TestRuntimePreservesMutableObserverState() &&
        TestRuntimeStatusAndReachableAgentService() &&
        TestLegacyControllerRejectsDeviceModel() &&
        TestTwoDeviceAgentsUseOneController() && TestTaskStateReportingOverBrpc();
    if (ok) {
        std::cout << "agent_runtime_test: PASS\n";
        return 0;
    }
    return 1;
}
