#pragma once

#include "client/client_command.h"

#include <iosfwd>
#include <string>
#include <string_view>
#include <vector>

namespace drex::client {

struct ClientTableOptions {
    bool rich_output{false};
    bool details{false};
    std::size_t maximum_width{100};
};

// Serialize machine-readable protobuf JSON. False reports serialization/output
// failure through error; presentation helpers never make RPCs or mutate records.
bool PrintMessage(const google::protobuf::Message &message,
                  std::ostream &output, std::string *error, bool pretty = true);
// One bounded, sanitized line for watch and --follow. Lease time is omitted so
// that callers can print only meaningful changes.
[[nodiscard]] std::string TaskProgress(const ::drex::control::v1::TaskRecord &task);
// Render adaptive terminal tables using display columns rather than byte counts.
// Escape untrusted text, wrap bounded cells, and direct overflow to JSON/details.
// Terminals too narrow for the headings fail explicitly rather than misaligning.
bool PrintNodesTable(const ::drex::control::v1::ListNodesResponse &response,
                     const ClientTableOptions &options, std::ostream &output,
                     std::string *error);
bool PrintTasksTable(
    const std::vector<const ::drex::control::v1::TaskRecord *> &tasks,
    const ClientTableOptions &options, std::ostream &output, std::string *error,
    std::string_view next_page_token = {});
bool PrintTaskOutput(const ::drex::control::v1::TaskRecord &task,
                     ClientOutputFormat format, const ClientTableOptions &options,
                     std::ostream &output, std::string *error);

} // namespace drex::client
