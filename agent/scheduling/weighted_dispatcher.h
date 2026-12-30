#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>

namespace drex::agent {

// One dispatcher per device, serialized by its owner. A selection runs to
// completion before the next dispatch. Costs must use one consistent unit.
class WeightedDispatcher {
  public:
    [[nodiscard]] bool Add(const std::string &id, std::uint32_t weight);
    void Remove(const std::string &id);
    [[nodiscard]] bool Reweight(const std::string &id, std::uint32_t weight);
    void SetReady(const std::string &id, bool ready);
    // A completed synchronous batch may briefly leave the runnable set.
    // budget bounds missed service plus catch-up, in Charge() cost units.
    void PauseForRefill(const std::string &id, std::uint64_t budget);
    [[nodiscard]] std::optional<std::string> Next() const;
    [[nodiscard]] bool Contended() const;
    void Charge(const std::string &id, std::uint64_t cost);

  private:
    struct Queue {
        std::uint32_t weight;
        double service;
        bool ready;
        std::uint64_t refill_budget{0};
    };

    [[nodiscard]] double Frontier() const;
    std::map<std::string, Queue> queues_;
};

} // namespace drex::agent
