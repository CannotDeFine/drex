#pragma once

#include "agent/scheduling/scheduling_backend.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace drex::agent {

class XschedNodeServerProbe {
  public:
    virtual ~XschedNodeServerProbe() = default;

    // Empty means ready; otherwise the returned text explains why the
    // node-local xserver cannot accept scheduled workloads.
    [[nodiscard]] virtual std::string ReadinessError() const = 0;
};

struct XschedCudaBackendOptions {
    std::filesystem::path library_directory;
    std::shared_ptr<const XschedNodeServerProbe> node_server_probe;
    std::int32_t default_priority{0};
    std::uint32_t preemption_level{1};
    std::int64_t command_threshold{16};
    std::int64_t command_batch_size{8};
};

class XschedCudaBackend final : public SchedulingBackend {
  public:
    explicit XschedCudaBackend(XschedCudaBackendOptions options);

    [[nodiscard]] std::string_view Name() const override;
    [[nodiscard]] std::string ConfigurationError() const;
    [[nodiscard]] SchedulingPreparationResult Prepare(const ValidatedSchedulingRequest &request) const override;

  protected:
    [[nodiscard]] std::string ProbeReadiness() override;

  private:
    XschedCudaBackendOptions options_;
};

} // namespace drex::agent
