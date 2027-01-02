#pragma once

#include "drex/compute/v1/compute.pb.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>

namespace drex::compute {

// Tells the Controller about work it did not relay. Reports are sent in
// order by one thread. Operations that finish while a report is in flight
// share the next one, so a busy device does not cost one call each.
class ProgressReporter {
  public:
    // Returns nothing if the report may not have arrived. It is then dropped.
    using Send = std::function<std::optional<v1::ProgressAck>(const v1::ProgressReport &)>;
    ProgressReporter(v1::PollRequest agent, Send send);
    ~ProgressReporter();
    ProgressReporter(const ProgressReporter &) = delete;
    ProgressReporter &operator=(const ProgressReporter &) = delete;

    // Does not wait for the Controller.
    void Add(v1::Progress progress);
    // Waits for the Controller's advice on this operation.
    [[nodiscard]] v1::YieldHint Ask(v1::Progress progress);
    // Waits until everything added so far was sent or dropped.
    void Flush();

  private:
    std::uint64_t Enqueue(v1::Progress progress);
    void Run();

    v1::PollRequest agent_;
    Send send_;
    std::mutex mutex_;
    std::condition_variable added_;
    std::condition_variable settled_;
    std::deque<v1::Progress> queue_;
    std::map<std::uint64_t, v1::YieldHint> hints_;
    std::uint64_t last_added_{0};
    std::uint64_t last_settled_{0};
    bool stopping_{false};
    std::thread thread_;
};

} // namespace drex::compute
