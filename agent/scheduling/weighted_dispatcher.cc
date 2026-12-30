#include "agent/scheduling/weighted_dispatcher.h"

#include <algorithm>
#include <stdexcept>

namespace drex::agent {

double WeightedDispatcher::Frontier() const {
    const auto next = Next();
    // Catch-up can take a returning queue below zero. Neither a new
    // arrival nor an unrelated sleeper should inherit that head start.
    return next ? std::max(0.0, queues_.at(*next).service) : 0;
}

bool WeightedDispatcher::Add(const std::string &id, std::uint32_t weight) {
    if (id.empty() || weight == 0 || weight > 100) {
        return false;
    }
    return queues_.try_emplace(id, Queue{weight, Frontier(), true}).second;
}

void WeightedDispatcher::Remove(const std::string &id) {
    queues_.erase(id);
}

bool WeightedDispatcher::Reweight(const std::string &id, std::uint32_t weight) {
    auto queue = queues_.find(id);
    if (queue == queues_.end() || weight == 0 || weight > 100) {
        return false;
    }
    // Preserve debt but never multiply old credit by a new share.
    if (queue->second.weight != weight) {
        queue->second.refill_budget = 0;
        queue->second.service = std::max(0.0, queue->second.service);
    }
    queue->second.weight = weight;
    return true;
}

void WeightedDispatcher::SetReady(const std::string &id, bool ready) {
    auto &queue = queues_.at(id);
    if (ready && !queue.ready) {
        const double allowance = static_cast<double>(queue.refill_budget) / queue.weight;
        queue.service = std::max(queue.service, Frontier() - allowance);
    } else if (!ready) {
        queue.service = std::max(0.0, queue.service);
    }
    queue.refill_budget = 0;
    queue.ready = ready;
}

void WeightedDispatcher::PauseForRefill(const std::string &id, std::uint64_t budget) {
    auto &queue = queues_.at(id);
    if (!queue.ready) {
        throw std::invalid_argument("cannot extend a blocked queue's refill window");
    }
    queue.ready = false;
    queue.refill_budget = budget;
}

std::optional<std::string> WeightedDispatcher::Next() const {
    auto best = queues_.end();
    for (auto it = queues_.begin(); it != queues_.end(); ++it) {
        if (it->second.ready && (best == queues_.end() || it->second.service < best->second.service)) {
            best = it;
        }
    }
    if (best == queues_.end()) {
        return std::nullopt;
    }
    return best->first;
}

bool WeightedDispatcher::Contended() const {
    bool found = false;
    for (const auto &item : queues_) {
        if (item.second.ready) {
            if (found) {
                return true;
            }
            found = true;
        }
    }
    return false;
}

void WeightedDispatcher::Charge(const std::string &id, std::uint64_t cost) {
    auto &queue = queues_.at(id);
    if (!queue.ready || cost == 0) {
        throw std::invalid_argument("only charge positive work to a ready queue");
    }
    queue.service += static_cast<double>(cost) / queue.weight;
    // Keep scores small. Only a short refill may accumulate bounded lag.
    // Each unit of other work also consumes one unit of the refill window.
    const double floor = Frontier();
    for (auto &entry : queues_) {
        auto &other = entry.second;
        other.service -= floor;
        if (!other.ready) {
            other.refill_budget -= std::min(cost, other.refill_budget);
            const double limit = static_cast<double>(other.refill_budget) / other.weight;
            other.service = std::max(-limit, other.service);
        }
    }
}

} // namespace drex::agent
