#include "agent/agent_runtime.h"
#include "agent/agent_service.h"
#include "agent/node_command_runtime.h"
#include "compute/direct_service.h"
#include "compute/operator_registry.h"
#include "compute/progress_reporter.h"
#include "compute/service.h"
#include "compute/target.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/log/initialize.h>
#include <brpc/channel.h>
#include <brpc/server.h>
#include <gflags/gflags.h>

#include <atomic>
#include <future>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

ABSL_FLAG(std::string, controller_address, "127.0.0.1:8070", "DReX Controller address.");
ABSL_FLAG(std::string, listen_address, "127.0.0.1:8064", "Local status endpoint of this compute Agent.");
ABSL_FLAG(std::string, direct_address, "",
          "HOST:PORT where clients can reach --listen_address to exchange data without the Controller. Empty: relay only.");
ABSL_FLAG(std::string, node_id, "compute-1", "Unique node ID.");
ABSL_FLAG(std::string, device, "cpu", "cpu, gpu, fpga, npu, dpu, asic, sim-{fpga,npu,dpu,asic} or [sim-]custom:NAME.");
ABSL_FLAG(std::uint32_t, max_sessions, 1, "Concurrent sessions on this device (1 exclusive, 2..8 weighted).");
ABSL_FLAG(std::string, tier, "medium", "Operator-assigned device tier: low, medium or high.");
ABSL_FLAG(std::string, provider, "", "Absolute path to a trusted local DReX compute provider v1 library.");
ABSL_FLAG(std::vector<std::string>, operators, {},
          "Absolute paths to trusted operator libraries. They drive the device when it has no compute provider.");
ABSL_FLAG(std::uint32_t, ordinal, 0, "Zero-based visible CUDA device or provider board ordinal.");
ABSL_FLAG(std::string, expect_uid, "", "Require this CUDA UUID or provider UID before registration.");
ABSL_FLAG(std::string, expect_model, "", "Require this exact device model before registration.");

namespace {
// Built-in kinds keep their own backends. Anything else needs a library
// that drives it: a compute provider, or operators alone.
std::unique_ptr<drex::compute::Backend> OpenDevice(const drex::compute::Target &target, const std::string &provider,
                                                   const std::vector<std::string> &libraries, std::uint32_t ordinal) {
    using drex::compute::Kind;
    if (!provider.empty()) {
        return drex::compute::LoadProvider(target, provider, ordinal);
    }
    const bool builtin = target.kind == Kind::kCpu || target.kind == Kind::kGpu;
    if (builtin || (target.simulated && target.kind != Kind::kCustom)) {
        return drex::compute::MakeBackend(target.simulated ? "cpu" : target.Name(), ordinal);
    }
    if (libraries.empty()) {
        throw std::invalid_argument("no hardware backend for " + target.Name() + "; add --provider or --operators");
    }
    return drex::compute::OperatorRegistry::MakeDevice(target, libraries.front(), ordinal);
}

bool IsLoopback(const std::string &address) { return address.rfind("127.0.0.1:", 0) == 0; }

void CheckDirectAddress(const std::string &address) {
    const auto colon = address.rfind(':');
    if (colon == 0 || colon == std::string::npos || colon + 1 == address.size()) {
        throw std::invalid_argument("--direct_address must be HOST:PORT");
    }
    // A wildcard is somewhere to listen, not somewhere to connect to.
    const auto host = address.substr(0, colon);
    if (host == "0.0.0.0" || host == "[::]") {
        throw std::invalid_argument("--direct_address must name a host that clients can reach, not " + host);
    }
}
} // namespace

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
        const auto direct_address = absl::GetFlag(FLAGS_direct_address);
        if (!direct_address.empty()) {
            CheckDirectAddress(direct_address);
        }
        if (target.simulated && (!IsLoopback(absl::GetFlag(FLAGS_controller_address)) ||
                                 !IsLoopback(absl::GetFlag(FLAGS_listen_address)) ||
                                 (!direct_address.empty() && !IsLoopback(direct_address)))) {
            throw std::invalid_argument("reference backends require a private loopback pool");
        }
        const auto provider = absl::GetFlag(FLAGS_provider);
        const auto ordinal = absl::GetFlag(FLAGS_ordinal);
        const auto libraries = absl::GetFlag(FLAGS_operators);
        auto backend = OpenDevice(target, provider, libraries, ordinal);
        if (const auto expected = absl::GetFlag(FLAGS_expect_uid); !expected.empty()) {
            const auto board = backend->Board();
            if (expected != (board ? board->uid : backend->GpuUuid())) {
                throw std::invalid_argument("unexpected device UID");
            }
        }
        const drex::compute::AgentOptions options{absl::GetFlag(FLAGS_node_id), absl::GetFlag(FLAGS_listen_address),
                                                  device, absl::GetFlag(FLAGS_max_sessions),
                                                  drex::compute::ParseTier(absl::GetFlag(FLAGS_tier)),
                                                  direct_address};
        // Check the identity before running anything on the device.
        const auto identity = drex::compute::Inventory(options, *backend);
        if (const auto model = absl::GetFlag(FLAGS_expect_model);
            !model.empty() && model != identity.compute_resources.front().model) {
            throw std::invalid_argument("unexpected device model");
        }
        backend->Prepare();
        drex::compute::OperatorRegistry operators(*backend, target.Name(), ordinal);
        for (const auto &library : libraries) {
            operators.Load(library);
        }
        const auto node = drex::compute::Inventory(options, *backend, &operators);
        drex::agent::BrpcControllerClient client({absl::GetFlag(FLAGS_controller_address)});
        if (!client.ready()) {
            throw std::runtime_error(client.initialization_error());
        }
        const auto report_state = [&client](const drex::agent::TaskStateReport &report) {
            return client.ReportTaskState(report);
        };
        drex::compute::Service service(*backend, node, report_state, &operators);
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
        drex::compute::v1::PollRequest caller;
        caller.set_node_id(node.node_id);
        caller.set_agent_instance_id(instance);
        bool reporting = true;
        drex::compute::ProgressReporter progress(caller, [&](const drex::compute::v1::ProgressReport &report) {
            drex::compute::v1::ComputeService_Stub stub(&relay);
            std::optional<drex::compute::v1::ProgressAck> ack{std::in_place};
            brpc::Controller rpc;
            stub.ReportProgress(&rpc, &report, &*ack, nullptr);
            if (rpc.Failed()) {
                ack.reset();
            }
            if (reporting != ack.has_value()) {
                reporting = ack.has_value();
                std::cerr << (reporting ? "compute progress reports resumed"
                                        : "compute progress not reported, its counters stay low: " + rpc.ErrorText())
                          << '\n';
            }
            return ack;
        });
        drex::compute::DirectService direct(service, progress, node.node_id, node.cpu_core_count);
        brpc::Server server;
        brpc::ServerOptions server_options;
        server_options.has_builtin_services = false;
        server_options.max_concurrency = 4;
        if (!direct_address.empty()) {
            // Bounds the memory that waiting requests can hold.
            server_options.max_concurrency += 2 * static_cast<int>(node.cpu_core_count);
            if (server.AddService(&direct, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
                throw std::runtime_error("cannot serve compute data directly");
            }
        }
        if (server.AddService(&status, brpc::SERVER_DOESNT_OWN_SERVICE) != 0 ||
            server.Start(node.endpoint.c_str(), &server_options) != 0) {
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
        // One blocked Wait must not prevent another session from submitting work.
        std::atomic<bool> stop{false};
        std::vector<std::future<void>> pollers;
        const auto poll = [&]() {
            while (!stop && !brpc::IsAskedToQuit()) {
                service.Step(relay, caller);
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
        // Ends direct operations at their next step instead of waiting for
        // all of their work. Nothing can launch a new session any more.
        service.ForgetRegistration();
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
