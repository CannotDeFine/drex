#include "client/client_command.h"
#include "client/controller_client.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/flags/usage.h>
#include <absl/log/initialize.h>

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>

ABSL_FLAG(std::string, controller_address, "127.0.0.1:8070",
          "Controller bRPC address.");
ABSL_FLAG(std::int32_t, rpc_timeout_ms, 3'000,
          "Timeout for each Controller RPC.");
ABSL_FLAG(std::int32_t, rpc_max_retry, 0,
          "Maximum bRPC transport retries per call.");
ABSL_FLAG(std::string, output, "auto",
          "Response format: auto, table, or json. Auto uses a table on a "
          "terminal and JSON when redirected.");
ABSL_FLAG(std::string, task_id, "", "Stable task identifier.");
ABSL_FLAG(std::string, working_directory, "",
          "Absolute task working directory on the selected Agent.");
ABSL_FLAG(std::vector<std::string>, environment, {},
          "Comma-separated KEY=VALUE task environment entries.");
ABSL_FLAG(std::int64_t, cpu_core_count, 1,
          "Number of CPU cores requested by a submitted task.");
ABSL_FLAG(std::uint64_t, memory_bytes, 0,
          "Positive node-memory limit required by a submitted CPU task.");
ABSL_FLAG(std::int64_t, gpu_count, 0,
          "Number of GPUs requested by submit; current XSched execution "
          "supports zero or one.");
ABSL_FLAG(std::string, gpu_profile, "",
          "Optional exact GPU resource profile required by submit.");
ABSL_FLAG(std::string, gpu_minimum_tier, "",
          "Optional minimum GPU tier: low, medium, or high.");
ABSL_FLAG(std::uint64_t, gpu_memory_bytes, 0,
          "GPU memory capacity reserved by submit.");
ABSL_FLAG(std::int64_t, gpu_compute_units, 0,
          "GPU compute-unit capacity reserved by submit.");
ABSL_FLAG(std::int64_t, gpu_share, 0,
          "GPU scheduling share required by submit (1..100).");
ABSL_FLAG(std::int64_t, lease_duration_ms, 30'000,
          "Initial allocation lease duration for a submitted task.");
ABSL_FLAG(std::int64_t, poll_interval_ms, 500,
          "Task polling interval used by wait.");
ABSL_FLAG(std::int64_t, wait_timeout_ms, 60'000,
          "Overall wait timeout; zero waits indefinitely.");
ABSL_FLAG(std::int64_t, page_size, 32,
          "Number of records returned by nodes or tasks (1..64).");
ABSL_FLAG(std::string, page_token, "",
          "Opaque next-page token returned by nodes or tasks JSON output.");
ABSL_FLAG(std::string, resource_id, "",
          "Allocated accelerator resource ID selected by share.");
ABSL_FLAG(std::int64_t, compute_share, 0,
          "Target runtime compute scheduling share (1..100).");
ABSL_FLAG(std::uint64_t, expected_revision, 0,
          "Optional compute-share revision for optimistic concurrency.");

namespace {

constexpr std::string_view kUsage = R"(drex-client controls tasks through the bRPC Controller.

Commands:
  drex-client submit --task_id=ID --working_directory=/path [flags] -- /absolute/program [args...]
  drex-client nodes [flags]
  drex-client get --task_id=ID [flags]
  drex-client tasks [flags]
  drex-client cancel --task_id=ID [flags]
  drex-client share --task_id=ID --compute_share=N [flags]
  drex-client wait --task_id=ID [flags]

Use --output=table for an operator view or --output=json for stable machine
input. The default selects table on a terminal and JSON when redirected. Use --
before a submitted executable when any process argument begins with '-'.
GPU submit additionally requires --gpu_count=1 and --gpu_share=1..100; profile,
minimum tier, memory, and compute-unit constraints are optional.
)";

bool RichTerminalOutput() {
    const char *term = std::getenv("TERM");
    return isatty(STDOUT_FILENO) != 0 && std::getenv("NO_COLOR") == nullptr &&
           term != nullptr && std::string_view(term) != "dumb";
}

bool ParseEnvironment(const std::vector<std::string> &entries,
                      std::map<std::string, std::string> *environment,
                      std::string *error) {
    for (const std::string &entry : entries) {
        const std::size_t separator = entry.find('=');
        if (separator == std::string::npos || separator == 0) {
            *error = "--environment entries must use KEY=VALUE";
            return false;
        }
        std::string key = entry.substr(0, separator);
        std::string value = entry.substr(separator + 1);
        if (!environment->emplace(std::move(key), std::move(value)).second) {
            *error = "--environment contains a duplicate key";
            return false;
        }
    }
    return true;
}

drex::client::ClientCommandInput MakeCommandInput(
    const std::vector<char *> &positionals, bool *ok, std::string *error) {
    drex::client::ClientCommandInput input;
    for (auto argument = std::next(positionals.begin());
         argument != positionals.end(); ++argument) {
        input.positional_arguments.emplace_back(*argument);
    }
    input.task_id = absl::GetFlag(FLAGS_task_id);
    input.output_format = absl::GetFlag(FLAGS_output);
    if (input.output_format == "auto") {
        input.output_format = isatty(STDOUT_FILENO) != 0 ? "table" : "json";
    }
    input.rich_output = input.output_format == "table" && RichTerminalOutput();
    input.working_directory = absl::GetFlag(FLAGS_working_directory);
    input.cpu_core_count = absl::GetFlag(FLAGS_cpu_core_count);
    input.memory_bytes = absl::GetFlag(FLAGS_memory_bytes);
    input.gpu_count = absl::GetFlag(FLAGS_gpu_count);
    input.gpu_profile = absl::GetFlag(FLAGS_gpu_profile);
    input.gpu_minimum_tier = absl::GetFlag(FLAGS_gpu_minimum_tier);
    input.gpu_memory_bytes = absl::GetFlag(FLAGS_gpu_memory_bytes);
    input.gpu_compute_units = absl::GetFlag(FLAGS_gpu_compute_units);
    input.gpu_share = absl::GetFlag(FLAGS_gpu_share);
    input.lease_duration_ms = absl::GetFlag(FLAGS_lease_duration_ms);
    input.poll_interval_ms = absl::GetFlag(FLAGS_poll_interval_ms);
    input.wait_timeout_ms = absl::GetFlag(FLAGS_wait_timeout_ms);
    input.page_size = absl::GetFlag(FLAGS_page_size);
    input.page_token = absl::GetFlag(FLAGS_page_token);
    input.resource_id = absl::GetFlag(FLAGS_resource_id);
    input.compute_share = absl::GetFlag(FLAGS_compute_share);
    input.expected_revision = absl::GetFlag(FLAGS_expected_revision);
    *ok = ParseEnvironment(absl::GetFlag(FLAGS_environment),
                           &input.environment, error);
    return input;
}

} // namespace

int main(int argc, char **argv) {
    absl::SetProgramUsageMessage(std::string(kUsage));
    const std::vector<char *> positionals = absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();

    bool input_ok = false;
    std::string input_error;
    drex::client::ClientCommandInput input =
        MakeCommandInput(positionals, &input_ok, &input_error);
    if (!input_ok) {
        std::cerr << input_error << '\n';
        return static_cast<int>(drex::client::ClientExitCode::kUsage);
    }
    drex::client::ClientCommandParseResult parsed =
        drex::client::ParseClientCommand(input);
    if (!parsed.ok()) {
        std::cerr << parsed.error << "\n\n"
                  << kUsage;
        return static_cast<int>(drex::client::ClientExitCode::kUsage);
    }

    drex::client::BrpcControllerClientOptions client_options;
    client_options.controller_address =
        absl::GetFlag(FLAGS_controller_address);
    client_options.timeout_ms = absl::GetFlag(FLAGS_rpc_timeout_ms);
    client_options.max_retry = absl::GetFlag(FLAGS_rpc_max_retry);
    drex::client::BrpcControllerClient client(client_options);
    if (!client.ready()) {
        std::cerr << "failed to initialize Controller client: "
                  << client.initialization_error() << '\n';
        return static_cast<int>(drex::client::ClientExitCode::kRpcFailure);
    }

    return static_cast<int>(drex::client::RunClientCommand(
        client, *parsed.command, std::cout, std::cerr));
}
