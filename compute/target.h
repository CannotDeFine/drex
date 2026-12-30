#pragma once

#include "common/resource_model.h"
#include "compute/shape.h"

#include <array>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace drex::compute {

using Kind = resource::ComputeKind;
using Tier = resource::ComputeTier;

inline Tier ParseTier(std::string_view value) {
    if (value == "low") {
        return Tier::kLow;
    }
    if (value == "medium") {
        return Tier::kMedium;
    }
    if (value == "high") {
        return Tier::kHigh;
    }
    throw std::invalid_argument("compute tier must be low, medium or high");
}

// A simulated target is a separate protocol profile, not a fallback policy.
struct Target {
    Kind kind;
    bool simulated{false};
    std::optional<Tier> minimum_tier{};
    bool require_ranking{false};
    // Zero preserves the original fixed lease. Nonzero requests explicit
    // client refreshes on active use, not a background heartbeat.
    std::chrono::seconds renewal_window{0};
    std::uint32_t priority{0};
    bool require_iteration{false};
    // Skip waiting for a slot. An accepted allocation still needs its normal
    // Agent acknowledgement before it can receive work.
    bool try_now{false};
    bool require_query_batch{false};
    std::uint32_t queue_seconds{0};
    // Only request advice. The caller owns the decision to release.
    bool yield_hints{false};
    // Check occupancy atomically with reservation. Later sessions may share.
    bool idle_only{false};
    // Client-side policy, never a device type or an Agent registration.
    bool any_native{false};
    // Hard placement constraint on a compute Agent, never a fallback preference.
    std::optional<std::string> node_id{};

    static Target AnyNative() {
        Target target{Kind::kCpu}; // kind is resolved before each admission
        target.any_native = true;
        target.try_now = true;
        return target;
    }

    static Target Parse(std::string_view name, std::optional<Tier> minimum = std::nullopt) {
        const bool simulated = name.substr(0, 4) == "sim-";
        if (simulated) {
            name.remove_prefix(4);
        }
        for (const auto &entry : kKinds) {
            if (name == entry.name && (!simulated || entry.reference)) {
                return {entry.kind, simulated, minimum};
            }
        }
        throw std::invalid_argument("expected cpu, gpu, fpga, npu, dpu, asic or sim-{fpga,npu,dpu,asic}");
    }

    [[nodiscard]] std::string Name() const {
        if (any_native && !simulated) {
            return "auto";
        }
        for (const auto &entry : kKinds) {
            if (kind == entry.kind && (!simulated || entry.reference)) {
                return std::string(simulated ? "sim-" : "") + entry.name;
            }
        }
        throw std::invalid_argument("unsupported compute target");
    }

    [[nodiscard]] const char *Profile() const { return simulated ? kReferenceProfile : kProfile; }

  private:
    struct Entry {
        Kind kind;
        const char *name;
        bool reference;
    };
    static constexpr std::array<Entry, 6> kKinds{{
        {Kind::kCpu, "cpu", false},
        {Kind::kGpu, "gpu", false},
        {Kind::kFpga, "fpga", true},
        {Kind::kNpu, "npu", true},
        {Kind::kDpu, "dpu", true},
        {Kind::kAsic, "asic", true},
    }};
};

} // namespace drex::compute
