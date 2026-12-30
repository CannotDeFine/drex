#pragma once

#include "common/resource_model.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drex::agent {

enum class SchedulingControlGranularity : std::uint8_t {
    kNone,
    kCommandQueue,
    kProcess,
};

// Describes what an execution backend can actually control. These capabilities
// are published with executable accelerator inventory so placement and
// operators do not confuse weighted scheduling with hardware isolation.
struct SchedulingBackendCapabilities {
    std::string backend;
    std::string policy;
    std::string domain;
    SchedulingControlGranularity granularity{
        SchedulingControlGranularity::kNone};
    bool weighted_sharing{false};
    bool work_conserving{false};
    bool preemptive{false};
    bool compute_isolation{false};
    bool memory_isolation{false};
    bool device_isolation{false};
    std::size_t maximum_accelerators_per_node{0};
};

struct AssignedComputeResource {
    std::string resource_id;
    resource::ComputeKind kind{resource::ComputeKind::kCustom};
    // This v1 field is a backend-defined logical scheduling share. It is not
    // necessarily an absolute device-utilization limit.
    std::uint32_t utilization_percent{0};
};

class NodeAllocationValidator;

// Only NodeAllocationValidator constructs this lease-fenced capability value.
// It authorizes preparation for the validated allocation, not global placement.
class ValidatedSchedulingRequest {
  public:
    ValidatedSchedulingRequest(const ValidatedSchedulingRequest &) = default;
    ValidatedSchedulingRequest(ValidatedSchedulingRequest &&) noexcept = default;
    ValidatedSchedulingRequest &operator=(const ValidatedSchedulingRequest &) = default;
    ValidatedSchedulingRequest &operator=(ValidatedSchedulingRequest &&) noexcept = default;

    [[nodiscard]] const std::string &task_id() const;
    [[nodiscard]] const std::string &allocation_id() const;
    [[nodiscard]] std::uint64_t lease_generation() const;
    [[nodiscard]] const std::vector<AssignedComputeResource> &compute_resources() const;

  private:
    friend class NodeAllocationValidator;

    ValidatedSchedulingRequest() = default;

    std::string task_id_;
    std::string allocation_id_;
    std::uint64_t lease_generation_{0};
    std::vector<AssignedComputeResource> compute_resources_;
};

struct SchedulingLaunchConfig {
    std::map<std::string, std::string> environment;
    std::vector<std::filesystem::path> prepend_library_paths;
};

struct SchedulingRuntimeWorkload {
    std::string task_id;
    std::string allocation_id;
    std::int64_t process_id{0};
    std::vector<AssignedComputeResource> compute_resources;
};

struct SchedulingRuntimeUpdate {
    std::string task_id;
    std::string allocation_id;
    std::uint64_t revision{0};
    std::string resource_id;
    std::uint32_t utilization_percent{0};
};

enum class SchedulingRuntimeUpdateDisposition : std::uint8_t {
    kApplied,
    kRejected,
    kUnavailable,
};

struct SchedulingRuntimeUpdateResult {
    SchedulingRuntimeUpdateDisposition disposition{
        SchedulingRuntimeUpdateDisposition::kRejected};
    std::string error;

    [[nodiscard]] bool ok() const;
    [[nodiscard]] bool retryable() const;

    static SchedulingRuntimeUpdateResult Applied();
    static SchedulingRuntimeUpdateResult Rejected(std::string error);
    static SchedulingRuntimeUpdateResult Unavailable(std::string error);
};

enum class SchedulingPreparationDisposition : std::uint8_t {
    kPrepared,
    kRejected,
    kUnavailable,
};

class SchedulingPreparationResult {
  public:
    [[nodiscard]] bool ok() const;
    [[nodiscard]] bool retryable() const;
    [[nodiscard]] SchedulingPreparationDisposition disposition() const;
    [[nodiscard]] const std::optional<SchedulingLaunchConfig> &launch_config()
        const;
    [[nodiscard]] const std::string &error() const;
    // Consume a successful result; callers must check ok() before moving it.
    [[nodiscard]] SchedulingLaunchConfig TakeLaunchConfig() &&;

    static SchedulingPreparationResult Success(SchedulingLaunchConfig launch_config);
    static SchedulingPreparationResult Failure(std::string error);
    static SchedulingPreparationResult Unavailable(std::string error);

  private:
    SchedulingPreparationResult() = default;

    SchedulingPreparationDisposition disposition_{
        SchedulingPreparationDisposition::kRejected};
    std::optional<SchedulingLaunchConfig> launch_config_;
    std::string error_;
};

// DReX-owned boundary around a node-local scheduler. Launch/share/cleanup calls
// may overlap health probes, so implementations must synchronize shared state.
// No method may change Controller accounting or treat weights as isolation.
class SchedulingBackend {
  public:
    virtual ~SchedulingBackend() = default;

    [[nodiscard]] virtual std::string_view Name() const = 0;
    [[nodiscard]] virtual SchedulingBackendCapabilities Capabilities() const {
        return {};
    }

    // Refresh may perform blocking backend I/O and is reserved for the
    // background health monitor. It converts probe exceptions into a cached
    // failure so command and status paths observe the same readiness state.
    [[nodiscard]] std::string RefreshReadiness();
    // Return cached readiness without backend I/O; empty means ready.
    [[nodiscard]] std::string ReadinessError() const;
    // Build a per-workload environment without mutating the Agent environment.
    // Unavailable is retryable; a static invalid request is a rejection.
    [[nodiscard]] virtual SchedulingPreparationResult Prepare(const ValidatedSchedulingRequest &request) const = 0;
    // Track only successfully launched workloads; late-created queues may need
    // reconciliation by later readiness probes or runtime-share requests.
    virtual void TrackRuntimeWorkload(
        const SchedulingRuntimeWorkload &workload) const;
    // Forget backend bookkeeping after workload cleanup; exceptions are retried
    // by the executor rather than releasing unconfirmed local ownership.
    virtual void ForgetRuntimeWorkload(
        std::string_view allocation_id) const;
    // Apply a revisioned desired share to the tracked allocation. Retryable
    // unavailability must not be confused with permanent rejection.
    [[nodiscard]] virtual SchedulingRuntimeUpdateResult UpdateRuntimeShare(
        const SchedulingRuntimeUpdate &update) const;

  protected:
    [[nodiscard]] virtual std::string ProbeReadiness() = 0;

  private:
    mutable std::mutex readiness_mutex_;
    std::string readiness_error_{
        "scheduling backend readiness has not been checked"};
};

} // namespace drex::agent
