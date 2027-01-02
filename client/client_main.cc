#include "client/client_command.h"
#include "client/client_config.h"
#include "client/compute_demo.h"
#include "client/controller_client.h"
#include "client/operator_command.h"

#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/flags/usage.h>
#include <absl/log/initialize.h>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <unistd.h>
#include <sys/ioctl.h>

namespace {
// Abseil maps an empty optional string back to nullopt. An explicitly
// empty --node must fail, never silently permit any Agent.
struct NodeFlag {
    std::optional<std::string> id;
};

bool AbslParseFlag(absl::string_view text, NodeFlag *flag, std::string *) {
    flag->id = std::string(text);
    return true;
}

std::string AbslUnparseFlag(const NodeFlag &flag) { return flag.id.value_or(""); }
} // namespace

ABSL_FLAG(std::string, controller_address, "",
          "Override the Controller address from environment or saved config; "
          "otherwise defaults to 127.0.0.1:8070.");
ABSL_FLAG(std::int32_t, rpc_timeout_ms, 3'000,
          "Timeout for each Controller RPC.");
ABSL_FLAG(std::int32_t, rpc_max_retry, 0,
          "Maximum bRPC transport retries per call.");
ABSL_FLAG(std::string, rpc_transport, "tcp",
          "Controller transport request: tcp or rdma. RDMA may negotiate TCP fallback.");
ABSL_FLAG(std::string, output, "auto",
          "Response format: auto, table, or json. Auto uses a table on a "
          "terminal and JSON when redirected.");
ABSL_FLAG(std::string, task_id, "", "Stable task identifier.");
ABSL_FLAG(bool, details, false, "Expand node or task details in table output.");
ABSL_FLAG(std::string, working_directory, "",
          "Absolute task working directory on the selected Agent.");
ABSL_FLAG(std::string, dir, "", "Remote working directory for run (default DREX_WORKDIR).");
ABSL_FLAG(std::string, mem, "", "Host memory for run, e.g. 512M or 2G (default 512M).");
ABSL_FLAG(std::optional<std::int64_t>, gpu, std::nullopt,
          "Request one GPU with this scheduling share (1..100) for run.");
ABSL_FLAG(std::optional<std::int64_t>, dpu, std::nullopt,
          "Request one DPU with this scheduling weight (1-100).");
ABSL_FLAG(bool, follow, false, "Wait for a task, drain or share update, or refresh compute capacity.");
ABSL_FLAG(std::vector<std::string>, environment, {},
          "Comma-separated KEY=VALUE task environment entries.");
ABSL_FLAG(std::int64_t, cpu_core_count, -1,
          "CPU cores; -1 selects 1 for CPU tasks and 0 for GPU-only tasks.");
ABSL_FLAG(std::uint64_t, memory_bytes, 0,
          "Positive node-memory limit required by a submitted CPU task.");
ABSL_FLAG(std::int64_t, cpu_util, 0,
          "CPU time budget as a percentage of allocated cores (1..100); zero keeps full-core behavior.");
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
ABSL_FLAG(std::optional<std::int64_t>, poll_interval_ms, std::nullopt,
          "Polling interval: 50ms for share --follow, 500ms for task state.");
ABSL_FLAG(std::optional<std::int64_t>, wait_timeout_ms, std::nullopt,
          "Timeout in ms: 60000 for wait, 10000 for share --follow, 0 (no limit) for watch or run --follow.");
ABSL_FLAG(std::int64_t, page_size, 32,
          "Number of records returned by nodes or tasks (1..64).");
ABSL_FLAG(std::string, page_token, "",
          "Opaque next-page token returned by nodes or tasks JSON output.");
ABSL_FLAG(std::string, resource_id, "",
          "Allocated accelerator resource ID selected by share.");
ABSL_FLAG(std::int64_t, compute_share, 0,
          "Target runtime compute scheduling share (1..100).");
ABSL_FLAG(std::uint32_t, weight, 100, "Compute session share (1..100, 100 requests exclusive use).");
ABSL_FLAG(std::uint32_t, steps, 1, "Number of resident apply steps, 1..128. Multiple steps require square weights.");
ABSL_FLAG(std::uint32_t, query_batch, 1, "Number of queries per search request, 1..32.");
ABSL_FLAG(std::string, metric, "cosine", "Rank search results by cosine similarity or raw dot product (cosine|dot).");
ABSL_FLAG(std::uint32_t, queue_seconds, 0, "Maximum compute acquisition wait, 1..300s (0 keeps 5s default).");
ABSL_FLAG(std::uint32_t, priority, 0, "Compute session admission priority (0..9, higher first).");
ABSL_FLAG(std::string, min_tier, "", "Minimum compute session device tier: low, medium or high.");
ABSL_FLAG(NodeFlag, node, NodeFlag{}, "Require this compute Agent node ID; no fallback.");
ABSL_FLAG(bool, timings, false, "Report compute times and session ID to stderr for matmul, apply and search.");
ABSL_FLAG(bool, yield_hints, false, "Report voluntary release hints on apply --timings. Does not stop a session.");
ABSL_FLAG(bool, prepare, false, "Acquire an apply or search session after reading its resident data.");
ABSL_FLAG(bool, try_now, false, "Try one compute placement, returning exit code 6 instead of queuing.");
ABSL_FLAG(bool, idle_only, false, "With --try_now, only start on a device with no current reservations.");
ABSL_FLAG(bool, print_task_id, false, "Print the acknowledged compute task ID on stderr, even while pending.");
ABSL_FLAG(bool, f32, false, "Use little-endian binary FP32 matrix I/O; search still prints JSON.");
ABSL_FLAG(std::uint32_t, renew_seconds, 0, "Refresh a 3..60 second lease during active compute (0: fixed 60s).");
ABSL_FLAG(std::string, data_path, "auto",
          "How compute data reaches its Agent: auto (direct if possible), direct (or fail) or relay (by the Controller).");
ABSL_FLAG(std::string, config, "", "File with the configuration of the operator used by call.");
ABSL_FLAG(std::uint64_t, frame, 0, "Split call input into blocks of this many bytes, one result each.");
ABSL_FLAG(std::uint64_t, expected_revision, 0,
          "Optional compute-share revision for optimistic concurrency.");

namespace {

constexpr std::string_view kUsage = R"(drex controls tasks through the bRPC Controller.
The legacy drex-client entrypoint accepts the same commands.

Daily use:
  drex demo [--cuda] [--uneven] [--seconds 3]  (private three-node sharing demo)
  drex pool [--cuda] [--u55c-sim|--u55c] [--reference] [--check|--coverage|--demo|--elastic|--fairness]
  drex probe NODE... [--device DEVICE] [--fairness] [--output=json]  (verify named idle compute Agents)
  drex predict MODEL.json [--device cpu] [--burst auto|--shard]  (CSV features on stdin, scores on stdout)
  drex nearest BANK.csv --features COL... [-k N]  (CSV queries on stdin, matches on stdout)
  drex compute DEVICE [--weight=N]  (run the remote matrix example)
  drex matmul DEVICE M K N [--weight=N]  (read M x K then K x N floats from stdin)
  drex apply DEVICE M K N [--weight=N] [--steps=N] [--prepare] [--timings]  (read K x N once, then M x K blocks)
  drex search DEVICE ROWS DIM TOP_K [--metric=cosine|dot] [--query_batch=N] [--prepare] [--timings]  (candidate vectors, then queries)
  drex call DEVICE|auto NAME[@VERSION] [--config=FILE] [--frame=BYTES] [--timings]  (run one operator on stdin)
  drex operators   (what the pool can do, on which devices)
    DEVICE: cpu, gpu, fpga, npu, dpu, asic (requires matching hardware Agent)
    Device types added by a library: custom:NAME, or sim-custom:NAME in software.
    Use auto for immediate placement on an available native kind (no queue).
    CPU references: sim-fpga, sim-npu, sim-dpu, sim-asic (loopback only)
    Add --min_tier=low|medium|high to require a minimum device tier.
    Add --node=ID for one specific compute Agent (no fallback).
    Add --renew_seconds=30 to refresh a lease while processing input.
    Add --data_path=direct|relay to require or skip the direct connection to the Agent.
    Add --priority=1..9 for earlier admission, without preemption or a weight change.
    Add --try_now for one placement attempt (exit 6 if unavailable).
    Add --idle_only with --try_now for unoccupied devices only.
    Add --print_task_id to get the ID on stderr as soon as the Controller accepts the task.
    Add --f32 for binary FP32 input and matrix output (search still emits JSON).
    Use --queue_seconds=1..300 to change the 5s wait, or --try_now to skip queueing.
  drex run [--dir=/remote/work] [--gpu=40|--dpu=2] [--mem=512M] [--follow] -- /absolute/program [args...]
  drex watch ID
  drex capacity [--follow]   (compute sessions, tiers, free weight, demand and live batch rates)
  drex sessions [--follow]   (active and pending compute sessions, without retained history)
  drex drain NODE [--follow]   (pause new compute sessions; optionally wait for idle)
  drex resume NODE             (release the compute admission hold)
  drex share ID 60 [--follow]   (wait for this weight, not task exit)

Set DREX_WORKDIR to reuse the remote working directory. Run generates a task
ID unless you pass --task_id.

Commands:
  drex config set controller HOST:PORT
  drex config get controller
  drex status [ID] [flags]
  drex nodes [--details] [flags]
  drex tasks [--details] [flags]
  drex get ID [flags]
  drex cancel ID [flags]
  drex share ID --compute_share=N [flags]
  drex wait ID [flags]
  drex submit --task_id=ID --working_directory=/path [flags] -- /absolute/program [args...]

Use --output=table for an operator view or --output=json for stable machine
input. The default selects table on a terminal and JSON when redirected. Use --
before a submitted executable when any process argument begins with '-'.
Task commands also accept --task_id=ID instead of a positional ID.
Controller precedence: --controller_address > DREX_CONTROLLER_ADDRESS >
saved user config > 127.0.0.1:8070. Config commands do not contact the Controller.
CPU submit accepts --cpu_util=1..100 as a time budget for the allocated cores;
zero retains full-core behavior. Fractional CPU utilization requires cpu.max.
GPU submit additionally requires --gpu_count=1 and --gpu_share=1..100; profile,
minimum tier, memory, and compute-unit constraints are optional.
)";

std::string EnvironmentValue(const char *name) {
    const char *value = std::getenv(name);
    return value == nullptr ? "" : value;
}

drex::client::ClientConfigOptions ConfigOptions() {
    drex::client::ClientConfigOptions options;
    options.explicit_address = absl::GetFlag(FLAGS_controller_address);
    options.environment_address = EnvironmentValue("DREX_CONTROLLER_ADDRESS");
    options.config_home = EnvironmentValue("XDG_CONFIG_HOME");
    options.home = EnvironmentValue("HOME");
    return options;
}

drex::client::ClientExitCode RunConfigCommand(
    const drex::client::ClientCommandInput &input,
    const drex::client::ClientConfigOptions &options) {
    if (input.output_format != "json" && input.output_format != "table") {
        std::cerr << "--output must be auto, table, or json\n";
        return drex::client::ClientExitCode::kUsage;
    }
    const auto &args = input.positional_arguments;
    drex::client::ClientConfigResult result;
    if (args.size() == 4 && args[1] == "set" && args[2] == "controller") {
        result = drex::client::SaveClientController(options, args[3]);
    } else if (args.size() == 3 && args[1] == "get" && args[2] == "controller") {
        result = drex::client::ResolveClientController(options);
    } else {
        std::cerr << "usage: drex config set controller HOST:PORT | drex config get controller\n";
        return drex::client::ClientExitCode::kUsage;
    }
    if (!result.ok()) {
        std::cerr << result.error << '\n';
        return drex::client::ClientExitCode::kUsage;
    }
    // Address validation permits no JSON control characters or quotes.
    if (input.output_format == "json") {
        std::cout << "{\"controller_address\": \"" << result.address << "\"}\n";
    } else {
        std::cout << "Controller: " << result.address << '\n';
    }
    return std::cout ? drex::client::ClientExitCode::kSuccess
                     : drex::client::ClientExitCode::kOutputFailure;
}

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
    input.details = absl::GetFlag(FLAGS_details);
    winsize terminal_size{};
    if (isatty(STDOUT_FILENO) != 0 &&
        ioctl(STDOUT_FILENO, TIOCGWINSZ, &terminal_size) == 0 &&
        terminal_size.ws_col != 0) {
        input.terminal_columns = terminal_size.ws_col;
    }
    input.working_directory = absl::GetFlag(FLAGS_working_directory);
    input.directory = absl::GetFlag(FLAGS_dir);
    input.memory = absl::GetFlag(FLAGS_mem);
    input.gpu = absl::GetFlag(FLAGS_gpu);
    input.dpu = absl::GetFlag(FLAGS_dpu);
    input.follow = absl::GetFlag(FLAGS_follow);
    if (!input.positional_arguments.empty() &&
        input.positional_arguments.front() == "run" &&
        input.working_directory.empty() && input.directory.empty()) {
        if (const char *directory = std::getenv("DREX_WORKDIR")) {
            input.directory = directory;
        }
    }
    input.cpu_core_count = absl::GetFlag(FLAGS_cpu_core_count);
    input.cpu_utilization_percent = absl::GetFlag(FLAGS_cpu_util);
    input.memory_bytes = absl::GetFlag(FLAGS_memory_bytes);
    input.gpu_count = absl::GetFlag(FLAGS_gpu_count);
    input.gpu_profile = absl::GetFlag(FLAGS_gpu_profile);
    input.gpu_minimum_tier = absl::GetFlag(FLAGS_gpu_minimum_tier);
    input.gpu_memory_bytes = absl::GetFlag(FLAGS_gpu_memory_bytes);
    input.gpu_compute_units = absl::GetFlag(FLAGS_gpu_compute_units);
    input.gpu_share = absl::GetFlag(FLAGS_gpu_share);
    input.lease_duration_ms = absl::GetFlag(FLAGS_lease_duration_ms);
    const bool sharing = !input.positional_arguments.empty() && input.positional_arguments.front() == "share";
    input.poll_interval_ms = absl::GetFlag(FLAGS_poll_interval_ms).value_or(sharing ? 50 : 500);
    const bool watching = input.follow || (!input.positional_arguments.empty() &&
                                             input.positional_arguments.front() == "watch");
    const auto default_timeout = sharing ? 10'000 : (watching ? 0 : 60'000);
    input.wait_timeout_ms = absl::GetFlag(FLAGS_wait_timeout_ms).value_or(default_timeout);
    input.page_size = absl::GetFlag(FLAGS_page_size);
    input.page_token = absl::GetFlag(FLAGS_page_token);
    input.resource_id = absl::GetFlag(FLAGS_resource_id);
    input.compute_share = absl::GetFlag(FLAGS_compute_share);
    input.expected_revision = absl::GetFlag(FLAGS_expected_revision);
    *ok = ParseEnvironment(absl::GetFlag(FLAGS_environment),
                           &input.environment, error);
    return input;
}

const char *PythonTool(std::string_view command) {
    if (command == "demo") {
        return "share_demo.py";
    }
    if (command == "pool") {
        return "compute_pool.py";
    }
    if (command == "probe") {
        return "compute_probe.py";
    }
    if (command == "predict" || command == "nearest") {
        return "compute_tables.py";
    }
    return nullptr;
}

} // namespace

int main(int argc, char **argv) {
    const auto *tool = argc >= 2 ? PythonTool(argv[1]) : nullptr;
    if (tool != nullptr) {
        std::error_code error;
        const auto bin = std::filesystem::canonical("/proc/self/exe", error).parent_path();
        if (error) {
            std::cerr << "cannot locate the DReX installation\n";
            return 1;
        }
        if (std::string_view(argv[1]) != "demo" && std::string_view(argv[1]) != "pool" &&
            EnvironmentValue("DREX_CONTROLLER_ADDRESS").empty()) {
            // The Python tools read the environment, not the saved user
            // configuration. Private demo pools never use either.
            const auto saved = drex::client::ResolveClientController(ConfigOptions());
            if (!saved.ok()) {
                std::cerr << saved.error << '\n';
                return 1;
            }
            if (setenv("DREX_CONTROLLER_ADDRESS", saved.address.c_str(), 1) != 0) {
                std::cerr << "cannot pass the Controller address to drex " << argv[1] << '\n';
                return 1;
            }
        }
        std::string script = (bin / "drex-tools" / tool).string();
        char python[] = "python3";
        char no_cache[] = "-B";
        std::vector<char *> args{python, no_cache, script.data()};
        const int first = std::string_view(tool) == "compute_tables.py" ? 1 : 2;
        args.insert(args.end(), argv + first, argv + argc);
        args.push_back(nullptr);
        execvp(python, args.data());
        std::cerr << "drex " << argv[1] << " requires Python 3\n";
        return 1;
    }
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "help")) {
        std::cout << kUsage << "\nUse --helpfull for all flags.\n";
        return 0;
    }
    absl::SetProgramUsageMessage(std::string(kUsage));
    const std::vector<char *> positionals = absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();
    const drex::client::ComputeOptions compute{absl::GetFlag(FLAGS_weight), absl::GetFlag(FLAGS_timings),
                                                absl::GetFlag(FLAGS_min_tier), absl::GetFlag(FLAGS_renew_seconds),
                                                absl::GetFlag(FLAGS_f32), absl::GetFlag(FLAGS_priority),
                                                absl::GetFlag(FLAGS_steps), absl::GetFlag(FLAGS_prepare),
                                                absl::GetFlag(FLAGS_try_now), absl::GetFlag(FLAGS_print_task_id),
                                                absl::GetFlag(FLAGS_query_batch), absl::GetFlag(FLAGS_queue_seconds),
                                                absl::GetFlag(FLAGS_yield_hints), absl::GetFlag(FLAGS_idle_only),
                                                absl::GetFlag(FLAGS_node).id, absl::GetFlag(FLAGS_metric),
                                                absl::GetFlag(FLAGS_data_path)};
    const std::string_view action = positionals.size() >= 2 ? positionals[1] : "";
    const bool automatic = (action == "compute" || action == "matmul" || action == "apply" || action == "search" ||
                            action == "call") &&
                           positionals.size() >= 3 && std::string_view(positionals[2]) == "auto";
    if (compute.idle_only && !compute.try_now && !automatic) {
        std::cerr << "--idle_only requires --try_now\n";
        return 2;
    }
    if (compute.yield_hints && (!compute.timings || positionals.size() < 2 ||
                                std::string_view(positionals[1]) != "apply")) {
        std::cerr << "--yield_hints requires apply --timings\n";
        return 2;
    }
    if (automatic && compute.queue_seconds != 0) {
        std::cerr << "auto selects native capacity immediately and cannot use --queue_seconds\n";
        return 2;
    }
    if (compute.queue_seconds != 0 && compute.try_now) {
        std::cerr << "--queue_seconds and --try_now cannot be combined\n";
        return 2;
    }
    if (compute.metric != "cosine" && (action != "search" || compute.metric != "dot")) {
        std::cerr << "use --metric=cosine or --metric=dot with search\n";
        return 2;
    }
    if (compute.query_batch != 1 && (positionals.size() < 2 || std::string_view(positionals[1]) != "search")) {
        std::cerr << "--query_batch requires search\n";
        return 2;
    }
    if (compute.prepare && (positionals.size() < 2 ||
                            (std::string_view(positionals[1]) != "apply" && std::string_view(positionals[1]) != "search"))) {
        std::cerr << "--prepare requires apply or search\n";
        return 2;
    }
    if (compute.steps != 1 && (positionals.size() < 2 || std::string_view(positionals[1]) != "apply")) {
        std::cerr << "--steps requires apply\n";
        return 2;
    }
    if (compute.binary_f32) {
        const std::string_view command = positionals.size() >= 2 ? positionals[1] : "";
        if (command != "search" && command != "matmul" && command != "apply") {
            std::cerr << "--f32 requires search, matmul or apply\n";
            return 2;
        }
        if (isatty(STDIN_FILENO) || (command != "search" && isatty(STDOUT_FILENO))) {
            std::cerr << "--f32 requires redirected binary streams\n";
            return 2;
        }
    }
    const drex::client::OperatorOptions operators{absl::GetFlag(FLAGS_config), absl::GetFlag(FLAGS_frame)};
    if (action != "call" && (!operators.config_path.empty() || operators.frame_bytes != 0)) {
        std::cerr << "--config and --frame require call\n";
        return 2;
    }
    if (action == "search" || action == "matmul" || action == "apply" || action == "compute" || action == "call") {
        const auto controller = drex::client::ResolveClientController(ConfigOptions());
        if (!controller.ok()) {
            std::cerr << controller.error << '\n';
            return static_cast<int>(drex::client::ClientExitCode::kUsage);
        }
        if (action == "search") {
            return drex::client::RunSearch(controller.address, positionals, compute);
        }
        if (action == "call") {
            return drex::client::RunOperatorCall(controller.address, positionals, compute, operators);
        }
        if (action == "compute") {
            return drex::client::RunComputeDemo(controller.address, positionals.size() == 3 ? positionals[2] : "",
                                                compute);
        }
        return drex::client::RunMatmul(controller.address, positionals, compute);
    }

    if (compute.weight != 100 || compute.timings || !compute.minimum_tier.empty() ||
        compute.renew_seconds != 0 || compute.priority != 0 || compute.try_now || compute.print_task_id ||
        compute.queue_seconds != 0 || compute.node_id || compute.data_path != "auto") {
        std::cerr << "--weight, --data_path, --try_now, --queue_seconds, --print_task_id, --priority, --timings, --node, --min_tier and --renew_seconds apply only to compute sessions\n";
        return 2;
    }

    bool input_ok = false;
    std::string input_error;
    drex::client::ClientCommandInput input =
        MakeCommandInput(positionals, &input_ok, &input_error);
    if (!input_ok) {
        std::cerr << input_error << '\n';
        return static_cast<int>(drex::client::ClientExitCode::kUsage);
    }
    const auto config_options = ConfigOptions();
    if (action == "operators") {
        const auto controller = drex::client::ResolveClientController(config_options);
        if (!controller.ok()) {
            std::cerr << controller.error << '\n';
            return static_cast<int>(drex::client::ClientExitCode::kUsage);
        }
        return drex::client::RunOperatorList(controller.address, positionals, input.output_format, input.rich_output);
    }
    if (!input.positional_arguments.empty() &&
        input.positional_arguments.front() == "config") {
        return static_cast<int>(RunConfigCommand(input, config_options));
    }
    drex::client::ClientCommandParseResult parsed =
        drex::client::ParseClientCommand(std::move(input));
    if (!parsed.ok()) {
        std::cerr << parsed.error << "\nUse drex --help for examples.\n";
        return static_cast<int>(drex::client::ClientExitCode::kUsage);
    }

    drex::client::BrpcControllerClientOptions client_options;
    const auto resolved = drex::client::ResolveClientController(config_options);
    if (!resolved.ok()) {
        std::cerr << resolved.error << '\n';
        return static_cast<int>(drex::client::ClientExitCode::kUsage);
    }
    client_options.controller_address = resolved.address;
    client_options.timeout_ms = absl::GetFlag(FLAGS_rpc_timeout_ms);
    client_options.max_retry = absl::GetFlag(FLAGS_rpc_max_retry);
    client_options.rpc_transport = absl::GetFlag(FLAGS_rpc_transport);
    drex::client::BrpcControllerClient client(client_options);
    if (!client.ready()) {
        std::cerr << "failed to initialize Controller client: "
                  << client.initialization_error() << '\n';
        return static_cast<int>(drex::client::ClientExitCode::kRpcFailure);
    }
    if (client_options.rpc_transport == "rdma") {
        std::cerr << "RDMA requested; negotiated transport is unverified and bRPC may fall back to TCP.\n";
    }

    return static_cast<int>(drex::client::RunClientCommand(
        client, *parsed.command, std::cout, std::cerr));
}
