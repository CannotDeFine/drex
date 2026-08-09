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

class DurableTaskResultOutbox {
  public:
    DurableTaskResultOutbox(ControllerClient &controller_client,
                            TaskResultOutboxOptions options);
    ~DurableTaskResultOutbox();

    DurableTaskResultOutbox(const DurableTaskResultOutbox &) = delete;
    DurableTaskResultOutbox &operator=(const DurableTaskResultOutbox &) = delete;

    [[nodiscard]] bool Start();
    void Stop();

    // Returns only after the result is durable on local storage.
    [[nodiscard]] bool Enqueue(const ProcessExitEvent &event,
                               std::string *error = nullptr);
    [[nodiscard]] TaskResultOutboxSnapshot Snapshot() const;

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace drex::agent
