#include "compute/progress_reporter.h"

#include "compute/shape.h"

#include <algorithm>
#include <utility>

namespace drex::compute {

ProgressReporter::ProgressReporter(v1::PollRequest agent, Send send)
    : agent_(std::move(agent)), send_(std::move(send)), thread_(&ProgressReporter::Run, this) {}

ProgressReporter::~ProgressReporter() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    added_.notify_all();
    thread_.join();
}

std::uint64_t ProgressReporter::Enqueue(v1::Progress progress) {
    std::uint64_t ticket = 0;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        queue_.push_back(std::move(progress));
        ticket = ++last_added_;
    }
    added_.notify_one();
    return ticket;
}

void ProgressReporter::Add(v1::Progress progress) {
    progress.set_request_yield_hint(false);
    (void)Enqueue(std::move(progress));
}

v1::YieldHint ProgressReporter::Ask(v1::Progress progress) {
    progress.set_request_yield_hint(true);
    const auto ticket = Enqueue(std::move(progress));
    std::unique_lock<std::mutex> lock(mutex_);
    settled_.wait(lock, [&] { return last_settled_ >= ticket; });
    const auto found = hints_.find(ticket);
    if (found == hints_.end()) {
        return v1::YIELD_HINT_NONE;
    }
    const auto hint = found->second;
    hints_.erase(found);
    return hint;
}

void ProgressReporter::Flush() {
    std::unique_lock<std::mutex> lock(mutex_);
    settled_.wait(lock, [this, ticket = last_added_] { return last_settled_ >= ticket; });
}

void ProgressReporter::Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        added_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
        if (queue_.empty()) {
            return;
        }
        v1::ProgressReport report;
        *report.mutable_agent() = agent_;
        const auto count = std::min(queue_.size(), kMaxProgressReport);
        for (std::size_t i = 0; i < count; ++i) {
            *report.add_operations() = std::move(queue_.front());
            queue_.pop_front();
        }
        lock.unlock();
        const auto ack = send_(report);
        lock.lock();
        for (int i = 0; i < report.operations_size(); ++i) {
            ++last_settled_;
            if (ack && report.operations(i).request_yield_hint() && i < ack->yield_hints_size()) {
                hints_[last_settled_] = ack->yield_hints(i);
            }
        }
        settled_.notify_all();
    }
}

} // namespace drex::compute
