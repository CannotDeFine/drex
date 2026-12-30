#include "client/client_output.h"

#include "client/compute_output.h"
#include "client/output_style.h"
#include "common/diagnostic_text.h"
#include "compute/shape.h"

#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <iomanip>
#include <iterator>
#include <map>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace drex::client {
namespace {
namespace api = ::drex::control::v1;

struct TableColumn {
    std::string heading;
};

struct TablePresentation {
    std::string_view title;
    std::string_view summary;
    std::string_view empty_message;
};

struct TableRow {
    std::vector<TableCell> cells;
};

std::string TableText(std::string_view text) {
    std::string escaped(text);
    for (std::size_t position = 0; (position = escaped.find('|', position)) !=
                                   std::string::npos;
         position += 6) {
        escaped.replace(position, 1, "[pipe]");
    }
    return escaped;
}

void WriteRule(std::ostream &output, const std::vector<std::size_t> &widths) {
    output << '+';
    for (const auto width : widths) {
        output << std::string(width + 2, '-') << '+';
    }
    output << '\n';
}

void WriteParagraph(std::ostream &output, std::string_view text, std::size_t width) {
    for (const auto &line : diagnostics::FormatLines(text, width, 1'024)) {
        output << line << '\n';
    }
}

bool PrintTable(const TablePresentation &presentation,
                const std::vector<TableColumn> &columns,
                const std::vector<TableRow> &rows, const ClientTableOptions &options,
                std::ostream &output, std::string *error) {
    if (options.maximum_width < 40) {
        *error = "table output needs at least 40 terminal columns; widen the terminal or use --output=json";
        return false;
    }
    std::vector<std::size_t> widths;
    std::size_t total_width = columns.size() * 3 + 1;
    for (std::size_t column = 0; column < columns.size(); ++column) {
        std::size_t width = diagnostics::DisplayWidth(columns[column].heading);
        for (const auto &row : rows) {
            const auto &cell = row.cells.at(column);
            width = std::max(width, diagnostics::DisplayWidth(
                                        cell.formatted ? cell.text
                                                       : diagnostics::FormatCell(TableText(cell.text),
                                                                                 options.maximum_width)));
        }
        widths.push_back(width);
        total_width += width;
    }
    // Expand each column to its longest cell, then share the terminal budget.
    // All borders, headers, continuation lines, and padding use these widths.
    while (total_width > options.maximum_width) {
        std::size_t widest = 0;
        std::size_t available = 0;
        for (std::size_t column = 0; column < columns.size(); ++column) {
            const auto spare = widths[column] -
                               diagnostics::DisplayWidth(columns[column].heading);
            if (spare > available) {
                available = spare;
                widest = column;
            }
        }
        if (available == 0) {
            *error = "terminal is too narrow for this table; use --output=json";
            return false;
        }
        --widths[widest];
        --total_width;
    }
    std::string title(presentation.title);
    if (!presentation.summary.empty()) {
        title += " · ";
        title += presentation.summary;
    }
    WriteParagraph(output, title, options.maximum_width);
    WriteRule(output, widths);
    output << '|';
    for (std::size_t column = 0; column < columns.size(); ++column) {
        output << ' ';
        WriteCell(output, columns[column].heading, TableTone::kDefault,
                  widths[column], false);
        output << " |";
    }
    output << '\n';
    WriteRule(output, widths);
    bool truncated = false;
    for (const auto &row : rows) {
        std::vector<std::vector<std::string>> cell_lines;
        std::size_t height = 1;
        for (std::size_t column = 0; column < columns.size(); ++column) {
            const auto &cell = row.cells.at(column);
            auto lines = cell.formatted
                             ? std::vector<std::string>{cell.text}
                             : diagnostics::FormatLines(TableText(cell.text),
                                                        widths[column], 3, "...");
            const auto &last = lines.back();
            truncated |= last.size() >= 3 && last.compare(last.size() - 3, 3, "...") == 0;
            height = std::max(height, lines.size());
            cell_lines.push_back(std::move(lines));
        }
        for (std::size_t line = 0; line < height; ++line) {
            output << '|';
            for (std::size_t column = 0; column < columns.size(); ++column) {
                output << ' ';
                const auto &lines = cell_lines[column];
                WriteCell(output, line < lines.size() ? std::string_view(lines[line]) : std::string_view{},
                          row.cells.at(column).tone, widths[column], options.rich_output);
                output << " |";
            }
            output << '\n';
        }
    }
    if (!rows.empty()) {
        WriteRule(output, widths);
    } else {
        WriteParagraph(output, presentation.empty_message, options.maximum_width);
    }
    if (truncated) {
        WriteParagraph(output, "Truncated cells: use --details or --output=json.",
                       options.maximum_width);
    }
    if (!output) {
        *error = "failed to write Controller response";
        return false;
    }
    return true;
}

using DetailFields = std::vector<std::pair<std::string, std::string>>;

bool PrintDetails(std::string_view title, const DetailFields &fields,
                  const ClientTableOptions &options, std::ostream &output,
                  std::string *error) {
    if (options.maximum_width < 40) {
        *error = "table output needs at least 40 terminal columns; use --output=json";
        return false;
    }
    const auto label_width = std::min<std::size_t>(24, options.maximum_width / 3);
    const auto value_width = std::min<std::size_t>(76, options.maximum_width - label_width - 7);
    std::vector<TableRow> rows;
    for (const auto &[label, value] : fields) {
        const auto labels = diagnostics::FormatLines(TableText(label), label_width, 1'024);
        const auto lines = diagnostics::FormatLines(TableText(value.empty() ? "-" : value),
                                                    value_width, 1'024);
        for (std::size_t index = 0; index < std::max(lines.size(), labels.size()); ++index) {
            rows.push_back({{{index < labels.size() ? labels[index] : "",
                              TableTone::kDefault, true},
                             {index < lines.size() ? lines[index] : "",
                              TableTone::kDefault, true}}});
        }
    }
    output << '\n';
    return PrintTable({title, "", ""}, {{"FIELD"}, {"VALUE"}},
                      rows, options, output, error);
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
        const auto simulated = resource.labels().find("simulated");
        const std::string suffix = simulated != resource.labels().end() && simulated->second == "true" ? " (sim)" : "";
        ++counts[ComputeKindLabel(resource.kind(), resource.custom_kind()) + suffix];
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

std::string DeviceAvailability(const api::NodeRecord &record) {
    if (record.node().execution_model_version() == 0) {
        return DeviceInventory(record.node());
    }
    std::map<std::string, std::pair<std::size_t, std::size_t>> counts;
    for (const auto &device : record.node().compute_resources()) {
        auto &count = counts[ComputeKindLabel(device.kind(), device.custom_kind())];
        ++count.second;
        const bool ready = record.health() == api::NODE_HEALTH_HEALTHY && record.node().accepts_tasks() &&
                           std::any_of(record.compute_resources().begin(), record.compute_resources().end(),
                                       [&device](const auto &status) {
                                           return status.resource_id() == device.resource_id() && status.accepts_tasks();
                                       });
        count.first += ready ? 1 : 0;
    }
    std::ostringstream output;
    for (const auto &[kind, count] : counts) {
        output << (output.tellp() > 0 ? ", " : "") << kind << ' ' << count.first << '/' << count.second << " ready";
    }
    return output.str();
}

std::string AcceleratorControl(const api::NodeDescriptor &node) {
    for (const auto &resource : node.compute_resources()) {
        if (resource.kind() == api::COMPUTE_KIND_CPU && !node.compute_sessions_only()) {
            continue;
        }
        const auto backend = resource.labels().find("drex.control.backend");
        if (backend == resource.labels().end()) {
            continue;
        }
        const auto policy = resource.labels().find("drex.control.policy");
        const auto granularity =
            resource.labels().find("drex.control.granularity");
        const auto sharing = resource.labels().find("drex.control.share");
        const bool weighted_session = node.compute_sessions_only() && backend->second == "drex-native" &&
                                      policy != resource.labels().end() && policy->second == "weighted-service";
        std::string summary = weighted_session ? "weighted service" : backend->second;
        if (weighted_session) {
            const auto timer = resource.labels().find("drex.control.timer");
            if (timer != resource.labels().end()) {
                summary.append(" / ");
                summary.append(timer->second);
            }
        } else if (policy != resource.labels().end()) {
            summary.append(" / ");
            summary.append(policy->second);
        }
        if (!weighted_session && sharing != resource.labels().end()) {
            summary.append(" / ");
            summary.append(sharing->second);
        }
        if (!weighted_session && granularity != resource.labels().end()) {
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
    if (resources.cpu_core_count() != 0 || resources.memory_bytes() != 0) {
        output << resources.cpu_core_count() << " cores / "
               << HumanBytes(resources.memory_bytes());
    }
    for (const auto &resource : resources.compute_resources()) {
        output << (output.tellp() > 0 ? " / " : "")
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
    if (placement.cpu_core_ids_size() != 0 || placement.memory_bytes() != 0) {
        output << placement.cpu_core_ids_size() << " cores / "
               << HumanBytes(placement.memory_bytes());
    }
    std::map<std::string, std::size_t> compute_counts;
    for (const auto &resource : placement.compute_resources()) {
        ++compute_counts[ComputeKindLabel(resource.kind(),
                                          resource.custom_kind())];
    }
    for (const auto &[kind, count] : compute_counts) {
        output << (output.tellp() > 0 ? " / " : "") << kind << " x" << count;
    }
    if (placement.has_network()) {
        output << " / network";
    }
    return output.str();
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

std::string SessionLabel(const api::TaskRecord &task) {
    const auto &slot = task.spec().resources().compute_resources(0);
    std::string label = ComputeKindLabel(slot.kind(), slot.custom_kind());
    if (slot.profile() == compute::kReferenceProfile) {
        label += " (sim)";
    }
    auto weight = slot.utilization_percent();
    if (task.has_allocation() && task.allocation().compute_resources_size() == 1) {
        weight = task.allocation().compute_resources(0).utilization_percent();
    } else if (task.has_placement() && task.placement().compute_resources_size() == 1) {
        weight = task.placement().compute_resources(0).utilization_percent();
    }
    return label + " / weight " + std::to_string(weight);
}

struct SessionCapacity {
    std::string slots;
    std::string weight;
};

SessionCapacity DescribeSessionCapacity(const api::NodeRecord &record, bool ready) {
    const auto &device = record.node().compute_resources(0);
    const auto &capacity = device.capacity();
    const auto total = "/" + std::to_string(capacity.compute_units()) + " slots";
    for (const auto &reservation : record.compute_reservations()) {
        if (!reservation.has_reserved() || reservation.resource_id() != device.resource_id()) {
            continue;
        }
        const auto &used = reservation.reserved();
        const bool available = ready && used.compute_units() < capacity.compute_units() &&
                               used.memory_bytes() < capacity.memory_bytes() &&
                               used.utilization_percent() < capacity.utilization_percent();
        const auto free = available ? capacity.utilization_percent() - used.utilization_percent() : 0;
        std::ostringstream line;
        line << "reserved " << used.utilization_percent() << '/' << capacity.utilization_percent()
             << " / available weight " << free;
        return {std::to_string(used.compute_units()) + total, line.str()};
    }
    return {"?" + total, "reservation unknown"};
}

std::string TaskComputeShares(const api::TaskRecord &task) {
    if (IsComputeSession(task)) {
        return SessionLabel(task);
    }
    std::uint32_t cpu_utilization = task.spec().resources().cpu_utilization_percent();
    std::string accelerator_shares;
    if (task.has_allocation()) {
        cpu_utilization = task.allocation().cpu_utilization_percent();
        accelerator_shares = ComputeShareSummary(task.allocation().compute_resources());
    } else if (task.has_placement()) {
        cpu_utilization = task.placement().cpu_utilization_percent();
        accelerator_shares = ComputeShareSummary(task.placement().compute_resources());
    } else {
        accelerator_shares = ComputeShareSummary(task.spec().resources().compute_resources());
    }
    if (cpu_utilization == 0) {
        return accelerator_shares;
    }
    return "CPU=" + std::to_string(cpu_utilization) + "%" +
           (accelerator_shares.empty() ? "" : ", " + accelerator_shares);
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
                  "TASK_COMPUTE_SHARE_UPDATE_STATE_")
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

std::string NodeStatus(const api::NodeRecord &record) {
    if (record.compute_retired()) {
        return "offline";
    }
    if (record.health() == api::NODE_HEALTH_STALE) {
        return "stale";
    }
    if (record.health() != api::NODE_HEALTH_HEALTHY) {
        return "unknown";
    }
    if (!record.workload_health_error().empty()) {
        return "unhealthy";
    }
    return record.node().accepts_tasks() ? "ready" : "draining";
}

std::string NodeReason(const api::NodeRecord &record) {
    if (record.compute_retired()) {
        return "compute Agent stopped";
    }
    if (record.health() == api::NODE_HEALTH_STALE) {
        return "heartbeat timed out";
    }
    if (!record.workload_health_error().empty()) {
        return record.workload_health_error();
    }
    if (record.health() != api::NODE_HEALTH_HEALTHY) {
        return "heartbeat health is unknown";
    }
    if (record.compute_drain_requested()) {
        return "admission paused by operator";
    }
    return record.node().accepts_tasks() ? "" : "not accepting new tasks";
}

bool PrintNodeDetails(const api::NodeRecord &record, const ClientTableOptions &options,
                      std::ostream &output, std::string *error) {
    std::vector<std::pair<std::string, std::string>> fields =
        {{"node", record.node().node_id()},
         {"status", NodeStatus(record)},
         {"health", LowerEnumName(api::NodeHealth_Name(record.health()),
                                  "NODE_HEALTH_")},
         {"admission", record.node().accepts_tasks() ? "accepting" : "draining"},
         {"endpoint", Endpoint(record.node().endpoint())},
         {"devices", DeviceInventory(record.node())},
         {"last heartbeat", UnixMillis(record.last_heartbeat_unix_ms())},
         {record.node().compute_sessions_only() ? "scheduler" : "accelerator", AcceleratorControl(record.node())},
         {"diagnostic", record.workload_health_error().empty()
                            ? NodeReason(record)
                            : record.workload_health_error()}};
    if (record.node().compute_sessions_only() && record.node().compute_resources_size() == 1) {
        // Session slots are not host cores, even for a CPU compute Agent.
        const auto &device = record.node().compute_resources(0);
        auto sessions = DescribeSessionCapacity(record, NodeStatus(record) == "ready");
        fields.emplace_back("model", device.model());
        fields.emplace_back("tier", LowerEnumName(api::ComputeTier_Name(device.tier()), "COMPUTE_TIER_"));
        fields.emplace_back("sessions", std::move(sessions.slots));
        fields.emplace_back("weight", std::move(sessions.weight));
    } else {
        fields.emplace_back("CPU allocatable", std::to_string(record.node().cpu_core_count()) +
                                                   " cores / " + HumanBytes(record.node().memory_bytes()));
    }
    for (const auto &device : record.compute_resources()) {
        fields.emplace_back(device.resource_id(),
                            std::string(device.accepts_tasks() ? "ready" : "unavailable") +
                                (device.health_error().empty() ? "" : ": " + device.health_error()));
    }
    return PrintDetails("Node details", fields, options, output, error);
}

std::string TaskReason(const api::TaskRecord &task) {
    if (task.has_compute_share_update()) {
        const auto &update = task.compute_share_update();
        if (update.state() != api::TASK_COMPUTE_SHARE_UPDATE_STATE_APPLIED) {
            if (task.state() == api::TASK_STATE_RUNNING ||
                task.state() == api::TASK_STATE_ALLOCATED) {
                return "share update " + TaskComputeShareUpdate(task);
            }
        }
    }
    if (task.state() == api::TASK_STATE_SUCCEEDED ||
        task.state() == api::TASK_STATE_RUNNING) {
        return {};
    }
    return task.status_message();
}

template <typename Placement>
void AddPlacementDetails(const Placement &placement, DetailFields *fields) {
    fields->emplace_back("allocation", placement.allocation_id());
    fields->emplace_back("assigned resources", PlacedTaskResources(placement));
    std::ostringstream cores;
    for (const auto id : placement.cpu_core_ids()) {
        if (cores.tellp() > 0) {
            cores << ", ";
        }
        cores << id;
    }
    fields->emplace_back("CPU core IDs", cores.str());
    for (const auto &resource : placement.compute_resources()) {
        fields->emplace_back("compute resource", resource.resource_id());
        fields->emplace_back("resource capacity",
                             ComputeKindLabel(resource.kind(), resource.custom_kind()) +
                                 " / memory=" + std::to_string(resource.memory_bytes()) +
                                 " B / units=" + std::to_string(resource.compute_units()) +
                                 " / share=" + std::to_string(resource.utilization_percent()) +
                                 "/100");
    }
    if (placement.has_network()) {
        fields->emplace_back("network", placement.network().channel_id() + " / " +
                                            std::to_string(placement.network().bandwidth_mbps()) +
                                            " Mbps");
    }
}

bool PrintSessionDetails(const api::TaskRecord &task, const ClientTableOptions &options,
                         std::ostream &output, std::string *error) {
    DetailFields fields{
        {"task", task.spec().task_id()},
        {"state", LowerEnumName(api::TaskState_Name(task.state()), "TASK_STATE_")},
        {"node", TaskNode(task)},
        {"session", SessionLabel(task)}};
    std::string admission = "priority " + std::to_string(task.spec().compute_priority());
    if (task.spec().compute_idle_only()) {
        admission += " / idle only";
    }
    if (task.spec().compute_queue_seconds() != 0) {
        admission += " / queue limit " + std::to_string(task.spec().compute_queue_seconds()) + "s";
    }
    fields.emplace_back("admission", std::move(admission));
    if (task.has_compute_progress()) {
        fields.emplace_back("progress", ComputeProgressSummary(task.compute_progress()));
    }
    fields.emplace_back("lease remaining", LeaseRemaining(task));
    fields.emplace_back("share update", TaskComputeShareUpdate(task));
    fields.emplace_back("status", task.status_message());
    return PrintDetails("Session details", fields, options, output, error);
}

bool PrintTaskDetails(const api::TaskRecord &task, const ClientTableOptions &options,
                      std::ostream &output, std::string *error) {
    if (IsComputeSession(task)) {
        return PrintSessionDetails(task, options, output, error);
    }
    DetailFields fields{
        {"task", task.spec().task_id()},
        {"state", LowerEnumName(api::TaskState_Name(task.state()), "TASK_STATE_")},
        {"node", TaskNode(task)},
        {"requested resources", TaskResources(task.spec().resources())},
        {"requested shares", ComputeShareSummary(task.spec().resources().compute_resources())},
        {"placement", task.has_allocation()  ? "active allocation"
                      : task.has_placement() ? "last allocation (released)"
                                             : "not allocated"}};
    if (task.has_allocation()) {
        AddPlacementDetails(task.allocation(), &fields);
    } else if (task.has_placement()) {
        AddPlacementDetails(task.placement(), &fields);
    }
    fields.emplace_back("compute share", TaskComputeShares(task));
    fields.emplace_back("lease remaining", LeaseRemaining(task));
    if (task.has_allocation() && task.allocation().has_lease()) {
        fields.emplace_back("lease expires", UnixMillis(task.allocation().lease().expires_at_unix_ms()));
    }
    fields.emplace_back("share update", TaskComputeShareUpdate(task));
    fields.emplace_back("status", task.status_message());
    return PrintDetails("Task details", fields, options, output, error);
}

} // namespace

std::string TaskProgress(const api::TaskRecord &task) {
    std::ostringstream line;
    line << task.spec().task_id() << "  "
         << LowerEnumName(api::TaskState_Name(task.state()), "TASK_STATE_");
    if (task.has_allocation()) {
        line << "  " << TaskNode(task);
    }
    const std::string shares = TaskComputeShares(task);
    if (!shares.empty()) {
        line << "  " << shares;
    }
    if (task.has_compute_share_update()) {
        const auto &update = task.compute_share_update();
        line << "  " << LowerEnumName(api::TaskComputeShareUpdateState_Name(update.state()),
                                      "TASK_COMPUTE_SHARE_UPDATE_STATE_")
             << ' ' << update.previous_utilization_percent() << "→" << update.target_utilization_percent()
             << "  r" << update.revision();
    }
    if (task.has_compute_progress()) {
        line << "  " << ComputeProgressSummary(task.compute_progress());
    }
    return diagnostics::FormatValue(line.str(), 1024);
}

bool IsComputeSession(const api::TaskRecord &task) {
    return task.spec().resources().compute_resources_size() == 1 &&
           (task.has_compute_progress() || !task.spec().process().compute_session_digest().empty());
}

bool PrintNodesTable(const api::ListNodesResponse &response,
                     const ClientTableOptions &options, std::ostream &output,
                     std::string *error) {
    std::vector<TableColumn> columns = {
        {"NODE"}, {"STATUS"}, {"DEVICES"}};
    const bool reasons = std::any_of(
        response.nodes().begin(), response.nodes().end(),
        [](const auto &node) { return !NodeReason(node).empty(); });
    if (reasons) {
        columns.push_back({"REASON"});
    }
    std::vector<TableRow> rows;
    std::size_t ready = 0;
    for (const auto &node : response.nodes()) {
        const auto status = NodeStatus(node);
        ready += status == "ready" ? 1 : 0;
        TableRow row{{Cell(node.node().node_id()),
                      Cell(status, status == "ready" ? TableTone::kSuccess
                                                     : TableTone::kWarning),
                      Cell(DeviceAvailability(node))}};
        if (reasons) {
            row.cells.push_back(Cell(NodeReason(node)));
        }
        rows.push_back(std::move(row));
    }
    const auto summary = std::to_string(ready) + " ready / " +
                         std::to_string(response.nodes_size()) + " shown" +
                         (response.next_page_token().empty() ? "" : " (more available)");
    if (!PrintTable({"Nodes", summary, "No nodes are registered in this resource pool."},
                    columns, rows, options, output, error)) {
        return false;
    }
    if (options.details) {
        for (const auto &node : response.nodes()) {
            if (!PrintNodeDetails(node, options, output, error)) {
                return false;
            }
        }
    }
    return true;
}

bool PrintTasksTable(const std::vector<const api::TaskRecord *> &tasks,
                     const ClientTableOptions &options, std::ostream &output,
                     std::string *error, std::string_view next_page_token) {
    std::vector<TableColumn> columns = {
        {"TASK"}, {"STATE"}, {"NODE"}, {"SHARE"}};
    const bool reasons = std::any_of(tasks.begin(), tasks.end(),
                                     [](const auto *task) { return !TaskReason(*task).empty(); });
    if (reasons) {
        columns.push_back({"REASON"});
    }
    std::vector<TableRow> rows;
    std::size_t running = 0;
    std::size_t pending = 0;
    std::size_t failed = 0;
    for (const auto *task : tasks) {
        const auto shares = TaskComputeShares(*task);
        TableRow row{{Cell(task->spec().task_id()),
                      Cell(LowerEnumName(api::TaskState_Name(task->state()), "TASK_STATE_"),
                           TaskStateTone(task->state())),
                      Cell(TaskNode(*task)),
                      Cell(shares.empty() ? "-" : shares)}};
        if (reasons) {
            row.cells.push_back(Cell(TaskReason(*task)));
        }
        rows.push_back(std::move(row));
        running += task->state() == api::TASK_STATE_RUNNING ? 1 : 0;
        pending += task->state() == api::TASK_STATE_PENDING ? 1 : 0;
        failed += task->state() == api::TASK_STATE_FAILED ? 1 : 0;
    }
    std::string summary = std::to_string(running) + " running";
    if (pending != 0) {
        summary += " / " + std::to_string(pending) + " pending";
    }
    if (failed != 0) {
        summary += " / " + std::to_string(failed) + " failed";
    }
    summary += " / " + std::to_string(tasks.size()) + " shown";
    if (!next_page_token.empty()) {
        summary += " (more available)";
    }
    if (!PrintTable({"Tasks", summary, "No tasks are currently retained by the Controller."},
                    columns, rows, options, output, error)) {
        return false;
    }
    if (options.details) {
        for (const auto *task : tasks) {
            if (!PrintTaskDetails(*task, options, output, error)) {
                return false;
            }
        }
    }
    return true;
}

bool PrintMessage(const google::protobuf::Message &message,
                  std::ostream &output, std::string *error, bool pretty) {
    google::protobuf::util::JsonPrintOptions options;
    options.add_whitespace = pretty;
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
                     const ClientTableOptions &options, std::ostream &output,
                     std::string *error) {
    if (format == ClientOutputFormat::kJson) {
        return PrintMessage(task, output, error);
    }
    return PrintTasksTable({&task}, options, output, error);
}

} // namespace drex::client
