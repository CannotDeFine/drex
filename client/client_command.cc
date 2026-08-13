#include "client/client_command.h"

#include "common/control_limits.h"
#include "common/diagnostic_text.h"

#include <google/protobuf/util/json_util.h>
#include <google/protobuf/message.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace drex::client {
namespace {

namespace api = ::drex::control::v1;

struct CommandStreams {
    std::ostream &output;
    std::ostream &error;
};

ClientCommandParseResult ParseFailure(std::string message) {
    return {std::nullopt, std::move(message)};
}

ClientCommandParseResult ParseTaskLookup(const ClientCommandInput &input,
                                         ClientCommandKind kind) {
    if (input.positional_arguments.size() != 1) {
        return ParseFailure("this command does not accept process arguments");
    }
    if (!control_limits::IsStableIdentifier(input.task_id)) {
        return ParseFailure("--task_id must contain 1 to 255 bytes");
    }
    ClientCommand command;
    command.kind = kind;
    command.task_id = input.task_id;
    return {std::move(command), {}};
}

ClientCommandParseResult ParseList(const ClientCommandInput &input,
                                   ClientCommandKind kind) {
    if (input.positional_arguments.size() != 1) {
        return ParseFailure("this command does not accept arguments");
    }
    if (input.page_size <= 0 ||
        input.page_size > static_cast<std::int64_t>(
                              control_limits::kMaximumListPageSize)) {
        return ParseFailure("--page_size must be between 1 and 64");
    }
    if (!control_limits::IsOptionalStableIdentifier(input.page_token)) {
        return ParseFailure("--page_token must not exceed 255 bytes");
    }
    ClientCommand command;
    command.kind = kind;
    command.page_size = static_cast<std::uint32_t>(input.page_size);
    command.page_token = input.page_token;
    return {std::move(command), {}};
}

ClientCommandParseResult ParseSubmit(const ClientCommandInput &input) {
    if (!control_limits::IsStableIdentifier(input.task_id)) {
        return ParseFailure("--task_id must contain 1 to 255 bytes");
    }
    if (input.positional_arguments.size() < 2) {
        return ParseFailure("submit requires an absolute executable path");
    }
    if (input.positional_arguments[1].empty() ||
        input.positional_arguments[1].front() != '/') {
        return ParseFailure("the task executable must be an absolute path");
    }
    if (input.working_directory.empty() ||
        input.working_directory.front() != '/') {
        return ParseFailure("--working_directory must be an absolute path");
    }
    if (input.cpu_core_count < 0 ||
        input.cpu_core_count > static_cast<std::int64_t>(
                                   control_limits::kMaximumCpuCoreIds)) {
        return ParseFailure("--cpu_core_count must not exceed 65536");
    }
    if (input.cpu_core_count == 0 || input.memory_bytes == 0) {
        return ParseFailure(
            "CPU submit requires positive CPU cores and memory bytes");
    }
    const bool has_gpu_constraints =
        !input.gpu_profile.empty() || !input.gpu_minimum_tier.empty() ||
        input.gpu_memory_bytes != 0 || input.gpu_compute_units != 0 ||
        input.gpu_share != 0;
    if (input.gpu_count < 0 || input.gpu_count > 1) {
        return ParseFailure(
            "--gpu_count must be 0 or 1 for the current XSched backend");
    }
    if (input.gpu_count == 0 && has_gpu_constraints) {
        return ParseFailure(
            "--gpu_count=1 is required when GPU constraints are specified");
    }
    if (!control_limits::IsOptionalStableIdentifier(input.gpu_profile)) {
        return ParseFailure("--gpu_profile must not exceed 255 bytes");
    }
    api::ComputeTier gpu_minimum_tier =
        api::COMPUTE_TIER_UNSPECIFIED;
    if (!input.gpu_minimum_tier.empty()) {
        if (input.gpu_minimum_tier == "low") {
            gpu_minimum_tier = api::COMPUTE_TIER_LOW;
        } else if (input.gpu_minimum_tier == "medium") {
            gpu_minimum_tier = api::COMPUTE_TIER_MEDIUM;
        } else if (input.gpu_minimum_tier == "high") {
            gpu_minimum_tier = api::COMPUTE_TIER_HIGH;
        } else {
            return ParseFailure(
                "--gpu_minimum_tier must be low, medium, or high");
        }
    }
    if (input.gpu_compute_units < 0 ||
        input.gpu_compute_units > std::numeric_limits<std::uint32_t>::max()) {
        return ParseFailure(
            "--gpu_compute_units must fit an unsigned 32-bit integer");
    }
    if (input.gpu_count == 1 &&
        (input.gpu_share <= 0 || input.gpu_share > 100)) {
        return ParseFailure(
            "GPU submit requires --gpu_share between 1 and 100");
    }
    if (input.lease_duration_ms <= 0) {
        return ParseFailure("--lease_duration_ms must be positive");
    }
    if (input.positional_arguments.size() - 1 >
            control_limits::kMaximumArguments ||
        input.environment.size() >
            control_limits::kMaximumEnvironmentEntries) {
        return ParseFailure(
            "process argv and environment exceed their allowed counts");
    }
    std::size_t process_bytes = input.working_directory.size();
    for (auto argument = std::next(input.positional_arguments.begin());
         argument != input.positional_arguments.end(); ++argument) {
        if (argument->size() > control_limits::kMaximumArgumentBytes ||
            argument->find('\0') != std::string::npos) {
            return ParseFailure(
                "process arguments must be bounded and contain no NUL bytes");
        }
        process_bytes += argument->size();
    }
    if (input.working_directory.size() >
            control_limits::kMaximumArgumentBytes ||
        input.working_directory.find('\0') != std::string::npos) {
        return ParseFailure(
            "--working_directory must be bounded and contain no NUL bytes");
    }
    for (const auto &[key, value] : input.environment) {
        if (key.empty() ||
            key.size() > control_limits::kMaximumEnvironmentKeyBytes ||
            key.find('=') != std::string::npos ||
            key.find('\0') != std::string::npos ||
            value.size() >
                control_limits::kMaximumEnvironmentValueBytes ||
            value.find('\0') != std::string::npos) {
            return ParseFailure(
                "process environment contains an invalid key or value");
        }
        process_bytes += key.size() + value.size();
    }
    if (process_bytes > control_limits::kMaximumProcessBytes) {
        return ParseFailure("process specification exceeds 65536 bytes");
    }

    ClientCommand command;
    command.kind = ClientCommandKind::kSubmit;
    auto *request = &command.submit_request;
    request->set_lease_duration_ms(
        static_cast<std::uint64_t>(input.lease_duration_ms));
    auto *task = request->mutable_task();
    task->set_task_id(input.task_id);
    task->mutable_resources()->set_cpu_core_count(
        static_cast<std::uint32_t>(input.cpu_core_count));
    task->mutable_resources()->set_memory_bytes(input.memory_bytes);
    if (input.gpu_count == 1) {
        auto *gpu = task->mutable_resources()->add_compute_resources();
        gpu->set_kind(api::COMPUTE_KIND_GPU);
        gpu->set_count(1);
        gpu->set_minimum_tier(gpu_minimum_tier);
        gpu->set_profile(input.gpu_profile);
        gpu->set_memory_bytes(input.gpu_memory_bytes);
        gpu->set_compute_units(
            static_cast<std::uint32_t>(input.gpu_compute_units));
        gpu->set_utilization_percent(
            static_cast<std::uint32_t>(input.gpu_share));
    }
    auto *process = task->mutable_process();
    for (auto argument = std::next(input.positional_arguments.begin());
         argument != input.positional_arguments.end(); ++argument) {
        process->add_argv(*argument);
    }
    process->set_working_directory(input.working_directory);
    process->mutable_environment()->insert(input.environment.begin(),
                                           input.environment.end());
    return {std::move(command), {}};
}

ClientCommandParseResult ParseWait(const ClientCommandInput &input) {
    ClientCommandParseResult parsed =
        ParseTaskLookup(input, ClientCommandKind::kWait);
    if (!parsed.ok()) {
        return parsed;
    }
    if (input.poll_interval_ms <= 0) {
        return ParseFailure("--poll_interval_ms must be positive");
    }
    if (input.wait_timeout_ms < 0) {
        return ParseFailure("--wait_timeout_ms must not be negative");
    }
    parsed.command->poll_interval =
        std::chrono::milliseconds(input.poll_interval_ms);
    parsed.command->wait_timeout =
        std::chrono::milliseconds(input.wait_timeout_ms);
    return parsed;
}

ClientCommandParseResult ParseShare(const ClientCommandInput &input) {
    ClientCommandParseResult parsed =
        ParseTaskLookup(input, ClientCommandKind::kShare);
    if (!parsed.ok()) {
        return parsed;
    }
    if (input.compute_share <= 0 || input.compute_share > 100) {
        return ParseFailure("--compute_share must be between 1 and 100");
    }
    if (!control_limits::IsOptionalStableIdentifier(input.resource_id)) {
        return ParseFailure("--resource_id must not exceed 255 bytes");
    }
    auto *request = &parsed.command->share_request;
    request->set_task_id(input.task_id);
    request->set_resource_id(input.resource_id);
    request->set_utilization_percent(
        static_cast<std::uint32_t>(input.compute_share));
    request->set_expected_revision(input.expected_revision);
    return parsed;
}

ClientCommandParseResult ApplyOutputFormat(ClientCommandParseResult parsed,
                                           const std::string &format,
                                           bool rich_output) {
    if (!parsed.ok()) {
        return parsed;
    }
    if (format == "json" || format == "auto") {
        parsed.command->output_format = ClientOutputFormat::kJson;
        parsed.command->rich_output = false;
        return parsed;
    }
    if (format == "table") {
        parsed.command->output_format = ClientOutputFormat::kTable;
        parsed.command->rich_output = rich_output;
        return parsed;
    }
    return ParseFailure("--output must be auto, table, or json");
}

struct TableColumn {
    std::string heading;
    std::size_t maximum_width{0};
};

struct TablePresentation {
    std::string_view title;
    std::string_view summary;
    std::string_view empty_message;
};

constexpr std::string_view kPanelIndent = "  ";

enum class TableTone {
    kDefault,
    kAccent,
    kSuccess,
    kWarning,
    kError,
    kDim,
};

struct TableCell {
    std::string text;
    TableTone tone{TableTone::kDefault};
};

struct TableRow {
    std::vector<TableCell> cells;
    std::vector<TableCell> details;
};

TableCell Cell(std::string text, TableTone tone = TableTone::kDefault) {
    return {std::move(text), tone};
}

std::string Repeat(std::string_view value, std::size_t count) {
    std::string repeated;
    repeated.reserve(value.size() * count);
    for (std::size_t index = 0; index < count; ++index) {
        repeated.append(value);
    }
    return repeated;
}

const char *ToneColor(TableTone tone) {
    switch (tone) {
    case TableTone::kDefault:
        return "";
    case TableTone::kAccent:
        return "\033[1;36m";
    case TableTone::kSuccess:
        return "\033[1;32m";
    case TableTone::kWarning:
        return "\033[1;33m";
    case TableTone::kError:
        return "\033[1;31m";
    case TableTone::kDim:
        return "\033[2m";
    }
    return "";
}

void WriteCell(std::ostream &output, std::string_view text, TableTone tone,
               std::size_t width, bool rich_output) {
    if (rich_output && tone != TableTone::kDefault) {
        output << ToneColor(tone) << text << "\033[0m";
    } else {
        output << text;
    }
    const std::size_t display_width = diagnostics::DisplayWidth(text);
    if (display_width < width) {
        output << std::string(width - display_width, ' ');
    }
}

void WriteRule(std::ostream &output, std::size_t width, bool rich_output,
               std::string_view character = "─") {
    output << kPanelIndent;
    if (rich_output) {
        output << "\033[2;36m";
    }
    output << Repeat(character, width);
    if (rich_output) {
        output << "\033[0m";
    }
    output << '\n';
}

bool PrintTable(const TablePresentation &presentation,
                const std::vector<TableColumn> &columns,
                const std::vector<TableRow> &rows, bool rich_output,
                std::ostream &output, std::string *error) {
    std::vector<std::size_t> widths;
    widths.reserve(columns.size());
    for (std::size_t column = 0; column < columns.size(); ++column) {
        std::size_t width =
            diagnostics::DisplayWidth(columns[column].heading);
        for (const auto &row : rows) {
            if (column < row.cells.size()) {
                const std::string value = diagnostics::FormatCell(
                    row.cells[column].text, columns[column].maximum_width);
                width =
                    std::max(width, diagnostics::DisplayWidth(value));
            }
        }
        widths.push_back(width);
    }

    constexpr std::size_t kColumnGap = 3;
    std::size_t table_width = 0;
    for (const std::size_t width : widths) {
        if (table_width != 0) {
            table_width += kColumnGap;
        }
        table_width += width;
    }
    const std::string label = "DReX // " + std::string(presentation.title);
    table_width = std::max(
        {table_width, diagnostics::DisplayWidth(label),
         diagnostics::DisplayWidth(presentation.summary),
         diagnostics::DisplayWidth(presentation.empty_message)});
    output << kPanelIndent;
    WriteCell(output, label, TableTone::kAccent,
              diagnostics::DisplayWidth(label), rich_output);
    output << '\n';
    output << kPanelIndent;
    WriteCell(output, presentation.summary, TableTone::kDim,
              diagnostics::DisplayWidth(presentation.summary), rich_output);
    output << '\n';
    WriteRule(output, table_width, rich_output, "━");

    output << kPanelIndent;
    for (std::size_t column = 0; column < columns.size(); ++column) {
        if (column != 0) {
            output << std::string(kColumnGap, ' ');
        }
        WriteCell(output, columns[column].heading, TableTone::kAccent,
                  widths[column], rich_output);
    }
    output << '\n';
    WriteRule(output, table_width, rich_output);

    if (rows.empty()) {
        output << kPanelIndent;
        WriteCell(output, presentation.empty_message, TableTone::kDim,
                  diagnostics::DisplayWidth(presentation.empty_message),
                  rich_output);
        output << '\n';
    }
    for (const auto &row : rows) {
        output << kPanelIndent;
        for (std::size_t column = 0; column < columns.size(); ++column) {
            if (column != 0) {
                output << std::string(kColumnGap, ' ');
            }
            const TableCell cell = column < row.cells.size()
                                       ? row.cells[column]
                                       : Cell(std::string{});
            const std::string value =
                diagnostics::FormatCell(cell.text, widths[column]);
            WriteCell(output, value, cell.tone, widths[column], rich_output);
        }
        output << '\n';
        for (std::size_t detail = 0; detail < row.details.size(); ++detail) {
            const bool last_detail = detail + 1 == row.details.size();
            constexpr std::size_t kMaximumDetailLines = 3;
            const auto lines = diagnostics::FormatLines(
                row.details[detail].text, table_width - 5,
                kMaximumDetailLines);
            for (std::size_t line = 0; line < lines.size(); ++line) {
                output << kPanelIndent << "  ";
                if (line == 0) {
                    output << (last_detail ? "╰─ " : "├─ ");
                } else {
                    output << (last_detail ? "   " : "│  ");
                }
                WriteCell(output, lines[line], row.details[detail].tone,
                          diagnostics::DisplayWidth(lines[line]), rich_output);
                output << '\n';
            }
        }
    }
    WriteRule(output, table_width, rich_output, "━");
    if (!output) {
        *error = "failed to write Controller response";
        return false;
    }
    return true;
}

std::string LowerEnumName(std::string name, std::string_view prefix) {
    if (name.rfind(prefix, 0) == 0) {
        name.erase(0, prefix.size());
    }
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return name;
}

std::string HumanBytes(std::uint64_t bytes) {
    if (bytes == 0) {
        return "-";
    }
    constexpr const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double value = static_cast<double>(bytes);
    std::size_t unit = 0;
    while (value >= 1'024.0 && unit + 1 < std::size(units)) {
        value /= 1'024.0;
        ++unit;
    }
    std::ostringstream output;
    output << std::fixed << std::setprecision(value < 10.0 && unit != 0 ? 1 : 0)
           << value << ' ' << units[unit];
    return output.str();
}

std::string Endpoint(const api::AgentEndpoint &endpoint) {
    if (endpoint.host().empty() || endpoint.port() == 0) {
        return "-";
    }
    const bool ipv6 = endpoint.host().find(':') != std::string::npos;
    return (ipv6 ? "[" : "") + endpoint.host() + (ipv6 ? "]" : "") +
           ":" + std::to_string(endpoint.port());
}

std::string UnixMillis(std::int64_t unix_ms) {
    if (unix_ms <= 0) {
        return "-";
    }
    const std::time_t seconds = static_cast<std::time_t>(unix_ms / 1'000);
    const std::int64_t milliseconds = unix_ms % 1'000;
    std::tm utc{};
    if (gmtime_r(&seconds, &utc) == nullptr) {
        return std::to_string(unix_ms);
    }
    std::ostringstream output;
    output << std::put_time(&utc, "%Y-%m-%dT%H:%M:%S") << '.'
           << std::setfill('0') << std::setw(3) << milliseconds << 'Z';
    return output.str();
}

std::string ComputeKindLabel(api::ComputeKind kind,
                             const std::string &custom_kind) {
    if (kind == api::COMPUTE_KIND_CUSTOM && !custom_kind.empty()) {
        return custom_kind;
    }
    std::string label =
        LowerEnumName(api::ComputeKind_Name(kind), "COMPUTE_KIND_");
    std::transform(label.begin(), label.end(), label.begin(),
                   [](unsigned char ch) {
                       return static_cast<char>(std::toupper(ch));
                   });
    return label;
}

std::string DeviceInventory(const api::NodeDescriptor &node) {
    std::map<std::string, std::size_t> counts;
    for (const auto &resource : node.compute_resources()) {
        ++counts[ComputeKindLabel(resource.kind(), resource.custom_kind())];
    }
    if (counts.empty()) {
        return "-";
    }
    std::ostringstream output;
    bool first = true;
    for (const auto &[kind, count] : counts) {
        if (!first) {
            output << ", ";
        }
        first = false;
        output << kind << " x" << count;
    }
    return output.str();
}

std::string AcceleratorControl(const api::NodeDescriptor &node) {
    for (const auto &resource : node.compute_resources()) {
        const auto backend = resource.labels().find("drex.control.backend");
        if (backend == resource.labels().end()) {
            continue;
        }
        const auto policy = resource.labels().find("drex.control.policy");
        const auto granularity =
            resource.labels().find("drex.control.granularity");
        const auto sharing = resource.labels().find("drex.control.share");
        std::string summary = backend->second;
        if (policy != resource.labels().end()) {
            summary.append(" / ");
            summary.append(policy->second);
        }
        if (sharing != resource.labels().end()) {
            summary.append(" / ");
            summary.append(sharing->second);
        }
        if (granularity != resource.labels().end()) {
            summary.push_back(' ');
            summary.append(granularity->second);
        }
        const auto compute_isolation =
            resource.labels().find("drex.isolation.compute");
        const auto memory_isolation =
            resource.labels().find("drex.isolation.memory");
        const auto device_isolation =
            resource.labels().find("drex.isolation.device");
        if ((compute_isolation != resource.labels().end() &&
             compute_isolation->second == "false") ||
            (memory_isolation != resource.labels().end() &&
             memory_isolation->second == "false") ||
            (device_isolation != resource.labels().end() &&
             device_isolation->second == "false")) {
            summary.append(" / no hardware isolation");
        }
        return summary;
    }
    return {};
}

std::string TaskResources(const api::ResourceRequirements &resources) {
    std::ostringstream output;
    output << resources.cpu_core_count() << " cores / "
           << HumanBytes(resources.memory_bytes());
    for (const auto &resource : resources.compute_resources()) {
        output << " / "
               << ComputeKindLabel(resource.kind(), resource.custom_kind())
               << " x" << resource.count();
    }
    if (resources.has_network()) {
        output << " / network";
    }
    return output.str();
}

template <typename Placement>
std::string PlacedTaskResources(const Placement &placement) {
    std::ostringstream output;
    output << placement.cpu_core_ids_size() << " cores / "
           << HumanBytes(placement.memory_bytes());
    std::map<std::string, std::size_t> compute_counts;
    for (const auto &resource : placement.compute_resources()) {
        ++compute_counts[ComputeKindLabel(resource.kind(),
                                          resource.custom_kind())];
    }
    for (const auto &[kind, count] : compute_counts) {
        output << " / " << kind << " x" << count;
    }
    if (placement.has_network()) {
        output << " / network";
    }
    return output.str();
}

std::string TaskNode(const api::TaskRecord &task) {
    if (task.has_allocation()) {
        return task.allocation().node_id();
    }
    if (task.has_placement()) {
        return task.placement().node_id();
    }
    return "-";
}

std::string TaskResourceSummary(const api::TaskRecord &task) {
    if (task.has_allocation()) {
        return PlacedTaskResources(task.allocation());
    }
    if (task.has_placement()) {
        return PlacedTaskResources(task.placement());
    }
    return TaskResources(task.spec().resources());
}

template <typename ComputeResources>
std::string ComputeShareSummary(const ComputeResources &resources) {
    std::ostringstream output;
    bool first = true;
    for (const auto &resource : resources) {
        if (resource.kind() == api::COMPUTE_KIND_CPU ||
            resource.utilization_percent() == 0) {
            continue;
        }
        if (!first) {
            output << ", ";
        }
        first = false;
        output << ComputeKindLabel(resource.kind(), resource.custom_kind())
               << '=' << resource.utilization_percent() << "/100";
    }
    return output.str();
}

std::string TaskComputeShares(const api::TaskRecord &task) {
    if (task.has_allocation()) {
        return ComputeShareSummary(task.allocation().compute_resources());
    }
    if (task.has_placement()) {
        return ComputeShareSummary(task.placement().compute_resources());
    }
    return ComputeShareSummary(task.spec().resources().compute_resources());
}

std::string TaskComputeShareUpdate(const api::TaskRecord &task) {
    if (!task.has_compute_share_update()) {
        return {};
    }
    const auto &update = task.compute_share_update();
    std::ostringstream output;
    output << "r" << update.revision() << ' '
           << LowerEnumName(
                  api::TaskComputeShareUpdateState_Name(update.state()),
                  "task_compute_share_update_state_")
           << "  " << update.resource_id() << ' '
           << update.previous_utilization_percent() << "→"
           << update.target_utilization_percent();
    if (!update.message().empty()) {
        output << "  " << update.message();
    }
    return output.str();
}

std::string LeaseRemaining(const api::TaskRecord &task) {
    if (!task.has_allocation() || !task.allocation().has_lease()) {
        return "-";
    }
    const std::uint64_t milliseconds =
        task.allocation().lease().remaining_duration_ms();
    if (milliseconds < 1'000) {
        return std::to_string(milliseconds) + " ms";
    }
    std::ostringstream output;
    output << std::fixed << std::setprecision(milliseconds < 10'000 ? 1 : 0)
           << static_cast<double>(milliseconds) / 1'000.0 << " s";
    return output.str();
}

TableRow NodeRow(const api::NodeRecord &record) {
    std::string diagnostic = record.workload_health_error();
    if (diagnostic.empty() && record.health() == api::NODE_HEALTH_STALE) {
        diagnostic = "heartbeat is stale";
    }
    const std::string health = LowerEnumName(
        api::NodeHealth_Name(record.health()), "NODE_HEALTH_");
    const bool ready = record.health() == api::NODE_HEALTH_HEALTHY &&
                       record.node().accepts_tasks();
    TableRow row;
    row.cells = {
        Cell(record.node().node_id(), TableTone::kAccent),
        Cell(health, record.health() == api::NODE_HEALTH_HEALTHY
                         ? TableTone::kSuccess
                         : TableTone::kWarning),
        Cell(record.node().accepts_tasks() ? "accepting" : "draining",
             ready ? TableTone::kSuccess : TableTone::kWarning),
        Cell(Endpoint(record.node().endpoint())),
        Cell(std::to_string(record.node().cpu_core_count()) + " cores / " +
             HumanBytes(record.node().memory_bytes())),
        Cell(DeviceInventory(record.node())),
    };
    row.details.push_back(
        Cell("last heartbeat  " + UnixMillis(record.last_heartbeat_unix_ms()),
             TableTone::kDim));
    const std::string accelerator_control = AcceleratorControl(record.node());
    if (!accelerator_control.empty()) {
        row.details.push_back(
            Cell("accelerator     " + accelerator_control,
                 TableTone::kAccent));
    }
    if (!diagnostic.empty()) {
        row.details.push_back(
            Cell("diagnostic      " + diagnostic, TableTone::kWarning));
    }
    return row;
}

TableTone TaskStateTone(api::TaskState state) {
    switch (state) {
    case api::TASK_STATE_SUCCEEDED:
        return TableTone::kSuccess;
    case api::TASK_STATE_PENDING:
    case api::TASK_STATE_CANCELING:
        return TableTone::kWarning;
    case api::TASK_STATE_FAILED:
    case api::TASK_STATE_CANCELED:
    case api::TASK_STATE_EXPIRED:
        return TableTone::kError;
    case api::TASK_STATE_ALLOCATED:
    case api::TASK_STATE_RUNNING:
        return TableTone::kAccent;
    case api::TASK_STATE_UNSPECIFIED:
        return TableTone::kDim;
    default:
        return TableTone::kDefault;
    }
}

TableRow TaskRow(const api::TaskRecord &task) {
    const bool placed = task.has_allocation() || task.has_placement();
    TableRow row;
    row.cells = {
        Cell(task.spec().task_id(), TableTone::kAccent),
        Cell(LowerEnumName(api::TaskState_Name(task.state()), "TASK_STATE_"),
             TaskStateTone(task.state())),
        Cell(TaskNode(task), placed ? TableTone::kAccent : TableTone::kDim),
        Cell(TaskResourceSummary(task)),
        Cell(LeaseRemaining(task), task.has_allocation() ? TableTone::kDefault
                                                         : TableTone::kDim),
    };
    const std::string compute_shares = TaskComputeShares(task);
    if (!compute_shares.empty()) {
        row.details.push_back(
            Cell("compute share  " + compute_shares, TableTone::kAccent));
    }
    const std::string compute_share_update =
        TaskComputeShareUpdate(task);
    if (!compute_share_update.empty()) {
        const bool pending =
            task.compute_share_update().state() ==
            api::TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING;
        row.details.push_back(Cell("share update   " + compute_share_update,
                                   pending ? TableTone::kWarning
                                           : TableTone::kAccent));
    }
    if (!task.status_message().empty()) {
        row.details.push_back(Cell("status  " + task.status_message()));
    }
    return row;
}

bool PrintNodesTable(const api::ListNodesResponse &response,
                     bool rich_output, std::ostream &output,
                     std::string *error) {
    const std::vector<TableColumn> columns = {
        {"NODE", 18},
        {"HEALTH", 8},
        {"ADMISSION", 10},
        {"ENDPOINT", 22},
        {"CAPACITY", 20},
        {"DEVICES", 18},
    };
    std::vector<TableRow> rows;
    rows.reserve(static_cast<std::size_t>(response.nodes_size()));
    for (const auto &node : response.nodes()) {
        rows.push_back(NodeRow(node));
    }
    std::size_t healthy = 0;
    std::size_t accepting = 0;
    for (const auto &node : response.nodes()) {
        healthy += node.health() == api::NODE_HEALTH_HEALTHY ? 1 : 0;
        accepting += node.node().accepts_tasks() ? 1 : 0;
    }
    const std::string summary =
        std::to_string(response.nodes_size()) + " shown  |  " +
        std::to_string(healthy) + " healthy  |  " +
        std::to_string(accepting) + " accepting  |  " +
        std::to_string(static_cast<std::size_t>(response.nodes_size()) -
                       accepting) +
        " draining" +
        (response.next_page_token().empty()
             ? std::string{}
             : "  |  more available; use JSON for next token");
    return PrintTable({"RESOURCE POOL / NODES", summary,
                       "No nodes are registered in this resource pool."},
                      columns, rows, rich_output, output, error);
}

bool PrintTasksTable(const std::vector<const api::TaskRecord *> &tasks,
                     bool rich_output, std::ostream &output,
                     std::string *error,
                     std::string_view next_page_token = {}) {
    const std::vector<TableColumn> columns = {
        {"TASK", 20},
        {"STATE", 10},
        {"NODE", 18},
        {"RESOURCES", 30},
        {"LEASE", 10},
    };
    std::vector<TableRow> rows;
    rows.reserve(tasks.size());
    for (const api::TaskRecord *task : tasks) {
        rows.push_back(TaskRow(*task));
    }
    std::size_t pending = 0;
    std::size_t active = 0;
    std::size_t terminal = 0;
    for (const api::TaskRecord *task : tasks) {
        pending += task->state() == api::TASK_STATE_PENDING ? 1 : 0;
        active += task->state() == api::TASK_STATE_ALLOCATED ||
                          task->state() == api::TASK_STATE_RUNNING ||
                          task->state() == api::TASK_STATE_CANCELING
                      ? 1
                      : 0;
        terminal += IsTerminalTaskState(task->state()) ? 1 : 0;
    }
    const std::string summary =
        std::to_string(tasks.size()) + " shown  |  " +
        std::to_string(pending) + " pending  |  " + std::to_string(active) +
        " active  |  " + std::to_string(terminal) + " terminal" +
        (next_page_token.empty()
             ? std::string{}
             : "  |  more available; use JSON for next token");
    return PrintTable({"RESOURCE POOL / TASKS", summary,
                       "No tasks are currently retained by the Controller."},
                      columns, rows, rich_output, output, error);
}

bool PrintMessage(const google::protobuf::Message &message,
                  std::ostream &output, std::string *error) {
    google::protobuf::util::JsonPrintOptions options;
    options.add_whitespace = true;
    options.preserve_proto_field_names = true;
    std::string json;
    const auto status =
        google::protobuf::util::MessageToJsonString(message, &json, options);
    if (!status.ok()) {
        *error = "failed to serialize Controller response: " + status.ToString();
        return false;
    }
    output << json << '\n';
    if (!output) {
        *error = "failed to write Controller response";
        return false;
    }
    return true;
}

bool PrintTaskOutput(const api::TaskRecord &task, ClientOutputFormat format,
                     bool rich_output, std::ostream &output,
                     std::string *error) {
    if (format == ClientOutputFormat::kJson) {
        return PrintMessage(task, output, error);
    }
    return PrintTasksTable({&task}, rich_output, output, error);
}

ClientExitCode ReportRpcFailure(const ControllerCallStatus &call,
                                CommandStreams streams) {
    streams.error << "Controller RPC failed (" << call.error_code
                  << "): " << call.message << '\n';
    return ClientExitCode::kRpcFailure;
}

ClientExitCode FinishCall(const TaskCallResult &result,
                          ClientOutputFormat format, bool rich_output,
                          CommandStreams streams) {
    if (!result.call.ok()) {
        return ReportRpcFailure(result.call, streams);
    }
    std::string output_error;
    if (!PrintTaskOutput(result.task, format, rich_output, streams.output,
                         &output_error)) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode FinishNodeListCall(const NodeListCallResult &result,
                                  ClientOutputFormat format, bool rich_output,
                                  CommandStreams streams) {
    if (!result.call.ok()) {
        return ReportRpcFailure(result.call, streams);
    }
    std::string output_error;
    const bool printed = format == ClientOutputFormat::kJson
                             ? PrintMessage(result.response, streams.output,
                                            &output_error)
                             : PrintNodesTable(result.response, rich_output,
                                               streams.output, &output_error);
    if (!printed) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode FinishTaskListCall(const TaskListCallResult &result,
                                  ClientOutputFormat format, bool rich_output,
                                  CommandStreams streams) {
    if (!result.call.ok()) {
        return ReportRpcFailure(result.call, streams);
    }
    std::string output_error;
    bool printed = false;
    if (format == ClientOutputFormat::kJson) {
        printed = PrintMessage(result.response, streams.output, &output_error);
    } else {
        std::vector<const api::TaskRecord *> tasks;
        tasks.reserve(static_cast<std::size_t>(result.response.tasks_size()));
        for (const auto &task : result.response.tasks()) {
            tasks.push_back(&task);
        }
        printed =
            PrintTasksTable(tasks, rich_output, streams.output, &output_error,
                            result.response.next_page_token());
    }
    if (!printed) {
        streams.error << output_error << '\n';
        return ClientExitCode::kOutputFailure;
    }
    return ClientExitCode::kSuccess;
}

ClientExitCode WaitForTask(ControllerClient &client,
                           const ClientCommand &command,
                           CommandStreams streams) {
    const auto started = std::chrono::steady_clock::now();
    while (true) {
        TaskCallResult result = client.GetTask(command.task_id);
        if (!result.call.ok()) {
            return FinishCall(result, command.output_format,
                              command.rich_output, streams);
        }
        if (IsTerminalTaskState(result.task.state())) {
            const api::TaskState state = result.task.state();
            std::string output_error;
            if (!PrintTaskOutput(result.task, command.output_format,
                                 command.rich_output, streams.output,
                                 &output_error)) {
                streams.error << output_error << '\n';
                return ClientExitCode::kOutputFailure;
            }
            return state == api::TASK_STATE_SUCCEEDED
                       ? ClientExitCode::kSuccess
                       : ClientExitCode::kTaskUnsuccessful;
        }

        const auto elapsed = std::chrono::steady_clock::now() - started;
        if (command.wait_timeout.count() != 0 &&
            elapsed >= command.wait_timeout) {
            streams.error << "timed out waiting for task " << command.task_id
                          << '\n';
            return ClientExitCode::kWaitTimeout;
        }

        auto delay = command.poll_interval;
        if (command.wait_timeout.count() != 0) {
            const auto remaining =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    command.wait_timeout - elapsed);
            delay = std::min(delay, std::max(remaining,
                                             std::chrono::milliseconds(1)));
        }
        std::this_thread::sleep_for(delay);
    }
}

} // namespace

bool ClientCommandParseResult::ok() const { return command.has_value(); }

ClientCommandParseResult ParseClientCommand(const ClientCommandInput &input) {
    if (input.positional_arguments.empty()) {
        return ParseFailure(
            "a command is required: submit, nodes, get, tasks, cancel, share, or wait");
    }

    const std::string &name = input.positional_arguments.front();
    if (name == "submit") {
        return ApplyOutputFormat(ParseSubmit(input), input.output_format,
                                 input.rich_output);
    }
    if (name == "nodes") {
        return ApplyOutputFormat(ParseList(input, ClientCommandKind::kNodes),
                                 input.output_format, input.rich_output);
    }
    if (name == "get") {
        return ApplyOutputFormat(
            ParseTaskLookup(input, ClientCommandKind::kGet),
            input.output_format, input.rich_output);
    }
    if (name == "tasks") {
        return ApplyOutputFormat(ParseList(input, ClientCommandKind::kTasks),
                                 input.output_format, input.rich_output);
    }
    if (name == "cancel") {
        return ApplyOutputFormat(
            ParseTaskLookup(input, ClientCommandKind::kCancel),
            input.output_format, input.rich_output);
    }
    if (name == "share") {
        return ApplyOutputFormat(ParseShare(input), input.output_format,
                                 input.rich_output);
    }
    if (name == "wait") {
        return ApplyOutputFormat(ParseWait(input), input.output_format,
                                 input.rich_output);
    }
    return ParseFailure("unknown command '" + name +
                        "'; expected submit, nodes, get, tasks, cancel, share, or wait");
}

ClientExitCode RunClientCommand(ControllerClient &client,
                                const ClientCommand &command,
                                std::ostream &output, std::ostream &error) {
    CommandStreams streams{output, error};
    switch (command.kind) {
    case ClientCommandKind::kSubmit:
        return FinishCall(client.SubmitTask(command.submit_request),
                          command.output_format, command.rich_output, streams);
    case ClientCommandKind::kNodes: {
        api::ListNodesRequest request;
        request.set_page_size(command.page_size);
        request.set_page_token(command.page_token);
        const NodeListCallResult result = client.ListNodes(request);
        return FinishNodeListCall(result, command.output_format,
                                  command.rich_output, streams);
    }
    case ClientCommandKind::kGet:
        return FinishCall(client.GetTask(command.task_id),
                          command.output_format, command.rich_output, streams);
    case ClientCommandKind::kTasks: {
        api::ListTasksRequest request;
        request.set_page_size(command.page_size);
        request.set_page_token(command.page_token);
        const TaskListCallResult result = client.ListTasks(request);
        return FinishTaskListCall(result, command.output_format,
                                  command.rich_output, streams);
    }
    case ClientCommandKind::kCancel:
        return FinishCall(client.CancelTask(command.task_id),
                          command.output_format, command.rich_output, streams);
    case ClientCommandKind::kShare:
        return FinishCall(
            client.UpdateTaskComputeShare(command.share_request),
            command.output_format, command.rich_output, streams);
    case ClientCommandKind::kWait:
        return WaitForTask(client, command, streams);
    }
    error << "unsupported client command\n";
    return ClientExitCode::kUsage;
}

bool IsTerminalTaskState(api::TaskState state) {
    return state == api::TASK_STATE_SUCCEEDED ||
           state == api::TASK_STATE_FAILED ||
           state == api::TASK_STATE_CANCELED ||
           state == api::TASK_STATE_EXPIRED;
}

} // namespace drex::client
