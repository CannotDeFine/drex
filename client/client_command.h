#pragma once

#include "client/control_api.h"
#include "drex/control/v1/controller.pb.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace drex::client {

enum class ClientCommandKind : std::uint8_t {
    kStatus,
    kSubmit,
    kNodes,
    kCapacity,
    kGet,
    kTasks,
    kCancel,
    kShare,
    kWait,
    kComputeAdmission,
    kSessions,
};

enum class ClientOutputFormat : std::uint8_t {
    kJson,
    kTable,
};

struct ClientCommand {
    ClientCommandKind kind{ClientCommandKind::kGet};
    ::drex::control::v1::SubmitTaskRequest submit_request;
    ::drex::control::v1::UpdateTaskComputeShareRequest share_request;
    std::string task_id;
    std::uint32_t page_size{32};
    std::string page_token;
    ClientOutputFormat output_format{ClientOutputFormat::kJson};
    bool rich_output{false};
    bool details{false};
    std::size_t terminal_columns{100};
    bool follow{false};
    std::chrono::milliseconds poll_interval{500};
    std::chrono::milliseconds wait_timeout{60'000};
    ::drex::control::v1::ComputeAdmissionRequest admission_request;
};

struct ClientCommandInput {
    std::vector<std::string> positional_arguments;
    std::string task_id;
    std::string working_directory;
    std::map<std::string, std::string> environment;
    std::string output_format{"json"};
    bool rich_output{false};
    bool details{false};
    std::size_t terminal_columns{100};
    // Automatic: one core for CPU tasks, no host reservation for GPU tasks.
    std::int64_t cpu_core_count{-1};
    std::int64_t cpu_utilization_percent{0};
    bool follow{false};
    std::string directory;
    std::string memory;
    std::optional<std::int64_t> gpu;
    std::optional<std::int64_t> dpu;
    std::uint64_t memory_bytes{0};
    std::int64_t gpu_count{0};
    std::string gpu_profile;
    std::string gpu_minimum_tier;
    std::uint64_t gpu_memory_bytes{0};
    std::int64_t gpu_compute_units{0};
    std::int64_t gpu_share{0};
    std::int64_t lease_duration_ms{30'000};
    std::int64_t poll_interval_ms{500};
    std::int64_t wait_timeout_ms{60'000};
    std::int64_t page_size{32};
    std::string page_token;
    std::string resource_id;
    std::int64_t compute_share{0};
    std::uint64_t expected_revision{0};
};

struct ClientCommandParseResult {
    std::optional<ClientCommand> command;
    std::string error;

    [[nodiscard]] bool ok() const;
};

enum class ClientExitCode : std::uint8_t {
    kSuccess = 0,
    kUsage = 1,
    kRpcFailure = 2,
    kTaskUnsuccessful = 3,
    kWaitTimeout = 4,
    kOutputFailure = 5,
};

// Pure validation/normalization without RPCs. Executable and working-directory
// paths remain Agent-host paths; this function must not resolve them locally.
[[nodiscard]] ClientCommandParseResult ParseClientCommand(
    ClientCommandInput input);
// Execute through the supplied Controller API, writing data to output and
// diagnostics to error. Wait commands poll until terminal state or timeout;
// a local timeout does not cancel the remote task.
[[nodiscard]] ClientExitCode RunClientCommand(ControllerClient &client,
                                              const ClientCommand &command,
                                              std::ostream &output,
                                              std::ostream &error);
[[nodiscard]] bool IsTerminalTaskState(
    ::drex::control::v1::TaskState state);

} // namespace drex::client
