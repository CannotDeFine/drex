#include "agent/agent_runtime.h"
#include "agent/agent_service.h"
#include "application/pool_demo/executor.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/log/initialize.h>
#include <brpc/server.h>

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>

ABSL_FLAG(std::string, controller_address, "", "Private pool address.");
ABSL_FLAG(std::string, listen_address, "", "Local status address.");
ABSL_FLAG(std::string, profile, "", "Demo role: v100, a100, cuda, dpu.");

namespace {
using namespace std::chrono_literals;

drex::resource::NodeDescriptor Inventory(const std::string &profile, const drex::compute::Backend &backend) {
    if (profile != "v100" && profile != "a100" && profile != "cuda" && profile != "dpu") {
        throw std::invalid_argument("unknown demo profile");
    }
    drex::resource::NodeDescriptor node;
    node.node_id = "demo-" + profile;
    node.endpoint = absl::GetFlag(FLAGS_listen_address);
    node.accepts_tasks = true;
    node.cpu_core_count = 2;
    node.memory_bytes = 64U << 20U;
    auto &resource = node.compute_resources.emplace_back();
    resource.kind = profile == "dpu" ? drex::resource::ComputeKind::kDpu : drex::resource::ComputeKind::kGpu;
    resource.profile = node.node_id;
    resource.labels["drex.runtime"] = "pool-demo";
    resource.labels["drex.control.backend"] = "drex-native";
    resource.labels["drex.control.policy"] = "weighted-service";
    resource.labels["drex.control.timer"] = backend.TimingSource();
    resource.labels["drex.control.granularity"] = "batch";
    resource.labels["drex.control.preemptive"] = "false";
    resource.labels["drex.control.share"] = "weighted";
    resource.labels["drex.control.work_conserving"] = "true";
    resource.labels["hardware_backed"] = profile == "cuda" ? "true" : "false";
    if (resource.kind == drex::resource::ComputeKind::kGpu) {
        resource.labels["drex.demo.gemm_side"] = std::to_string(drex::demo::ProductSide(backend));
    }
    if (profile == "cuda") {
        resource.model = backend.Model();
        resource.resource_id = "gpu:" + backend.GpuUuid();
        resource.labels["uuid"] = backend.GpuUuid();
    } else {
        resource.model = "CPU simulation: " + profile;
        resource.resource_id = "sim-" + profile;
        resource.labels["simulated"] = "true";
    }
    return node;
}

void Run(const std::string &program) {
    const auto address = absl::GetFlag(FLAGS_controller_address);
    const auto profile = absl::GetFlag(FLAGS_profile);
    if (address.rfind("127.0.0.1:", 0) != 0 || absl::GetFlag(FLAGS_listen_address).rfind("127.0.0.1:", 0) != 0) {
        throw std::invalid_argument("benchmark Agents require a private loopback pool");
    }
    auto backend = drex::compute::MakeBackend(profile == "cuda" ? "gpu" : "cpu");
    const auto node = Inventory(profile, *backend);
    drex::demo::Executor executor(node, *backend, program);
    drex::agent::BrpcControllerClient client({address});
    const auto instance = drex::agent::GenerateAgentInstanceId();
    drex::agent::AgentSession session(node, instance, client);
    drex::agent::AgentRuntime heartbeat(session);
    drex::agent::AgentServiceImpl status(heartbeat, []() {
        drex::agent::AgentWorkloadStatus info;
        info.accepts_tasks = true;
        return info;
    });
    brpc::Server server;
    brpc::ServerOptions options;
    options.has_builtin_services = false;
    if (server.AddService(&status, brpc::SERVER_DOESNT_OWN_SERVICE) != 0 ||
        server.Start(node.endpoint.c_str(), &options) != 0) {
        throw std::runtime_error("cannot start status service");
    }
    const auto registered = session.Step();
    if (!registered.call.ok()) {
        throw std::runtime_error(registered.call.message);
    }
    drex::agent::NodeCommandProcessor processor({node.node_id, instance, 4, 100}, client, executor);
    drex::agent::NodeCommandRuntime commands(processor);
    if (!heartbeat.Start() || !commands.Start()) {
        throw std::runtime_error("cannot start demo Agent");
    }
    std::cerr << "demo.ready " << node.node_id << '\n';
    auto sample = std::chrono::steady_clock::now();
    while (!brpc::IsAskedToQuit()) {
        if (!executor.RunBatch()) {
            std::this_thread::sleep_for(5ms);
        } else {
            std::this_thread::yield();
        }
        if (std::chrono::steady_clock::now() >= sample) {
            std::cout << executor.Sample() << '\n'
                      << std::flush;
            sample = std::chrono::steady_clock::now() + 100ms;
        }
    }
    server.Stop(0);
    server.Join();
}
} // namespace

int main(int argc, char **argv) {
    try {
        absl::ParseCommandLine(argc, argv);
        absl::InitializeLog();
        Run(std::filesystem::canonical(argv[0]).string());
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "demo Agent: " << error.what() << '\n';
        return 1;
    }
}
