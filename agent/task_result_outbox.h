#pragma once

#include "agent/controller_client.h"
#include "agent/local_process_executor.h"

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>

namespace drex::agent {

struct TaskResultOutboxOptions {
    std::filesystem::path state_directory;
    std::chrono::milliseconds retry_interval{1'000};
};

struct TaskResultOutboxSnapshot {
    bool running{false};
    bool healthy{true};
    std::size_t pending_results{0};
    std::size_t rejected_results{0};
    int last_error_code{0};
    std::string last_error;
};

// Retains terminal reports across Agent restarts until the Controller accepts
// or reconciles them. Permanent rejections are quarantined, not silently lost.
// The Controller client is borrowed and must outlive the reporting worker.
class DurableTaskResultOutbox {
  public:
    DurableTaskResultOutbox(ControllerClient &controller_client,
                            TaskResultOutboxOptions options);
    ~DurableTaskResultOutbox();

    DurableTaskResultOutbox(const DurableTaskResultOutbox &) = delete;
    DurableTaskResultOutbox &operator=(const DurableTaskResultOutbox &) = delete;

    // Lock/recover the outbox and start retries; no second owner is allowed.
    // Handle Start failure before admitting work. Snapshot.healthy reflects
    // quarantined rejections; inspect last_error separately for storage/RPC errors.
    [[nodiscard]] bool Start();
    // Join reporting without deleting unacknowledged durable records.
    void Stop();

    // True means the result is durable on local storage, not remotely accepted.
    // False leaves the executor responsible for retrying delivery.
    [[nodiscard]] bool Enqueue(const ProcessExitEvent &event,
                               std::string *error = nullptr);
    [[nodiscard]] TaskResultOutboxSnapshot Snapshot() const;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drex::agent
