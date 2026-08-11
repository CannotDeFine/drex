#pragma once

#include "agent/scheduling/scheduling_backend.h"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace drex::agent {

struct XschedXQueueIdentity {
    std::uint64_t handle{0};
    std::int64_t process_id{0};
};

struct XschedXQueueQueryResult {
    std::vector<XschedXQueueIdentity> queues;
    std::string error;

    [[nodiscard]] bool ok() const { return error.empty(); }
};

struct XschedXQueueUtilizationHint {
    std::uint64_t handle{0};
    std::uint32_t utilization_percent{0};
};

class XschedNodeServerProbe {
  public:
    virtual ~XschedNodeServerProbe() = default;

    // Empty means ready; otherwise the returned text explains why the
    // node-local xserver cannot accept scheduled workloads.
    [[nodiscard]] virtual std::string ReadinessError() const = 0;
    [[nodiscard]] virtual XschedXQueueQueryResult QueryXQueues() const;
    [[nodiscard]] virtual std::string SetXQueueUtilization(
        const XschedXQueueUtilizationHint &hint) const;
};

struct XschedCudaUpBackendOptions {
    std::filesystem::path library_directory;
    std::shared_ptr<const XschedNodeServerProbe> node_server_probe;
    std::uint32_t preemption_level{1};
    std::int64_t command_threshold{16};
    std::int64_t command_batch_size{8};
    std::int64_t timeslice_us{5'000};
};

class XschedCudaUpBackend final : public SchedulingBackend {
  public:
    explicit XschedCudaUpBackend(XschedCudaUpBackendOptions options);

    [[nodiscard]] std::string_view Name() const override;
    [[nodiscard]] SchedulingBackendCapabilities Capabilities() const override;
    [[nodiscard]] std::string ConfigurationError() const;
    [[nodiscard]] SchedulingPreparationResult Prepare(const ValidatedSchedulingRequest &request) const override;
    void TrackRuntimeWorkload(
        const SchedulingRuntimeWorkload &workload) const override;
    void ForgetRuntimeWorkload(
        std::string_view allocation_id) const override;
    [[nodiscard]] SchedulingRuntimeUpdateResult UpdateRuntimeShare(
        const SchedulingRuntimeUpdate &update) const override;

  protected:
    [[nodiscard]] std::string ProbeReadiness() override;

  private:
    struct RuntimeWorkloadState {
        std::string task_id;
        std::int64_t process_id{0};
        std::string resource_id;
        std::uint32_t utilization_percent{0};
        std::uint64_t revision{0};
        std::map<std::uint64_t, std::uint64_t> applied_revisions;
    };

    [[nodiscard]] std::string ReconcileRuntimeWorkloads() const;

    XschedCudaUpBackendOptions options_;
    mutable std::mutex reconciliation_mutex_;
    mutable std::mutex runtime_mutex_;
    mutable std::map<std::string, RuntimeWorkloadState> runtime_workloads_;
};

} // namespace drex::agent
