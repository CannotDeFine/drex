#pragma once

#include "client/client_output.h"

#include <iosfwd>
#include <string>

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
// A null previous sample selects the static view without rate columns.
bool PrintCapacityTable(const ::drex::control::v1::GetComputePoolResponse &response,
                        bool rich_output, std::ostream &output, std::string *error,
                        const ::drex::control::v1::GetComputePoolResponse *previous);

} // namespace drex::client
