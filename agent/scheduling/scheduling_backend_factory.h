#pragma once

#include "agent/scheduling/scheduling_backend.h"
#include "agent/scheduling/xsched_cuda_backend.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>

namespace drex::agent {

struct SchedulingBackendConfiguration {
    std::string backend{"none"};
    std::filesystem::path xsched_library_directory;
    std::string xsched_server_address{"127.0.0.1:50000"};
    std::int32_t xsched_probe_timeout_ms{1'000};
    std::int64_t xsched_up_timeslice_us{5'000};

    // Tests and alternate compositions may provide their own probe. Production
    // composition creates a bRPC HTTP probe when this is null.
    std::shared_ptr<const XschedNodeServerProbe> xsched_node_server_probe;
};

struct SchedulingBackendComposition {
    std::unique_ptr<SchedulingBackend> backend;
    bool enables_gpu_execution{false};
    std::string error;

    [[nodiscard]] bool ok() const;
};

[[nodiscard]] SchedulingBackendComposition BuildSchedulingBackend(
    const SchedulingBackendConfiguration &configuration);

} // namespace drex::agent
