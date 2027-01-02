#pragma once

#include "compute/device.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drex::client {
struct ComputeOptions {
    std::uint32_t weight;
    bool timings;
    std::string minimum_tier;
    std::uint32_t renew_seconds{0};
    bool binary_f32{false};
    std::uint32_t priority{0};
    std::uint32_t steps{1};
    bool prepare{false};
    bool try_now{false};
    bool print_task_id{false};
    std::uint32_t query_batch{1};
    std::uint32_t queue_seconds{0};
    bool yield_hints{false};
    bool idle_only{false};
    std::optional<std::string> node_id{};
    std::string metric{"cosine"};
    std::string data_path{"auto"};
};
class ComputeInterrupt;
compute::Target ParseTarget(std::string_view device, const ComputeOptions &options);
compute::Device::OnSubmitted SubmissionNotice(ComputeInterrupt &interrupt, const ComputeOptions &options);
int RunComputeDemo(const std::string &controller, const std::string &device, const ComputeOptions &options);
int RunMatmul(const std::string &controller, const std::vector<char *> &args, const ComputeOptions &options);
int RunSearch(const std::string &controller, const std::vector<char *> &args, const ComputeOptions &options);
} // namespace drex::client
