#include "agent/agent_runtime.h"
#include "agent/agent_service.h"
#include "agent/node_command_runtime.h"
#include "compute/service.h"
#include "compute/target.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/log/initialize.h>
#include <brpc/server.h>
#include <gflags/gflags.h>

#include <atomic>
#include <future>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

ABSL_FLAG(std::string, controller_address, "127.0.0.1:8070", "DReX Controller address.");
ABSL_FLAG(std::string, listen_address, "127.0.0.1:8064", "Local status endpoint of this compute Agent.");
ABSL_FLAG(std::string, node_id, "compute-1", "Unique node ID.");
ABSL_FLAG(std::string, device, "cpu", "cpu, gpu, fpga, npu, dpu, asic or explicit sim-{fpga,npu,dpu,asic}.");
ABSL_FLAG(std::uint32_t, max_sessions, 1, "Concurrent sessions on this device (1 exclusive, 2..8 weighted).");
ABSL_FLAG(std::string, tier, "medium", "Operator-assigned device tier: low, medium or high.");
ABSL_FLAG(std::string, provider, "", "Absolute path to a trusted local DReX compute provider v1 library.");
ABSL_FLAG(std::uint32_t, ordinal, 0, "Zero-based visible CUDA device or provider board ordinal.");
ABSL_FLAG(std::string, expect_uid, "", "Require this CUDA UUID or provider UID before registration.");
ABSL_FLAG(std::string, expect_model, "", "Require this exact device model before registration.");

int main(int argc, char **argv) {
    try {
        absl::ParseCommandLine(argc, argv);
        absl::InitializeLog();
        if (GFLAGS_NAMESPACE::SetCommandLineOption("graceful_quit_on_sigterm", "true").empty()) {
            throw std::runtime_error("cannot enable graceful compute Agent shutdown");
        }
        (void)brpc::IsAskedToQuit(); // Install both handlers before announcing readiness.
        const auto device = absl::GetFlag(FLAGS_device);
        const auto target = drex::compute::Target::Parse(device);
        if (target.simulated && (absl::GetFlag(FLAGS_controller_address).rfind("127.0.0.1:", 0) != 0 ||
                                 absl::GetFlag(FLAGS_listen_address).rfind("127.0.0.1:", 0) != 0)) {
            throw std::invalid_argument("reference backends require a private loopback pool");
        }
        const auto provider = absl::GetFlag(FLAGS_provider);
        const auto ordinal = absl::GetFlag(FLAGS_ordinal);
        auto backend = provider.empty() ? drex::compute::MakeBackend(target.simulated ? "cpu" : device, ordinal)
                                        : drex::compute::LoadProvider(target, provider, ordinal);
        if (const auto expected = absl::GetFlag(FLAGS_expect_uid); !expected.empty()) {
            const auto board = backend->Board();
            if (expected != (board ? board->uid : backend->GpuUuid())) {
                throw std::invalid_argument("unexpected device UID");
            }
        }
        auto node = drex::compute::Inventory({absl::GetFlag(FLAGS_node_id), absl::GetFlag(FLAGS_listen_address),
                                              device, absl::GetFlag(FLAGS_max_sessions),
                                              drex::compute::ParseTier(absl::GetFlag(FLAGS_tier))},
                                             *backend);
        if (const auto model = absl::GetFlag(FLAGS_expect_model);
            !model.empty() && model != node.compute_resources.front().model) {
            throw std::invalid_argument("unexpected device model");
        }
        backend->Prepare();
        drex::agent::BrpcControllerClient client({absl::GetFlag(FLAGS_controller_address)});
        if (!client.ready()) {
            throw std::runtime_error(client.initialization_error());
        }
        drex::compute::Service service(*backend, node, [&client](const drex::agent::TaskStateReport &report) {
            return client.ReportTaskState(report);
        });
        brpc::Channel relay;
        brpc::ChannelOptions channel_options;
        channel_options.max_retry = 0;
        channel_options.timeout_ms = 1'500;
        if (relay.Init(absl::GetFlag(FLAGS_controller_address).c_str(), &channel_options) != 0) {
            throw std::runtime_error("cannot connect to compute relay");
        }
        const auto instance = drex::agent::GenerateAgentInstanceId();
        drex::agent::AgentSession session(node, instance, client);
        drex::agent::AgentRuntime heartbeat(session, {}, [&service](const drex::agent::AgentStepResult &step) {
            if (step.call.error_code == drex::control::v1::ERROR_CODE_NOT_FOUND) {
                service.ForgetRegistration();
            }
        });
        drex::agent::AgentServiceImpl status(heartbeat, [&service]() {
            drex::agent::AgentWorkloadStatus workload;
            workload.accepts_tasks = true;
            workload.active_task_leases = service.ActiveCount();
            return workload;
        });
        brpc::Server server;
        brpc::ServerOptions options;
        options.has_builtin_services = false;
        options.max_concurrency = 4;
        if (server.AddService(&status, brpc::SERVER_DOESNT_OWN_SERVICE) != 0 ||
            server.Start(node.endpoint.c_str(), &options) != 0) {
            throw std::runtime_error("cannot start compute Agent on " + node.endpoint);
        }

        const auto registration = session.Step();
        if (!registration.call.ok()) {
            throw std::runtime_error(registration.call.message);
        }
        drex::agent::NodeCommandProcessor processor({node.node_id, instance, 4, 100}, client, service);
        drex::agent::NodeCommandRuntime commands(processor);
        if (!heartbeat.Start() || !commands.Start()) {
            throw std::runtime_error("cannot start compute Agent runtime");
        }
        std::cerr << "compute.ready " << node.node_id << " " << node.compute_resources.front().model
                  << " " << node.endpoint << '\n';
        drex::compute::v1::PollRequest identity;
        identity.set_node_id(node.node_id);
        identity.set_agent_instance_id(instance);
        // One blocked Wait must not prevent another session from submitting work.
        std::atomic<bool> stop{false};
        std::vector<std::future<void>> pollers;
        const auto poll = [&]() {
            while (!stop && !brpc::IsAskedToQuit()) {
                service.Step(relay, identity);
            }
        };
        try {
            for (std::uint32_t i = 1; i < node.cpu_core_count; ++i) {
                pollers.emplace_back(std::async(std::launch::async, poll));
            }
            poll();
            for (auto &poller : pollers) {
                poller.get();
            }
        } catch (...) {
            stop = true;
            throw;
        }
        commands.Stop();
        heartbeat.Stop();
        server.Stop(0);
        server.Join();
        // No more commands, relay calls or ordinary heartbeats can race the
        // final notification. ForgetRegistration waits out the current slice
        // and destroys every device buffer before another owner can start.
        service.ForgetRegistration();
        if (session.registered()) {
            constexpr auto last = std::numeric_limits<std::uint64_t>::max();
            const auto status = client.Heartbeat({node.node_id, instance, last, {false, "compute Agent stopped"}, true});
            if (!status.ok()) {
                std::cerr << "compute retirement not confirmed; waiting for Controller lease expiry: "
                          << status.message << '\n';
            }
        }
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "compute Agent: " << error.what() << '\n';
        return 1;
    }
}
