#include "agent/scheduling/weighted_dispatcher.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
void Check(bool condition, const char *message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void CheckDynamicQueues() {
    drex::agent::WeightedDispatcher device;
    std::array<std::uint32_t, 8> weights{1, 2, 4, 7, 9, 16, 25, 36};
    const std::array<std::string, 8> names{"a", "b", "c", "d", "e", "f", "g", "h"};
    for (std::size_t i = 0; i < names.size(); ++i) {
        Check(device.Add(names[i], weights[i]), "cannot add a ready queue");
    }
    constexpr std::uint64_t max_cost = 37;
    for (std::size_t phase = 0; phase < 16; ++phase) {
        // Every other phase temporarily blocks one queue. Rotate shares
        // without resetting outstanding service debt.
        const auto blocked = phase % 2 == 0 ? names.size() : phase / 2;
        std::rotate(weights.begin(), weights.begin() + 1, weights.end());
        for (std::size_t i = 0; i < names.size(); ++i) {
            Check(device.Reweight(names[i], weights[i]), "running update was rejected");
            device.SetReady(names[i], i != blocked);
        }
        std::array<double, 8> normalized{};
        for (std::size_t step = 0; step < 4096; ++step) {
            const auto id = device.Next();
            if (!id || !device.Contended()) {
                throw std::runtime_error("unexpected idle time");
            }
            const auto found = std::find(names.begin(), names.end(), *id);
            const auto index = static_cast<std::size_t>(found - names.begin());
            Check(index < names.size() && index != blocked, "scheduled a blocked queue");
            const auto cost = 1 + (index * 23 + step * 17 + phase) % max_cost;
            normalized[index] += static_cast<double>(cost) / weights[index];
            device.Charge(names[index], cost);
        }
        // Each phase can start and end with at most one slice of debt
        // per active queue. The smallest configured weight is one.
        double low = normalized[blocked == 0 ? 1 : 0];
        double high = low;
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i != blocked) {
                low = std::min(low, normalized[i]);
                high = std::max(high, normalized[i]);
            }
        }
        Check(low > 0 && high - low <= 2 * max_cost, "lost weighted service over a phase");
    }
}

void CheckSynchronousRefills() {
    drex::agent::WeightedDispatcher device;
    Check(device.Add("a", 2) && device.Add("b", 1), "cannot start streams");
    // Every 32 slices the faster client spends three device turns
    // collecting the reply and submitting the next batch. Those turns
    // are real service for B, not free work or an excuse to idle.
    for (const auto weight : {2U, 3U}) {
        Check(device.Reweight("a", weight), "cannot change shares");
        unsigned a = 0;
        unsigned b = 0;
        while (a < 3200) {
            const auto id = device.Next();
            if (!id || !device.Contended()) {
                throw std::runtime_error("missing stream");
            }
            device.Charge(*id, 1);
            if (*id == "b") {
                ++b;
                continue;
            }
            ++a;
            if (a % 32 != 0 || a == 3200) {
                continue;
            }
            device.PauseForRefill("a", 16);
            for (int i = 0; i < 3; ++i) {
                Check(device.Next() == "b" && !device.Contended(), "blocked on RPC refill");
                device.Charge("b", 1);
                ++b;
            }
            device.SetReady("a", true);
        }
        Check(std::abs(static_cast<double>(a) - weight * b) <= 5, "lost service between synchronous batches");
    }
}

void CheckRefillLimits() {
    for (const auto gap : {2U, 7U, 10U, 100U}) {
        drex::agent::WeightedDispatcher device;
        Check(device.Add("a", 1) && device.Add("b", 1), "cannot add streams");
        device.PauseForRefill("b", 10);
        device.Charge("a", gap);
        device.SetReady("b", true);
        const unsigned expected = gap >= 10 ? 0 : std::min(gap, 10 - gap);
        for (unsigned turn = 0; turn < expected; ++turn) {
            Check(device.Next() == "b", "short refill did not retain service");
            device.Charge("b", 1);
        }
        Check(device.Next() == "a", "long-idle queue banked too much service");
    }
    drex::agent::WeightedDispatcher device;
    Check(device.Add("a", 1) && device.Add("b", 1), "cannot add refill test queues");
    device.PauseForRefill("b", 10);
    device.Charge("a", 2);
    Check(device.Reweight("b", 99), "reweight refused during refill");
    device.SetReady("b", true);
    Check(device.Next() == "a", "old credit multiplied at new share");
    device.PauseForRefill("b", 10);
    device.Charge("a", 2);
    device.SetReady("b", false);
    device.SetReady("b", true);
    Check(device.Next() == "a", "expired refill was not forgotten");
}

void CheckService(drex::agent::WeightedDispatcher &device, double ratio) {
    // Foreground batches cost 5 times more. Counting dispatches instead
    // of service would be off by a factor of five.
    double foreground = 0;
    double background = 0;
    for (int i = 0; i < 1000; ++i) {
        const auto next = device.Next();
        Check(next == "fg" || next == "bg", "missing ready work");
        if (next == "fg") {
            foreground += 5;
            device.Charge("fg", 5);
        } else {
            ++background;
            device.Charge("bg", 1);
        }
    }
    Check(std::abs(foreground - ratio * background) <= 10, "wrong service ratio");
}
} // namespace

int main() {
    try {
        CheckDynamicQueues();
        CheckSynchronousRefills();
        CheckRefillLimits();
        drex::agent::WeightedDispatcher device;
        Check(!device.Next(), "empty device must idle");
        Check(!device.Add("", 2) && !device.Add("fg", 0) && !device.Add("bg", 101), "invalid admission");
        Check(device.Add("fg", 2) && device.Add("bg", 1) && !device.Add("fg", 99), "duplicate queue");
        Check(device.Contended(), "two ready queues compete for device time");
        CheckService(device, 2);
        Check(device.Reweight("fg", 3) && !device.Reweight("fg", 0) &&
                  !device.Reweight("bg", 101) && !device.Reweight("unknown", 1),
              "invalid weight update");
        CheckService(device, 3);
        device.SetReady("fg", false);
        Check(!device.Contended(), "a blocked queue cannot contribute contention");
        for (int i = 0; i < 100; ++i) {
            Check(device.Next() == "bg", "blocked work must not reserve service");
            device.Charge("bg", 500);
        }
        device.SetReady("bg", false);
        Check(!device.Next(), "all queues blocked");
        device.SetReady("fg", true);
        device.SetReady("bg", true);
        CheckService(device, 3);
        device.Remove("bg");
        Check(device.Next() == "fg", "removal lost live work");
        device.Remove("fg");
        Check(!device.Next(), "device must drain");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
