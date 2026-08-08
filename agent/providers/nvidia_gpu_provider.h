#pragma once

#include "agent/resource_provider.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace drex::agent {

struct NvidiaDeviceInfo {
    std::string uuid;
    std::string name;
    std::string pci_bus_id;
    std::uint64_t memory_bytes{0};
    std::uint32_t compute_units{0};
    int compute_capability_major{-1};
    int compute_capability_minor{-1};
};

struct NvidiaDeviceQueryResult {
    std::vector<NvidiaDeviceInfo> devices;
    std::string error;

    [[nodiscard]] bool ok() const;

    static NvidiaDeviceQueryResult Success(std::vector<NvidiaDeviceInfo> devices = {});
    static NvidiaDeviceQueryResult Failure(std::string error);
};

class NvidiaDeviceSource {
  public:
    virtual ~NvidiaDeviceSource() = default;
    [[nodiscard]] virtual NvidiaDeviceQueryResult Query() const = 0;
};

[[nodiscard]] std::shared_ptr<const NvidiaDeviceSource> CreateNvidiaDeviceSource();

struct NvidiaGpuProviderOptions {
    std::string profile{"nvidia-gpu"};
    resource::ComputeTier tier{resource::ComputeTier::kMedium};
};

class NvidiaGpuProvider final : public ResourceProvider {
  public:
    explicit NvidiaGpuProvider(NvidiaGpuProviderOptions options = {});
    NvidiaGpuProvider(std::shared_ptr<const NvidiaDeviceSource> source, NvidiaGpuProviderOptions options = {});

    [[nodiscard]] std::string_view Name() const override;
    [[nodiscard]] ProviderResult Discover() const override;

  private:
    std::shared_ptr<const NvidiaDeviceSource> source_;
    NvidiaGpuProviderOptions options_;
};

} // namespace drex::agent
