#pragma once

#include "agent/scheduling/scheduling_backend.h"

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace drex::agent {

enum class XschedSchedulerMode {
    kProcessLocal,
    kNodeServer,
};

struct XschedCudaBackendOptions {
    std::filesystem::path library_directory;
    XschedSchedulerMode scheduler_mode{XschedSchedulerMode::kNodeServer};
    std::int32_t default_priority{0};
    std::uint32_t default_utilization_percent{100};
    std::uint32_t preemption_level{1};
    std::uint64_t command_threshold{16};
    std::uint64_t command_batch_size{8};
};

class XschedCudaBackend final : public SchedulingBackend {
  public:
    explicit XschedCudaBackend(XschedCudaBackendOptions options);

    [[nodiscard]] std::string_view Name() const override;
    [[nodiscard]] SchedulingPreparationResult Prepare(const NodeSchedulingRequest &request) const override;

  private:
    XschedCudaBackendOptions options_;
};

} // namespace drex::agent
