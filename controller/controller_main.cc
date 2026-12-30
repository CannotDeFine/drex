#include "controller/compute_relay.h"
#include "controller/controller_service.h"
#include "controller/resource_controller.h"
#include "common/runtime_log.h"
#include "common/rpc_transport.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/flags/usage.h>
#include <absl/log/absl_log.h>
#include <absl/log/initialize.h>

#include <brpc/server.h>

#include <butil/logging.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

ABSL_FLAG(std::string, listen_address, "0.0.0.0:8070", "Controller bRPC listen address.");
ABSL_FLAG(std::string, rpc_transport, "tcp", "Listener transport: tcp or rdma. RDMA also accepts TCP peers.");
ABSL_FLAG(std::int64_t, heartbeat_timeout_ms, 15'000, "Time without a heartbeat before a node becomes stale.");
ABSL_FLAG(std::int64_t, maintenance_interval_ms, 1'000, "Controller lease and node-health sweep interval.");
ABSL_FLAG(bool, verbose_brpc_logs, false,
          "Show informational logs emitted by the bRPC runtime.");

namespace {

constexpr std::string_view kUsage = R"(drex-controller manages one DReX resource pool.

Agents register inventory and pull task commands from this bRPC endpoint.
Clients use the same endpoint to submit and manage remote tasks.
)";

struct MaintenanceLoopOptions {
    std::chrono::milliseconds heartbeat_timeout;
    std::chrono::milliseconds interval;
};

class MaintenanceLoop {
  public:
    MaintenanceLoop(drex::controller::ControllerServiceImpl &service,
                    MaintenanceLoopOptions options)
        : service_(service), heartbeat_timeout_(options.heartbeat_timeout),
          interval_(options.interval), thread_([this]() { Run(); }) {}

    ~MaintenanceLoop() { Stop(); }

    MaintenanceLoop(const MaintenanceLoop &) = delete;
    MaintenanceLoop &operator=(const MaintenanceLoop &) = delete;

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_) {
                return;
            }
            stopped_ = true;
        }
        wakeup_.notify_one();
        if (thread_.joinable()) {
            thread_.join();
        }
    }

  private:
    void Run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!wakeup_.wait_for(lock, interval_, [this]() { return stopped_; })) {
            lock.unlock();
            const auto now = drex::controller::MonotonicClock::now();
            service_.Maintain(now, heartbeat_timeout_);
            lock.lock();
        }
    }

    drex::controller::ControllerServiceImpl &service_;
    std::chrono::milliseconds heartbeat_timeout_;
    std::chrono::milliseconds interval_;
    std::mutex mutex_;
    std::condition_variable wakeup_;
    bool stopped_{false};
    std::thread thread_;
};

bool RunController(const std::string &listen_address, std::chrono::milliseconds heartbeat_timeout,
                   std::chrono::milliseconds maintenance_interval) {
    brpc::ServerOptions options;
    const std::string transport = absl::GetFlag(FLAGS_rpc_transport);
    const auto transport_error = drex::rpc::ConfigureServerTransport(transport, &options);
    if (!transport_error.empty()) {
        std::cerr << transport_error << '\n';
        return false;
    }
    drex::controller::ResourceController controller;
    drex::controller::ControllerServiceImpl service(controller);
    drex::controller::ComputeRelay compute(controller);

    brpc::Server server;
    if (server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) != 0 ||
        server.AddService(&compute, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        std::cerr << "failed to register drex.control.v1.ControllerService\n";
        return false;
    }

    if (server.Start(listen_address.c_str(), &options) != 0) {
        std::cerr << "failed to start drex-controller on " << listen_address << '\n';
        return false;
    }

    MaintenanceLoop maintenance(
        service, {heartbeat_timeout, maintenance_interval});
    ABSL_LOG(INFO) << "server.started listen=" << listen_address << " transport_requested=" << transport;
    if (transport == "rdma") {
        ABSL_LOG(WARNING) << "rpc.rdma_requested actual_transport=unverified tcp_fallback=possible";
    }
    server.RunUntilAskedToQuit();
    ABSL_LOG(INFO) << "server.shutdown_requested";
    maintenance.Stop();
    ABSL_LOG(INFO) << "server.stopped";
    return true;
}

} // namespace

int main(int argc, char **argv) try {
    absl::SetProgramUsageMessage(std::string(kUsage));
    absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();
    [[maybe_unused]] drex::logging::RuntimeLogSession runtime_log("controller");
    logging::SetMinLogLevel(absl::GetFlag(FLAGS_verbose_brpc_logs)
                                ? logging::BLOG_INFO
                                : logging::BLOG_WARNING);

    const std::string listen_address = absl::GetFlag(FLAGS_listen_address);
    const std::int64_t heartbeat_timeout_ms = absl::GetFlag(FLAGS_heartbeat_timeout_ms);
    const std::int64_t maintenance_interval_ms = absl::GetFlag(FLAGS_maintenance_interval_ms);
    if (listen_address.empty()) {
        std::cerr << "--listen_address must not be empty\n";
        return 1;
    }
    if (heartbeat_timeout_ms <= 0 || maintenance_interval_ms <= 0) {
        std::cerr << "--heartbeat_timeout_ms and --maintenance_interval_ms must be positive\n";
        return 1;
    }

    return RunController(listen_address, std::chrono::milliseconds(heartbeat_timeout_ms),
                         std::chrono::milliseconds(maintenance_interval_ms))
               ? 0
               : 1;
} catch (const std::exception &error) {
    std::cerr << "controller_main: " << error.what() << '\n';
    return 1;
} catch (...) {
    std::cerr << "controller_main: unknown exception\n";
    return 1;
}
