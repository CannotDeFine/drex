#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace drex::compute {

struct Shape {
    std::uint32_t rows;
    std::uint32_t inner;
    std::uint32_t columns;
};

constexpr std::size_t kMaxDimension = 512;
constexpr std::chrono::seconds kAcquisitionTimeout{5};
constexpr std::uint32_t kMaxQueueSeconds = 300;
constexpr std::chrono::milliseconds kClaimWindow{350};
constexpr std::uint32_t kMaxAdmissionPriority = 9;
constexpr std::chrono::seconds kMaxSessionLease{60};
constexpr std::chrono::seconds kMinRenewableLease{3};
constexpr char kLeaseLabel[] = "drex.compute.lease";
constexpr char kLeaseMode[] = "client-refresh-v1";
constexpr std::size_t kMaxElements = kMaxDimension * kMaxDimension;
constexpr std::size_t kSessionBytes = 4 * kMaxElements * sizeof(float);
constexpr std::size_t kHostBytes = std::size_t{16} * 1024 * 1024;
constexpr char kProfile[] = "drex-matmul-f32-v1";
constexpr char kNodeLabel[] = "drex.compute.node";
constexpr char kReferenceProfile[] = "drex-matmul-f32-reference-v1";
constexpr char kSharingLabel[] = "drex.compute.sharing";
constexpr char kSharingMode[] = "weighted-v1";
constexpr std::uint32_t kMaxSessions = 8;
constexpr char kRankingLabel[] = "drex.compute.topk";
constexpr char kRankingMode[] = "partial-f32-v1";
constexpr char kSearchLabel[] = "drex.compute.search";
constexpr char kSearchMode[] = "resident-f32-v1";
constexpr char kQueryBatchLabel[] = "drex.compute.query-batch";
constexpr char kQueryBatchMode[] = "columns-f32-v1";
constexpr std::uint32_t kMaxQueryBatch = 32;
constexpr char kApplyLabel[] = "drex.compute.apply";
constexpr char kApplyMode[] = "resident-f32-v1";
constexpr char kIterateLabel[] = "drex.compute.iterate";
constexpr char kIterateMode[] = "square-f32-v1";
// Operators are advertised as one label each: prefix + name = version. The
// Controller matches these labels like any other and never interprets them.
constexpr char kOperatorLabel[] = "drex.operator.";
constexpr char kOperatorInfoLabel[] = "drex.operator-info.";
// Devices that offer operators but no matrix primitives.
constexpr char kOperatorProfile[] = "drex-operators-v1";
constexpr char kOperatorReferenceProfile[] = "drex-operators-reference-v1";
constexpr std::size_t kMaxOperators = 16;
constexpr std::size_t kMaxOperatorName = 64;
// Largest operator configuration, input or output. The direct limit keeps an
// input and its output within the host memory reserved for the session.
constexpr std::size_t kMaxRelayedBytes = std::size_t{1024} * 1024;
constexpr std::size_t kMaxDirectBytes = kHostBytes / 2;
// The value is the address where clients reach this Agent for their data.
constexpr char kDirectLabel[] = "drex.compute.direct";
constexpr std::size_t kMaxProgressReport = 64;
constexpr std::uint32_t kMaxOperatorSteps = 16384;
constexpr std::uint32_t kMaxSteps = 128;
constexpr std::chrono::seconds kIterationTimeout{15};
constexpr std::uint32_t kMaxParts = 8;
constexpr std::uint32_t kMaxRanked = 64;
constexpr std::uint32_t kMaxScoreBuffers = 32;
constexpr std::size_t kMaxBuffers = 64;

} // namespace drex::compute
