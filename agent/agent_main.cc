#include "agent/agent_runtime.h"
#include "agent/controller_client.h"
#include "agent/inventory_collector.h"
#include "agent/providers/linux_cpu_provider.h"
#include "agent/providers/nvidia_gpu_provider.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/log/initialize.h>

#include <pthread.h>

#include <chrono>
#include <csignal>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>

ABSL_FLAG(std::string, controller_address, "127.0.0.1:8070", "Central Controller bRPC address.");
ABSL_FLAG(std::string, node_id, "", "Stable ID of this device node.");
ABSL_FLAG(std::string, advertise_address, "", "Agent endpoint advertised to the Controller as host:port.");
ABSL_FLAG(std::int64_t, heartbeat_interval_ms, 5'000, "Interval between successful heartbeats.");
ABSL_FLAG(std::int64_t, retry_interval_ms, 1'000, "Delay before retrying a failed Controller call.");
ABSL_FLAG(std::int32_t, rpc_timeout_ms, 3'000, "Timeout for each Controller RPC.");
ABSL_FLAG(std::string, cpu_profile, "linux-cpu", "Resource profile assigned to the host CPU.");
ABSL_FLAG(std::string, gpu_profile, "nvidia-gpu", "Resource profile assigned to NVIDIA GPUs.");

namespace {

bool BlockTerminationSignals(sigset_t *signals) {
    if (signals == nullptr || sigemptyset(signals) != 0 || sigaddset(signals, SIGINT) != 0 ||
        sigaddset(signals, SIGTERM) != 0) {
        return false;
    }
    return pthread_sigmask(SIG_BLOCK, signals, nullptr) == 0;
}

bool RunAgent(const sigset_t &signals) {
    const std::string node_id = absl::GetFlag(FLAGS_node_id);
    const std::string advertise_address = absl::GetFlag(FLAGS_advertise_address);

    drex::agent::InventoryCollector collector(node_id, advertise_address);
    drex::agent::LinuxCpuProviderOptions cpu_options;
    cpu_options.profile = absl::GetFlag(FLAGS_cpu_profile);
    collector.AddProvider(std::make_unique<drex::agent::LinuxCpuProvider>(std::move(cpu_options)),
                          drex::agent::ProviderFailurePolicy::kRequired);
    drex::agent::NvidiaGpuProviderOptions gpu_options;
    gpu_options.profile = absl::GetFlag(FLAGS_gpu_profile);
    collector.AddProvider(std::make_unique<drex::agent::NvidiaGpuProvider>(std::move(gpu_options)),
                          drex::agent::ProviderFailurePolicy::kOptional);

    drex::agent::InventoryCollectionResult inventory = collector.Collect();
    if (!inventory.ok()) {
        std::cerr << "failed to collect node inventory: " << inventory.error << '\n';
        return false;
    }
    for (const auto &warning : inventory.warnings) {
        std::cerr << "warning: " << warning << '\n';
    }

    drex::agent::BrpcControllerClientOptions client_options;
    client_options.controller_address = absl::GetFlag(FLAGS_controller_address);
    client_options.timeout_ms = absl::GetFlag(FLAGS_rpc_timeout_ms);
    drex::agent::BrpcControllerClient client(std::move(client_options));
    if (!client.ready()) {
        std::cerr << "failed to initialize Controller client: " << client.initialization_error() << '\n';
        return false;
    }

    const std::string instance_id = drex::agent::GenerateAgentInstanceId();
    drex::agent::AgentSession session(std::move(*inventory.node), instance_id, client);
    const drex::agent::AgentStepResult initial = session.Step();
    if (!initial.call.ok()) {
        std::cerr << "initial registration failed; retrying in background: " << initial.call.message << '\n';
    }

    drex::agent::AgentRuntimeOptions runtime_options;
    runtime_options.heartbeat_interval = std::chrono::milliseconds(absl::GetFlag(FLAGS_heartbeat_interval_ms));
    runtime_options.retry_interval = std::chrono::milliseconds(absl::GetFlag(FLAGS_retry_interval_ms));
    drex::agent::AgentRuntime runtime(session, runtime_options);
    if (!runtime.Start()) {
        std::cerr << "failed to start Agent runtime; heartbeat and retry intervals must be positive\n";
        return false;
    }

    std::cout << "drex-agent node " << node_id << " connected to "
              << absl::GetFlag(FLAGS_controller_address) << " using bRPC"
              << " (instance " << instance_id << ")\n";
    int received_signal = 0;
    if (sigwait(&signals, &received_signal) != 0) {
        std::cerr << "failed while waiting for a termination signal\n";
        runtime.Stop();
        return false;
    }
    runtime.Stop();
    return true;
}

} // namespace

int main(int argc, char **argv) {
    absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();

    if (absl::GetFlag(FLAGS_node_id).empty()) {
        std::cerr << "--node_id must not be empty\n";
        return 1;
    }
    if (absl::GetFlag(FLAGS_advertise_address).empty()) {
        std::cerr << "--advertise_address must not be empty\n";
        return 1;
    }
    if (absl::GetFlag(FLAGS_controller_address).empty()) {
        std::cerr << "--controller_address must not be empty\n";
        return 1;
    }
    if (absl::GetFlag(FLAGS_heartbeat_interval_ms) <= 0 || absl::GetFlag(FLAGS_retry_interval_ms) <= 0 ||
        absl::GetFlag(FLAGS_rpc_timeout_ms) <= 0) {
        std::cerr << "heartbeat, retry, and RPC timeout values must be positive\n";
        return 1;
    }

    sigset_t signals{};
    if (!BlockTerminationSignals(&signals)) {
        std::cerr << "failed to install Agent termination handling\n";
        return 1;
    }
    return RunAgent(signals) ? 0 : 1;
}
