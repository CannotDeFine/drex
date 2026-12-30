#pragma once

#include <condition_variable>
#include <csignal>
#include <mutex>
#include <string>
#include <thread>

namespace drex::client {

// One guard per compute CLI process, including pre-main library threads.
// Keep signal policy out of the reusable Device and VectorIndex APIs.
class ComputeInterrupt {
  public:
    explicit ComputeInterrupt(std::string controller);
    ~ComputeInterrupt();
    ComputeInterrupt(const ComputeInterrupt &) = delete;
    ComputeInterrupt &operator=(const ComputeInterrupt &) = delete;

    auto OnSubmit() {
        std::lock_guard<std::mutex> guard(mutex_);
        submitting_ = true;
        return [this](const std::string &id) {
            std::lock_guard<std::mutex> lock(mutex_);
            task_ = id;
            changed_.notify_one();
        };
    }

  private:
    class Handler {
      public:
        using Action = void (*)(int);
        Handler(int number, Action handler);
        ~Handler();
        Handler(const Handler &) = delete;
        Handler &operator=(const Handler &) = delete;

      private:
        int number_;
        struct sigaction previous_ {};
    };

    void Wait();

    std::string controller_;
    Handler interrupt_;
    Handler terminate_;
    Handler broken_pipe_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::string task_;
    bool submitting_{false};
    bool done_{false};
    std::thread worker_;
};

} // namespace drex::client
