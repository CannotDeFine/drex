#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace drex::resource {

enum class ComputeKind : std::uint8_t {
    kCpu,
    kGpu,
    kNpu,
    kFpga,
    kDpu,
    kAsic,
    kCustom,
};

enum class ComputeTier : std::uint8_t {
    kLow,
    kMedium,
    kHigh,
};

enum class NetworkKind : std::uint8_t {
    kEthernet,
    kInfiniBand,
    kRoce,
    kPcie,
    kCxl,
    kCustom,
};

struct ComputeCapacity {
    std::uint64_t memory_bytes{0};
    std::uint32_t compute_units{0};
    // Logical scheduling-share capacity. Enforcement semantics are published
    // by the active device backend.
    std::uint32_t utilization_percent{100};
};

struct ComputeResourceDescriptor {
    std::string resource_id;
    ComputeKind kind{ComputeKind::kCustom};
    std::string custom_kind;
    std::string vendor;
    std::string model;
    std::string profile;
    ComputeTier tier{ComputeTier::kMedium};
    std::map<std::string, std::string> labels;
    ComputeCapacity capacity;
};

struct NetworkChannelDescriptor {
    std::string channel_id;
    NetworkKind kind{NetworkKind::kEthernet};
    std::string custom_kind;
    std::string fabric_id;
    std::uint64_t bandwidth_mbps{0};
    std::uint32_t latency_us{0};
    std::map<std::string, std::string> labels;
};

struct NodeDescriptor {
    std::string node_id;
    std::string endpoint;
    bool accepts_tasks{false};
    std::uint32_t cpu_core_count{0};
    std::vector<std::uint32_t> cpu_core_ids;
    std::uint64_t memory_bytes{0};
    std::vector<ComputeResourceDescriptor> compute_resources;
    std::vector<NetworkChannelDescriptor> network_channels;
    // 0: legacy node-wide admission; 1: independent device admission.
    std::uint32_t execution_model_version{0};
    // Dedicated primitive-session Agent. Its single device makes legacy
    // node-wide admission equivalent to per-device admission.
    bool compute_sessions_only{false};
};

struct ComputeResourceStatus {
    std::string resource_id;
    bool accepts_tasks{false};
    std::string health_error;
};

} // namespace drex::resource
