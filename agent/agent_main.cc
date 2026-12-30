#include "agent/agent_runtime.h"
#include "agent/agent_service.h"
#include "agent/cgroup_v2_task_isolator.h"
#include "agent/controller_client.h"
#include "agent/execution_inventory.h"
#include "agent/inventory_collector.h"
#include "agent/local_process_executor.h"
#include "agent/node_command_runtime.h"
#include "agent/providers/linux_cpu_provider.h"
#include "agent/providers/nvidia_gpu_provider.h"
#include "agent/scheduling/scheduling_backend_factory.h"
#include "agent/scheduling/scheduling_backend_health.h"
#include "agent/task_result_outbox.h"
#include "agent/task_lease_runtime.h"
#include "common/control_limits.h"
#include "common/runtime_log.h"
#include "common/rpc_transport.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/flags/usage.h>
#include <absl/log/absl_log.h>
#include <absl/log/initialize.h>

#include <brpc/server.h>

#include <butil/logging.h>

#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

ABSL_FLAG(std::string, controller_address, "127.0.0.1:8070", "Central Controller bRPC address.");
ABSL_FLAG(std::string, rpc_transport, "tcp", "Outbound Controller transport request: tcp or rdma; TCP fallback is possible.");
ABSL_FLAG(std::string, listen_transport, "tcp", "Local Agent listener transport: tcp or rdma, independent of the Controller channel.");
ABSL_FLAG(std::string, node_id, "", "Stable ID of this device node.");
ABSL_FLAG(std::string, listen_address, "0.0.0.0:8063", "Local address for the Agent bRPC service.");
ABSL_FLAG(std::string, advertise_address, "", "Agent endpoint advertised to the Controller as host:port.");
ABSL_FLAG(std::int64_t, heartbeat_interval_ms, 5'000, "Interval between successful heartbeats.");
ABSL_FLAG(std::int64_t, retry_interval_ms, 1'000, "Delay before retrying a failed Controller call.");
ABSL_FLAG(std::int32_t, rpc_timeout_ms, 3'000, "Timeout for each Controller RPC.");
ABSL_FLAG(std::string, cpu_profile, "linux-cpu", "Resource profile assigned to the host CPU.");
ABSL_FLAG(std::string, gpu_profile, "nvidia-gpu", "Resource profile assigned to NVIDIA GPUs.");
ABSL_FLAG(bool, enable_task_execution, false,
          "Enable the opt-in task execution loop.");
ABSL_FLAG(std::string, scheduling_backend, "none",
          "Accelerator scheduling backend: none or xsched-cuda-up.");
ABSL_FLAG(std::string, xsched_library_directory, "",
          "Absolute directory containing the XSched CUDA interception libraries.");
ABSL_FLAG(std::string, xsched_server_address, "127.0.0.1:50000",
          "Node-local XSched xserver HTTP address.");
ABSL_FLAG(std::int32_t, xsched_probe_timeout_ms, 1'000,
          "Timeout for the XSched xserver readiness probe.");
ABSL_FLAG(std::int64_t, xsched_up_timeslice_us, 5'000,
          "Node-wide XSched UP scheduling timeslice in microseconds.");
ABSL_FLAG(std::int64_t, xsched_health_check_interval_ms, 1'000,
          "Interval between background XSched readiness checks.");
ABSL_FLAG(std::string, workspace_root, "",
          "Absolute root containing task working directories.");
ABSL_FLAG(std::string, executable_root, "",
          "Absolute root containing task executables.");
ABSL_FLAG(std::string, state_directory, "",
          "Absolute directory for durable Agent task results.");
ABSL_FLAG(std::string, cgroup_root, "",
          "Delegated cgroup v2 root enabling CPU execution; omit for GPU-only execution.");
ABSL_FLAG(std::int64_t, task_pids_limit, 256,
          "Maximum processes allowed in each task cgroup.");
ABSL_FLAG(std::int64_t, command_poll_timeout_ms, 1'000,
          "Maximum duration of each Controller command long poll.");
ABSL_FLAG(std::int64_t, process_termination_grace_ms, 1'000,
          "Grace period before canceled processes receive SIGKILL.");
ABSL_FLAG(std::int64_t, lease_check_interval_ms, 1'000,
          "Interval between running-task lease checks.");
ABSL_FLAG(std::int64_t, lease_renew_before_ms, 10'000,
          "Renew a running task lease when this duration remains.");
ABSL_FLAG(std::int64_t, lease_renewal_duration_ms, 30'000,
          "Lease duration requested by the Agent renewer.");
ABSL_FLAG(bool, verbose_brpc_logs, false,
          "Show informational logs emitted by the bRPC runtime.");

namespace {

constexpr std::string_view kUsage = R"(drex-agent runs on one DReX device node.

The Agent publishes local resources, pulls task commands from the Controller,
and optionally enables the trusted-environment execution path.
)";

bool BlockTerminationSignals(sigset_t *signals) {
    if (signals == nullptr || sigemptyset(signals) != 0 || sigaddset(signals, SIGINT) != 0 ||
        sigaddset(signals, SIGTERM) != 0) {
        return false;
    }
    return pthread_sigmask(SIG_BLOCK, signals, nullptr) == 0;
}

void AppendHealthError(std::string_view error, std::string *combined) {
    if (error.empty()) {
        return;
    }
    if (!combined->empty()) {
        combined->append("; ");
    }
    combined->append(error);
    *combined = drex::control_limits::BoundDiagnostic(*combined);
}

bool RunAgent(const sigset_t &signals) {
    const std::string node_id = absl::GetFlag(FLAGS_node_id);
    const std::string listen_address = absl::GetFlag(FLAGS_listen_address);
    const std::string advertise_address = absl::GetFlag(FLAGS_advertise_address);
    brpc::ServerOptions server_options;
    const auto transport_error = drex::rpc::ConfigureServerTransport(absl::GetFlag(FLAGS_listen_transport), &server_options);
    if (!transport_error.empty()) {
        std::cerr << transport_error << '\n';
        return false;
    }
    drex::agent::BrpcControllerClientOptions client_options;
    client_options.controller_address = absl::GetFlag(FLAGS_controller_address);
    client_options.timeout_ms = absl::GetFlag(FLAGS_rpc_timeout_ms);
    client_options.rpc_transport = absl::GetFlag(FLAGS_rpc_transport);
    drex::agent::BrpcControllerClient client(client_options);
    if (!client.ready()) {
        std::cerr << "failed to initialize Controller client: " << client.initialization_error() << '\n';
        return false;
    }

    drex::agent::SchedulingBackendConfiguration scheduling_configuration;
    scheduling_configuration.backend =
        absl::GetFlag(FLAGS_scheduling_backend);
    scheduling_configuration.xsched_library_directory =
        absl::GetFlag(FLAGS_xsched_library_directory);
    scheduling_configuration.xsched_server_address =
        absl::GetFlag(FLAGS_xsched_server_address);
    scheduling_configuration.xsched_probe_timeout_ms =
        absl::GetFlag(FLAGS_xsched_probe_timeout_ms);
    scheduling_configuration.xsched_up_timeslice_us =
        absl::GetFlag(FLAGS_xsched_up_timeslice_us);
    auto scheduling = drex::agent::BuildSchedulingBackend(
        scheduling_configuration);
    if (!scheduling.ok()) {
        std::cerr << scheduling.error << '\n';
        return false;
    }

    std::unique_ptr<drex::agent::CgroupV2TaskIsolator> task_isolator;
    if (absl::GetFlag(FLAGS_enable_task_execution) &&
        !absl::GetFlag(FLAGS_cgroup_root).empty()) {
        drex::agent::CgroupV2TaskIsolatorOptions isolation_options;
        isolation_options.root = absl::GetFlag(FLAGS_cgroup_root);
        isolation_options.pids_limit = static_cast<std::uint32_t>(
            absl::GetFlag(FLAGS_task_pids_limit));
        auto isolation = drex::agent::CgroupV2TaskIsolator::Create(
            std::move(isolation_options));
        if (!isolation.ok()) {
            std::cerr << "failed to initialize cgroup v2 task isolation: "
                      << isolation.error << '\n';
            if (!scheduling.enables_gpu_execution) {
                return false;
            }
        }
        task_isolator = std::move(isolation.isolator);
    }

    drex::agent::InventoryCollector collector(node_id, advertise_address);
    drex::agent::LinuxCpuProviderOptions cpu_options;
    cpu_options.profile = absl::GetFlag(FLAGS_cpu_profile);
    collector.AddProvider(std::make_unique<drex::agent::LinuxCpuProvider>(std::move(cpu_options)),
                          drex::agent::ProviderFailurePolicy::kRequired);
    if (!absl::GetFlag(FLAGS_enable_task_execution) ||
        scheduling.enables_gpu_execution) {
        drex::agent::NvidiaGpuProviderOptions gpu_options;
        gpu_options.profile = absl::GetFlag(FLAGS_gpu_profile);
        collector.AddProvider(std::make_unique<drex::agent::NvidiaGpuProvider>(std::move(gpu_options)),
                              scheduling.enables_gpu_execution && !task_isolator
                                  ? drex::agent::ProviderFailurePolicy::kRequired
                                  : drex::agent::ProviderFailurePolicy::kOptional);
    }

    drex::agent::InventoryCollectionResult inventory = collector.Collect();
    if (!inventory.ok() || !inventory.node) {
        std::cerr << "failed to collect node inventory: " << inventory.error << '\n';
        return false;
    }
    for (const auto &warning : inventory.warnings) {
        ABSL_LOG(WARNING) << "inventory.warning reason=" << warning;
    }

    drex::agent::ExecutionInventoryOptions execution_inventory_options;
    execution_inventory_options.execution_enabled =
        absl::GetFlag(FLAGS_enable_task_execution);
    if (scheduling.backend != nullptr) {
        execution_inventory_options.accelerator_control =
            scheduling.backend->Capabilities();
    }
    if (task_isolator != nullptr) {
        execution_inventory_options.delegated_cpu_ids =
            task_isolator->available_cpu_ids();
        execution_inventory_options.delegated_memory_bytes =
            task_isolator->delegated_memory_bytes();
        execution_inventory_options.cpu_utilization_supported =
            task_isolator->supports_cpu_utilization();
    }
    drex::resource::NodeDescriptor node_inventory =
        drex::agent::ConfigureExecutionInventory(
            std::move(*inventory.node), execution_inventory_options);
    if (absl::GetFlag(FLAGS_enable_task_execution) &&
        !node_inventory.accepts_tasks) {
        const std::size_t gpu_count = static_cast<std::size_t>(std::count_if(
            node_inventory.compute_resources.begin(),
            node_inventory.compute_resources.end(), [](const auto &descriptor) {
                return descriptor.kind == drex::resource::ComputeKind::kGpu;
            }));
        if (scheduling.enables_gpu_execution && gpu_count != 1) {
            std::cerr << "XSched CUDA UP backend requires exactly one discovered GPU because its scheduling domain is node-global\n";
        } else {
            std::cerr << "delegated cgroup CPU set contains no discovered online CPU\n";
        }
        return false;
    }
    std::unique_ptr<drex::agent::DurableTaskResultOutbox> result_outbox;
    std::unique_ptr<drex::agent::LocalProcessExecutor> process_executor;
    std::unique_ptr<drex::agent::NodeCommandProcessor> command_processor;
    std::unique_ptr<drex::agent::NodeCommandRuntime> command_runtime;
    std::unique_ptr<drex::agent::TaskLeaseRuntime> lease_runtime;
    std::unique_ptr<drex::agent::SchedulingBackendHealthMonitor>
        scheduling_health_monitor;
    if (scheduling.backend != nullptr) {
        drex::agent::SchedulingBackendHealthMonitorOptions health_options;
        health_options.check_interval = std::chrono::milliseconds(
            absl::GetFlag(FLAGS_xsched_health_check_interval_ms));
        scheduling_health_monitor = std::make_unique<
            drex::agent::SchedulingBackendHealthMonitor>(
            *scheduling.backend, health_options);
        if (!scheduling_health_monitor->Start()) {
            std::cerr << "failed to start scheduling backend health monitor\n";
            return false;
        }
    }
    const bool configured_accepts_tasks = node_inventory.accepts_tasks;
    drex::agent::AgentWorkloadStatusSource workload_status =
        [configured_accepts_tasks, &node_inventory,
         scheduling_health_monitor = scheduling_health_monitor.get(),
         &result_outbox, &process_executor, &lease_runtime]() {
            drex::agent::AgentWorkloadStatus status;
            status.accepts_tasks = configured_accepts_tasks;
            if (!configured_accepts_tasks) {
                AppendHealthError("task execution is disabled",
                                  &status.health_error);
            }
            std::string accelerator_error;
            if (scheduling_health_monitor != nullptr) {
                const auto scheduling =
                    scheduling_health_monitor->Snapshot();
                if (!scheduling.ready) {
                    accelerator_error = scheduling.error.empty()
                                            ? "accelerator backend is unavailable"
                                            : scheduling.error;
                }
            }
            bool cpu_cleanup_blocked = false;
            if (result_outbox) {
                const auto outbox = result_outbox->Snapshot();
                status.accepts_tasks = status.accepts_tasks && outbox.healthy;
                if (!outbox.healthy) {
                    AppendHealthError(outbox.last_error, &status.health_error);
                }
                status.pending_task_results = outbox.pending_results;
                status.rejected_task_results = outbox.rejected_results;
            }
            if (process_executor) {
                const auto executor = process_executor->Snapshot();
                status.active_task_leases = executor.running_processes;
                cpu_cleanup_blocked = executor.isolation_cleanup_blocked;
                if (executor.accelerator_cleanup_blocked) {
                    AppendHealthError("accelerator process-group cleanup is blocked",
                                      &accelerator_error);
                }
            }
            if (lease_runtime) {
                const auto leases = lease_runtime->Snapshot();
                status.active_task_leases = leases.active_leases;
                if (!leases.healthy) {
                    status.accepts_tasks = false;
                    AppendHealthError(leases.last_error,
                                      &status.health_error);
                }
            }
            status.device_status = drex::agent::ComputeExecutionStatus(
                node_inventory, configured_accepts_tasks, cpu_cleanup_blocked,
                accelerator_error);
            status.accepts_tasks = status.accepts_tasks &&
                                   std::any_of(status.device_status.begin(), status.device_status.end(),
                                               [](const auto &device) { return device.accepts_tasks; });
            return status;
        };
    const std::string instance_id = drex::agent::GenerateAgentInstanceId();
    drex::agent::AgentSession session(
        node_inventory, instance_id, client,
        [&workload_status]() {
            const auto status = workload_status();
            return drex::agent::AgentAdmissionStatus{status.accepts_tasks,
                                                     status.health_error,
                                                     status.device_status};
        });
    drex::agent::AgentRuntimeOptions runtime_options;
    runtime_options.heartbeat_interval = std::chrono::milliseconds(absl::GetFlag(FLAGS_heartbeat_interval_ms));
    runtime_options.retry_interval = std::chrono::milliseconds(absl::GetFlag(FLAGS_retry_interval_ms));
    drex::agent::AgentStepObserver observer =
        [node_id, connected = false, last_error = std::string{}](const drex::agent::AgentStepResult &result) mutable {
            if (result.call.ok()) {
                if (!connected) {
                    ABSL_LOG(INFO) << "controller.registered node=" << node_id;
                }
                connected = true;
                last_error.clear();
                return;
            }
            connected = false;
            if (result.call.message != last_error) {
                ABSL_LOG(WARNING) << "controller.retry node=" << node_id
                                  << " error=" << result.call.message;
                last_error = result.call.message;
            }
        };
    drex::agent::AgentRuntime runtime(session, runtime_options, std::move(observer));

    if (absl::GetFlag(FLAGS_enable_task_execution)) {
        drex::agent::TaskResultOutboxOptions outbox_options;
        outbox_options.state_directory =
            std::filesystem::path(absl::GetFlag(FLAGS_state_directory)) /
            "task-results";
        outbox_options.retry_interval =
            std::chrono::milliseconds(absl::GetFlag(FLAGS_retry_interval_ms));
        result_outbox = std::make_unique<drex::agent::DurableTaskResultOutbox>(
            client, std::move(outbox_options));
        if (!result_outbox->Start()) {
            const auto snapshot = result_outbox->Snapshot();
            std::cerr << "failed to start task result outbox: "
                      << snapshot.last_error << '\n';
            return false;
        }

        drex::agent::LocalProcessExecutorOptions executor_options;
        executor_options.workspace_root =
            absl::GetFlag(FLAGS_workspace_root);
        executor_options.executable_roots.emplace_back(
            absl::GetFlag(FLAGS_executable_root));
        executor_options.termination_grace = std::chrono::milliseconds(
            absl::GetFlag(FLAGS_process_termination_grace_ms));
        executor_options.task_isolator = task_isolator.get();
        executor_options.scheduling_backend = scheduling.backend.get();
        executor_options.admission_error =
            [outbox = result_outbox.get(), &lease_runtime]() {
                const auto snapshot = outbox->Snapshot();
                if (!snapshot.healthy) {
                    return snapshot.last_error;
                }
                if (lease_runtime) {
                    const auto leases = lease_runtime->Snapshot();
                    if (!leases.healthy) {
                        return leases.last_error;
                    }
                }
                return std::string{};
            };
        executor_options.exit_observer =
            [outbox = result_outbox.get(), last_error = std::string{}](
                const drex::agent::ProcessExitEvent &event) mutable {
                std::string error;
                if (outbox->Enqueue(event, &error)) {
                    last_error.clear();
                    return true;
                }
                if (error != last_error) {
                    ABSL_LOG(ERROR) << "task_result.persist_failed error=" << error;
                    last_error = std::move(error);
                }
                return false;
            };
        process_executor = std::make_unique<drex::agent::LocalProcessExecutor>(
            node_inventory, std::move(executor_options));

        drex::agent::TaskLeaseRuntimeOptions lease_options;
        lease_options.check_interval = std::chrono::milliseconds(
            absl::GetFlag(FLAGS_lease_check_interval_ms));
        lease_options.renew_before = std::chrono::milliseconds(
            absl::GetFlag(FLAGS_lease_renew_before_ms));
        lease_options.lease_duration = std::chrono::milliseconds(
            absl::GetFlag(FLAGS_lease_renewal_duration_ms));
        lease_runtime = std::make_unique<drex::agent::TaskLeaseRuntime>(
            client, *process_executor, lease_options);

        drex::agent::NodeCommandProcessorOptions processor_options;
        processor_options.node_id = node_id;
        processor_options.agent_instance_id = instance_id;
        processor_options.poll_wait_timeout_ms = static_cast<std::uint32_t>(
            absl::GetFlag(FLAGS_command_poll_timeout_ms));
        command_processor = std::make_unique<drex::agent::NodeCommandProcessor>(
            std::move(processor_options), client, *process_executor);

        drex::agent::NodeCommandRuntimeOptions command_options;
        command_options.retry_interval =
            std::chrono::milliseconds(absl::GetFlag(FLAGS_retry_interval_ms));
        command_runtime = std::make_unique<drex::agent::NodeCommandRuntime>(
            *command_processor, command_options,
            [node_id, last_error = std::string{}](
                const drex::agent::NodeCommandStepResult &result) mutable {
                if (result.call.ok()) {
                    last_error.clear();
                    return;
                }
                if (result.call.message != last_error) {
                    ABSL_LOG(WARNING) << "command.retry node=" << node_id
                                      << " error=" << result.call.message;
                    last_error = result.call.message;
                }
            });
    }

    drex::agent::AgentServiceImpl service(runtime, workload_status);

    brpc::Server server;
    if (server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        std::cerr << "failed to register drex.agent.v1.AgentService\n";
        process_executor.reset();
        if (result_outbox) {
            result_outbox->Stop();
        }
        if (scheduling_health_monitor) {
            scheduling_health_monitor->Stop();
        }
        return false;
    }
    if (server.Start(listen_address.c_str(), &server_options) != 0) {
        std::cerr << "failed to start Agent service on " << listen_address << '\n';
        process_executor.reset();
        if (result_outbox) {
            result_outbox->Stop();
        }
        return false;
    }

    ABSL_LOG(INFO) << "server.started node=" << node_id
                   << " endpoint=" << advertise_address << " controller="
                   << absl::GetFlag(FLAGS_controller_address)
                   << " execution="
                   << (command_runtime ? "enabled" : "disabled")
                   << " scheduler="
                   << (scheduling.backend == nullptr
                           ? "none"
                           : scheduling.backend->Name());
    if (client_options.rpc_transport == "rdma" || absl::GetFlag(FLAGS_listen_transport) == "rdma") {
        ABSL_LOG(WARNING) << "rpc.rdma_requested controller=" << client_options.rpc_transport
                          << " listener=" << absl::GetFlag(FLAGS_listen_transport)
                          << " actual_transport=unverified tcp_fallback=possible";
    }
    if (!runtime.Start()) {
        std::cerr << "failed to start Agent runtime; heartbeat and retry intervals must be positive\n";
        server.Stop(0);
        server.Join();
        process_executor.reset();
        if (result_outbox) {
            result_outbox->Stop();
        }
        return false;
    }
    if (lease_runtime && !lease_runtime->Start()) {
        std::cerr << "failed to start task lease runtime\n";
        runtime.Stop();
        server.Stop(0);
        server.Join();
        process_executor.reset();
        result_outbox->Stop();
        return false;
    }
    if (command_runtime && !command_runtime->Start()) {
        std::cerr << "failed to start task command runtime\n";
        lease_runtime->Stop();
        runtime.Stop();
        server.Stop(0);
        server.Join();
        process_executor.reset();
        result_outbox->Stop();
        return false;
    }

    int received_signal = 0;
    if (sigwait(&signals, &received_signal) != 0) {
        std::cerr << "failed while waiting for a termination signal\n";
        if (command_runtime) {
            command_runtime->Stop();
        }
        if (lease_runtime) {
            lease_runtime->Stop();
        }
        runtime.Stop();
        server.Stop(0);
        server.Join();
        process_executor.reset();
        if (result_outbox) {
            result_outbox->Stop();
        }
        return false;
    }
    ABSL_LOG(INFO) << "server.shutdown_requested node=" << node_id
                   << " signal=" << received_signal;
    if (command_runtime) {
        command_runtime->Stop();
    }
    if (lease_runtime) {
        lease_runtime->Stop();
    }
    runtime.Stop();
    server.Stop(0);
    server.Join();
    process_executor.reset();
    if (result_outbox) {
        result_outbox->Stop();
    }
    if (scheduling_health_monitor) {
        scheduling_health_monitor->Stop();
    }
    ABSL_LOG(INFO) << "server.stopped node=" << node_id;
    return true;
}

} // namespace

int main(int argc, char **argv) {
    absl::SetProgramUsageMessage(std::string(kUsage));
    absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();
    [[maybe_unused]] drex::logging::RuntimeLogSession runtime_log("agent");
    logging::SetMinLogLevel(absl::GetFlag(FLAGS_verbose_brpc_logs)
                                ? logging::BLOG_INFO
                                : logging::BLOG_WARNING);

    if (!drex::control_limits::IsStableIdentifier(
            absl::GetFlag(FLAGS_node_id))) {
        std::cerr << "--node_id must contain 1 to 255 bytes\n";
        return 1;
    }
    if (!drex::control_limits::IsEndpoint(
            absl::GetFlag(FLAGS_advertise_address))) {
        std::cerr << "--advertise_address must contain 1 to 1024 bytes\n";
        return 1;
    }
    if (absl::GetFlag(FLAGS_listen_address).empty()) {
        std::cerr << "--listen_address must not be empty\n";
        return 1;
    }
    if (absl::GetFlag(FLAGS_controller_address).empty()) {
        std::cerr << "--controller_address must not be empty\n";
        return 1;
    }
    if (!drex::control_limits::IsStableIdentifier(
            absl::GetFlag(FLAGS_cpu_profile)) ||
        !drex::control_limits::IsStableIdentifier(
            absl::GetFlag(FLAGS_gpu_profile))) {
        std::cerr << "--cpu_profile and --gpu_profile must contain 1 to 255 "
                     "bytes\n";
        return 1;
    }
    if (absl::GetFlag(FLAGS_heartbeat_interval_ms) <= 0 || absl::GetFlag(FLAGS_retry_interval_ms) <= 0 ||
        absl::GetFlag(FLAGS_rpc_timeout_ms) <= 0 ||
        absl::GetFlag(FLAGS_process_termination_grace_ms) <= 0 ||
        absl::GetFlag(FLAGS_lease_check_interval_ms) <= 0 ||
        absl::GetFlag(FLAGS_lease_renew_before_ms) <= 0 ||
        absl::GetFlag(FLAGS_lease_renewal_duration_ms) <=
            absl::GetFlag(FLAGS_lease_renew_before_ms) ||
        absl::GetFlag(FLAGS_xsched_health_check_interval_ms) <= 0 ||
        absl::GetFlag(FLAGS_xsched_health_check_interval_ms) > 30'000 ||
        absl::GetFlag(FLAGS_command_poll_timeout_ms) < 0 ||
        absl::GetFlag(FLAGS_command_poll_timeout_ms) > 30'000) {
        std::cerr << "runtime intervals must be positive; command poll timeout "
                     "must be between 0 and 30000 ms, and XSched health interval "
                     "must be between 1 and 30000 ms\n";
        return 1;
    }
    if (absl::GetFlag(FLAGS_enable_task_execution)) {
        const std::filesystem::path workspace =
            absl::GetFlag(FLAGS_workspace_root);
        const std::filesystem::path executable =
            absl::GetFlag(FLAGS_executable_root);
        const std::filesystem::path state =
            absl::GetFlag(FLAGS_state_directory);
        const std::filesystem::path cgroup =
            absl::GetFlag(FLAGS_cgroup_root);
        if (!workspace.is_absolute() || !executable.is_absolute() ||
            !state.is_absolute() || (!cgroup.empty() && !cgroup.is_absolute())) {
            std::cerr << "task execution requires absolute --workspace_root, "
                         "--executable_root, --state_directory, and "
                         "optional --cgroup_root paths\n";
            return 1;
        }
        std::error_code filesystem_error;
        const bool workspace_exists =
            std::filesystem::is_directory(workspace, filesystem_error);
        filesystem_error.clear();
        const bool executable_exists =
            std::filesystem::is_directory(executable, filesystem_error);
        filesystem_error.clear();
        const bool cgroup_exists =
            cgroup.empty() || std::filesystem::is_directory(cgroup, filesystem_error);
        if (!workspace_exists || !executable_exists || !cgroup_exists) {
            std::cerr << "--workspace_root, --executable_root, and --cgroup_root "
                         "must be existing directories\n";
            return 1;
        }
        if (cgroup.empty() && absl::GetFlag(FLAGS_scheduling_backend) == "none") {
            std::cerr << "CPU execution requires --cgroup_root; accelerator-only execution requires a scheduling backend\n";
            return 1;
        }
        if (absl::GetFlag(FLAGS_task_pids_limit) <= 0 ||
            absl::GetFlag(FLAGS_task_pids_limit) >
                std::numeric_limits<std::uint32_t>::max()) {
            std::cerr << "--task_pids_limit must be between 1 and UINT32_MAX\n";
            return 1;
        }
    }
    if (!absl::GetFlag(FLAGS_enable_task_execution) &&
        absl::GetFlag(FLAGS_scheduling_backend) != "none") {
        std::cerr << "--scheduling_backend requires --enable_task_execution\n";
        return 1;
    }

    sigset_t signals{};
    if (!BlockTerminationSignals(&signals)) {
        std::cerr << "failed to install Agent termination handling\n";
        return 1;
    }
    return RunAgent(signals) ? 0 : 1;
}
