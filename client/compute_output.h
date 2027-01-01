#pragma once

#include "client/client_output.h"

#include <cstdint>
#include <iosfwd>
#include <string>
#include <vector>

namespace drex::client {

// A primitive session has exactly one compute slot and no executable.
[[nodiscard]] bool IsComputeSession(const ::drex::control::v1::TaskRecord &task);
[[nodiscard]] std::string ComputeProgressSummary(const ::drex::control::v1::ComputeProgress &progress);

// Live session and pool views. They use a borderless layout so a complete
// generated task ID and its rates fit in 80 columns. Rates compare only two
// samples from the same Controller lifetime; missing coverage shows a dash.
// When following on a rich terminal, a frame that would wrap or scroll drops
// secondary columns and then rows instead of corrupting the redraw.
bool PrintSessionsTable(const ::drex::control::v1::ListTasksResponse &response, bool rich_output,
                        std::ostream &output, std::string *error,
                        const ::drex::control::v1::ListTasksResponse &previous, bool follow);
// One operator on one registered device.
struct OperatorRow {
    std::string name;
    std::string version;
    std::string node;
    std::string target;
    std::string model;
    std::string implementation; // native or portable
    std::uint64_t sample_ns{0}; // startup check, zero if unknown
    bool ready{false};
};
bool PrintOperatorsTable(const std::vector<OperatorRow> &operators, bool rich_output, std::ostream &output,
                         std::string *error);
// A null previous sample selects the static view without rate columns.
bool PrintCapacityTable(const ::drex::control::v1::GetComputePoolResponse &response,
                        bool rich_output, std::ostream &output, std::string *error,
                        const ::drex::control::v1::GetComputePoolResponse *previous);

} // namespace drex::client
