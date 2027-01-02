#pragma once

#include "common/resource_model.h"
#include "compute/shape.h"

#include <algorithm>
#include <array>
#include <cstdint>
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

// How a session's data reaches its Agent. Control always goes through the
// Controller. Auto uses the direct path when the Agent offers one that works.
enum class DataPath : std::uint8_t { kAuto,
                                     kDirect,
                                     kRelay };

inline DataPath ParseDataPath(std::string_view value) {
    if (value == "auto") {
        return DataPath::kAuto;
    }
    if (value == "direct") {
        return DataPath::kDirect;
    }
    if (value == "relay") {
        return DataPath::kRelay;
    }
    throw std::invalid_argument("data path must be auto, direct or relay");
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
    // Set exactly when kind is kCustom: a device type this code has no name for.
    std::string custom_kind{};
    // Ask for one operator instead of the matrix primitives. Any device that
    // offers it qualifies, whatever else it can do.
    struct Operator {
        std::string name;
        std::uint32_t version;
    };
    std::optional<Operator> needs{};
    DataPath data_path{DataPath::kAuto};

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
        if (name.substr(0, kCustomPrefix.size()) == kCustomPrefix) {
            name.remove_prefix(kCustomPrefix.size());
            const bool valid = !name.empty() && name.size() <= 32 &&
                               std::all_of(name.begin(), name.end(), [](char c) {
                                   return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-';
                               });
            if (valid) {
                Target target{Kind::kCustom, simulated, minimum};
                target.custom_kind = name;
                return target;
            }
        }
        throw std::invalid_argument("expected cpu, gpu, fpga, npu, dpu, asic, sim-{fpga,npu,dpu,asic} or [sim-]custom:NAME");
    }

    [[nodiscard]] std::string Name() const {
        if (any_native && !simulated) {
            return "auto";
        }
        if (kind == Kind::kCustom && !custom_kind.empty()) {
            return (simulated ? "sim-" : "") + std::string(kCustomPrefix) + custom_kind;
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
    static constexpr std::string_view kCustomPrefix{"custom:"};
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
