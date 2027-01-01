#pragma once

#include "client/compute_demo.h"

#include <cstdint>
#include <string>
#include <vector>

namespace drex::client {

struct OperatorOptions {
    std::string config_path;
    // Zero reads all of stdin as one input. Otherwise every block of this
    // many bytes is one input on the same session, answered in order.
    std::uint64_t frame_bytes{0};
};

// drex call DEVICE|auto NAME[@VERSION] < input > output
int RunOperatorCall(const std::string &controller, const std::vector<char *> &args, const ComputeOptions &options,
                    const OperatorOptions &operators);
// drex operators: what the pool can do, and where.
int RunOperatorList(const std::string &controller, const std::vector<char *> &args, const std::string &format,
                    bool rich_output);

} // namespace drex::client
