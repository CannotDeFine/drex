#pragma once

#include "agent/resource_provider.h"

#include <filesystem>
#include <string>

namespace drex::agent {

struct LinuxCpuProviderOptions {
    std::filesystem::path cpu_online_path{"/sys/devices/system/cpu/online"};
    std::filesystem::path cpu_info_path{"/proc/cpuinfo"};
    std::filesystem::path memory_info_path{"/proc/meminfo"};
    std::string profile{"linux-cpu"};
    resource::ComputeTier tier{resource::ComputeTier::kMedium};
};

class LinuxCpuProvider final : public ResourceProvider {
  public:
    explicit LinuxCpuProvider(LinuxCpuProviderOptions options = {});

    [[nodiscard]] std::string_view Name() const override;
    [[nodiscard]] ProviderResult Discover() const override;

  private:
    LinuxCpuProviderOptions options_;
};

} // namespace drex::agent
