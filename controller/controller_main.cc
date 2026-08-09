#include "controller/controller_service.h"
#include "controller/resource_controller.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/log/initialize.h>

#include <brpc/server.h>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

ABSL_FLAG(std::string, listen_address, "0.0.0.0:8070", "Controller bRPC listen address.");
ABSL_FLAG(std::int64_t, heartbeat_timeout_ms, 15'000, "Time without a heartbeat before a node becomes stale.");
ABSL_FLAG(std::int64_t, maintenance_interval_ms, 1'000, "Controller lease and node-health sweep interval.");

namespace {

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
    drex::controller::ResourceController controller;
    drex::controller::ControllerServiceImpl service(controller);

    brpc::Server server;
    if (server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        std::cerr << "failed to register drex.control.v1.ControllerService\n";
        return false;
    }

    brpc::ServerOptions options;
    if (server.Start(listen_address.c_str(), &options) != 0) {
        std::cerr << "failed to start drex-controller on " << listen_address << '\n';
        return false;
    }

    MaintenanceLoop maintenance(
        service, {heartbeat_timeout, maintenance_interval});
    std::cout << "drex-controller listening on " << listen_address << " using bRPC\n";
    server.RunUntilAskedToQuit();
    maintenance.Stop();
    return true;
}

} // namespace

int main(int argc, char **argv) {
    absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();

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
}
