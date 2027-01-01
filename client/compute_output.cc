#include "client/compute_output.h"

#include "client/output_style.h"
#include "common/diagnostic_text.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <sys/ioctl.h>
#include <unistd.h>

namespace drex::client {
namespace {
namespace api = ::drex::control::v1;

struct TableColumn {
    std::string heading;
    std::size_t maximum_width{0};
    std::size_t minimum_width{0};
    // On a narrow live terminal, drop higher numbered columns first.
    std::size_t collapse_order{0};
};

struct TablePresentation {
    std::string_view title;
    std::string_view summary;
    std::string_view empty_message;
    std::size_t column_gap{3};
    bool live{false};
};

constexpr std::string_view kPanelIndent = "  ";

struct TableRow {
    std::vector<TableCell> cells;
    std::vector<TableCell> details;
};

std::string Repeat(std::string_view value, std::size_t count) {
    std::string repeated;
    repeated.reserve(value.size() * count);
    for (std::size_t index = 0; index < count; ++index) {
        repeated.append(value);
    }
    return repeated;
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

// A redraw may only move the cursor over lines that are still visible.
// Use a condensed, single-line-per-record view if the decorated table
// would wrap or scroll. Static and machine-readable output are unchanged.
bool PrintCompactIfNeeded(const TablePresentation &presentation, const std::vector<TableColumn> &columns,
                          const std::vector<TableRow> &rows, std::vector<std::size_t> widths,
                          std::size_t table_width, std::ostream &output) {
    winsize size{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) != 0 || size.ws_col == 0 || size.ws_row == 0) {
        return false;
    }
    const std::size_t width = size.ws_col;
    const std::size_t height = size.ws_row - 1U; // trailing newline
    auto lines = 6U + std::max<std::size_t>(1, rows.size());
    for (const auto &row : rows) {
        lines += 3 * row.details.size();
    }
    if (lines <= height && table_width + kPanelIndent.size() <= width) {
        return false;
    }
    if (height < 3 || rows.empty()) {
        const auto message = rows.empty() ? presentation.empty_message : "Enlarge terminal";
        output << diagnostics::FormatCell(message, width) << '\n';
        return true;
    }
    // One space between columns. Preserve the first (task or device)
    // column in full whenever the terminal itself is wide enough.
    std::size_t required = widths.size() - 1;
    for (const auto value : widths) {
        required += value;
    }
    while (required > width) {
        std::size_t drop = 0;
        for (std::size_t i = 1; i < columns.size(); ++i) {
            if (widths[i] && (!drop || columns[i].collapse_order > columns[drop].collapse_order)) {
                drop = i;
            }
        }
        if (!drop) {
            widths.front() = width;
            break;
        }
        required -= widths[drop] + 1;
        widths[drop] = 0;
    }
    const auto write = [&](const TableRow *row) {
        for (std::size_t i = 0; i < columns.size(); ++i) {
            if (!widths[i]) {
                continue;
            }
            if (i) {
                output << ' ';
            }
            const auto &value = row ? row->cells.at(i).text : columns[i].heading;
            WriteCell(output, diagnostics::FormatCell(value, widths[i]),
                      row ? row->cells.at(i).tone : TableTone::kAccent, widths[i], true);
        }
        output << '\n';
    };
    write(nullptr);
    const auto shown = rows.size() < height ? rows.size() : height - 2;
    for (std::size_t i = 0; i < shown; ++i) {
        write(&rows[i]);
    }
    if (shown < rows.size()) {
        const auto notice = "+ " + std::to_string(rows.size() - shown) + " more on this page; enlarge terminal";
        output << diagnostics::FormatCell(notice, width) << '\n';
    }
    return true;
}

bool PrintTable(const TablePresentation &presentation,
                const std::vector<TableColumn> &columns,
                const std::vector<TableRow> &rows, bool rich_output,
                std::ostream &output, std::string *error) {
    std::vector<std::size_t> widths;
    widths.reserve(columns.size());
    for (std::size_t column = 0; column < columns.size(); ++column) {
        std::size_t width = std::max(columns[column].minimum_width,
                                     diagnostics::DisplayWidth(columns[column].heading));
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

    const std::string gap(presentation.column_gap, ' ');
    std::size_t table_width = 0;
    for (const std::size_t width : widths) {
        if (table_width != 0) {
            table_width += gap.size();
        }
        table_width += width;
    }
    const std::string label = "DReX // " + std::string(presentation.title);
    table_width = std::max(
        {table_width, diagnostics::DisplayWidth(label),
         diagnostics::DisplayWidth(presentation.summary),
         diagnostics::DisplayWidth(presentation.empty_message)});
    if (rich_output && presentation.live &&
        PrintCompactIfNeeded(presentation, columns, rows, widths, table_width, output)) {
        if (!output) {
            *error = "failed to write Controller response";
        }
        return static_cast<bool>(output);
    }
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
            output << gap;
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
                output << gap;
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

std::string SessionBatches(std::uint64_t value) {
    if (value < 100'000) {
        return std::to_string(value);
    }
    for (const char suffix : std::string_view("kMGTPE")) {
        value /= 1000;
        if (value < 10'000) {
            return std::to_string(value) + suffix;
        }
    }
    return "-";
}

std::string OneDecimal(double value) {
    std::ostringstream text;
    text << std::fixed << std::setprecision(1) << value;
    return text.str();
}

std::string MacRate(double per_second) {
    if (per_second < 1000.0) {
        return OneDecimal(per_second);
    }
    for (const char suffix : std::string_view("kMGTPE")) {
        per_second /= 1000.0;
        if (per_second < 1000.0) {
            return OneDecimal(per_second) + suffix;
        }
    }
    return "-";
}

template <typename Sample>
double SampleIntervalMs(const Sample &previous, const Sample &current) {
    if (!previous.has_controller_started_unix_ms() || !current.has_controller_started_unix_ms() ||
        current.controller_started_unix_ms() != previous.controller_started_unix_ms() ||
        !previous.has_sample_elapsed_ms() || !current.has_sample_elapsed_ms() ||
        current.sample_elapsed_ms() <= previous.sample_elapsed_ms()) {
        return 0;
    }
    return static_cast<double>(current.sample_elapsed_ms() - previous.sample_elapsed_ms());
}

struct DisplayRates {
    std::string batches{"-"};
    std::string macs{"-"};
    std::string service{"-"};
    std::string contended{"-"};
};

DisplayRates SessionActivity(const api::TaskRecord &task, const api::ListTasksResponse &previous, double elapsed_ms) {
    const auto &allocation = task.allocation();
    if (elapsed_ms <= 0 || allocation.allocation_id().empty() || task.state() != api::TASK_STATE_RUNNING) {
        return {};
    }
    for (const auto &prior : previous.tasks()) {
        if (prior.spec().task_id() != task.spec().task_id() || prior.state() != api::TASK_STATE_RUNNING ||
            prior.allocation().allocation_id() != allocation.allocation_id() ||
            prior.allocation().lease().generation() != allocation.lease().generation()) {
            continue;
        }
        const auto &a = prior.compute_progress();
        const auto &b = task.compute_progress();
        if (b.completed_batches() < a.completed_batches()) {
            return {};
        }
        const auto batches = b.completed_batches() - a.completed_batches();
        DisplayRates rates;
        rates.batches = OneDecimal(static_cast<double>(batches) * 1000.0 / elapsed_ms);
        if (b.has_macs() && (a.has_macs() || a.completed_batches() == 0) && b.macs() >= a.macs()) {
            rates.macs = MacRate(static_cast<double>(b.macs() - a.macs()) * 1000.0 / elapsed_ms);
        }
        // A contention total is present only for completely timed histories.
        if (!b.has_contended_ns() || b.timer().empty() || (a.completed_batches() != 0 &&
            (!a.has_contended_ns() || a.timer() != b.timer())) || b.compute_ns() < a.compute_ns() ||
            b.contended_ns() < a.contended_ns()) {
            return rates;
        }
        const auto ns = b.compute_ns() - a.compute_ns();
        const auto contended = b.contended_ns() - a.contended_ns();
        if (contended > ns) {
            return rates;
        }
        const auto rate = [elapsed_ms](std::uint64_t time) {
            return OneDecimal(static_cast<double>(time) / (1'000.0 * elapsed_ms));
        };
        rates.service = rate(ns);
        rates.contended = rate(contended);
        return rates;
    }
    return {};
}

DisplayRates MeasureGroup(const api::ComputePoolGroup &before, const api::ComputePoolGroup &after, double elapsed_ms) {
    DisplayRates rates;
    if (!before.has_completed_batches_total() || !after.has_completed_batches_total() ||
        before.completed_batches_total() > after.completed_batches_total()) {
        return rates;
    }
    const auto count = after.completed_batches_total() - before.completed_batches_total();
    rates.batches = OneDecimal(static_cast<double>(count) * 1000.0 / elapsed_ms);
    // Require complete coverage of this interval, not of the entire history.
    // Mixed older Agents may report compute time but no contention sample.
    const auto &a = before.service();
    const auto &b = after.service();
    if (!before.has_service() || !after.has_service() || b.timed_batches() < a.timed_batches() ||
        b.timed_batches() - a.timed_batches() != count || b.compute_ns() < a.compute_ns()) {
        return rates;
    }
    const auto ns = b.compute_ns() - a.compute_ns();
    rates.service = OneDecimal(static_cast<double>(ns) / (1'000.0 * elapsed_ms));
    if (ns != 0 && b.contention_samples() >= a.contention_samples() &&
        b.contention_samples() - a.contention_samples() == count && b.contended_ns() >= a.contended_ns() &&
        b.contended_ns() - a.contended_ns() <= ns) {
        const auto contested = b.contended_ns() - a.contended_ns();
        rates.contended = OneDecimal(100.0 * static_cast<double>(contested) / static_cast<double>(ns)) + "%";
    }
    return rates;
}

DisplayRates SampleRates(const api::GetComputePoolResponse &previous, const api::GetComputePoolResponse &current,
                      const api::ComputePoolGroup &entry) {
    const auto elapsed = SampleIntervalMs(previous, current);
    if (elapsed <= 0) {
        return {};
    }
    for (const auto &sample : previous.groups()) {
        if (sample.kind() == entry.kind() && sample.custom_kind() == entry.custom_kind() &&
            sample.reference() == entry.reference()) {
            return MeasureGroup(sample, entry, elapsed);
        }
    }
    return {};
}

} // namespace

std::string ComputeProgressSummary(const api::ComputeProgress &progress) {
    std::ostringstream line;
    line << "batches " << progress.completed_batches() << " / input " << HumanBytes(progress.input_bytes());
    if (progress.has_macs()) {
        line << " / MACs " << progress.macs();
    }
    if (!progress.timer().empty()) {
        line << " / " << progress.timer() << ' ' << std::fixed << std::setprecision(3)
             << static_cast<double>(progress.compute_ns()) / 1'000'000.0 << " ms"
             << " / slices " << progress.slices();
        if (progress.has_contended_ns()) {
            line << " / contended " << static_cast<double>(progress.contended_ns()) / 1'000'000.0 << " ms";
        }
    }
    return line.str();
}

bool PrintSessionsTable(const api::ListTasksResponse &response, bool rich_output, std::ostream &output,
                        std::string *error, const api::ListTasksResponse &previous, bool follow) {
    const auto elapsed = SampleIntervalMs(previous, response);
    // Leave room for the full generated task ID in an 80-column terminal.
    std::vector<TableColumn> columns = {
        {"TASK", 32}, {"STATE", 9, 0, 6}, {"TARGET", 24}, {"NODE", 14, 0, 8},
        {"WT", 3, 0, 1}, {"P", 1, 0, 7}, {"BATCH", 5, 0, 9},
    };
    if (follow) {
        columns.push_back({"B/S", 7, 5, 2});
        columns.push_back({"MAC/S", 7, 5, 5});
        columns.push_back({"MS/S", 7, 5, 4});
        columns.push_back({"C-MS/S", 7, 6, 3});
    }
    std::vector<TableRow> rows;
    std::size_t pending = 0;
    for (const auto &task : response.tasks()) {
        const auto &spec = task.spec();
        const auto &slot = spec.resources().compute_resources(0);
        const bool reference = IsReferenceRequest(slot);
        const auto target = TargetLabel(slot.kind(), slot.custom_kind(), reference);
        const auto weight = task.allocation().compute_resources_size() == 1
                                ? task.allocation().compute_resources(0).utilization_percent()
                                : slot.utilization_percent();
        pending += task.state() == api::TASK_STATE_PENDING ? 1 : 0;
        TableRow row;
        row.cells = {
            Cell(spec.task_id(), TableTone::kAccent),
            Cell(LowerEnumName(api::TaskState_Name(task.state()), "TASK_STATE_"), TaskStateTone(task.state())),
            Cell(target, reference ? TableTone::kWarning : TableTone::kDefault), Cell(TaskNode(task)),
            Cell(std::to_string(weight)), Cell(std::to_string(spec.compute_priority())),
            Cell(SessionBatches(task.compute_progress().completed_batches())),
        };
        if (follow) {
            const auto activity = SessionActivity(task, previous, elapsed);
            row.cells.push_back(Cell(activity.batches, TableTone::kAccent));
            row.cells.push_back(Cell(activity.macs));
            row.cells.push_back(Cell(activity.service));
            row.cells.push_back(Cell(activity.contended, TableTone::kAccent));
        }
        rows.push_back(std::move(row));
    }
    const auto summary = std::to_string(rows.size()) + " shown  |  " + std::to_string(pending) + " pending" +
                         (response.next_page_token().empty() ? "" : "  |  more available; see JSON");
    return PrintTable({"COMPUTE SESSIONS", summary, "No active compute sessions.", 1U, follow},
                      columns, rows, rich_output, output, error);
}

bool PrintCapacityTable(const api::GetComputePoolResponse &response,
                        bool rich_output, std::ostream &output, std::string *error,
                        const api::GetComputePoolResponse *previous) {
    std::vector<TableColumn> columns = {
        {"TARGET", 24}, {"READY", 13, 0, 6}, {"L/M/H", 17, 0, 7}, {"SLOTS", 13, 0, 2},
        {"MAX FREE", 8, 0, 1}, {"WAITING", 10, 0, 3},
    };
    if (previous != nullptr) {
        columns.push_back({"BATCH/S", 11, 0, 4});
        columns.push_back({"MS/S", 10, 6, 5});
        columns.push_back({"CONTEND", 7, 0, 8});
    }
    std::vector<TableRow> rows;
    std::uint64_t reserved = 0;
    std::uint64_t pending = 0;
    for (const auto &entry : response.groups()) {
        const auto ready = entry.ready_low() + entry.ready_medium() + entry.ready_high();
        const auto tiers = std::to_string(entry.ready_low()) + "/" + std::to_string(entry.ready_medium()) +
                           "/" + std::to_string(entry.ready_high());
        const auto free = entry.max_available_weight();
        const auto waiting = entry.pending_sessions();
        TableRow row;
        row.cells = {
            Cell(TargetLabel(entry.kind(), entry.custom_kind(), entry.reference()),
                 entry.reference() ? TableTone::kWarning : TableTone::kAccent),
            Cell(std::to_string(ready) + "/" + std::to_string(entry.registered_devices())),
            Cell(tiers),
            Cell(std::to_string(entry.reserved_slots()) + "/" + std::to_string(entry.slots())),
            Cell(std::to_string(free), free ? TableTone::kSuccess : TableTone::kDim),
            Cell(std::to_string(waiting), waiting ? TableTone::kWarning : TableTone::kDim),
        };
        if (previous != nullptr) {
            const auto rates = SampleRates(*previous, response, entry);
            row.cells.push_back(Cell(rates.batches, TableTone::kAccent));
            row.cells.push_back(Cell(rates.service, TableTone::kAccent));
            row.cells.push_back(Cell(rates.contended));
        }
        if (waiting) {
            auto detail = "queued weight " + std::to_string(entry.pending_weight());
            if (entry.highest_pending_priority()) {
                detail += "  |  priority up to " + std::to_string(entry.highest_pending_priority());
            }
            if (entry.highest_requested_tier() != api::COMPUTE_TIER_UNSPECIFIED) {
                detail += "  |  highest minimum tier " +
                          LowerEnumName(api::ComputeTier_Name(entry.highest_requested_tier()), "COMPUTE_TIER_");
            }
            if (ready == 0) {
                detail += "  |  no ready device";
            } else if (free == 0) {
                detail += "  |  full";
            }
            row.details.push_back(Cell(std::move(detail), TableTone::kWarning));
        }
        rows.push_back(std::move(row));
        reserved += entry.reserved_slots();
        pending += waiting;
    }
    const auto summary = std::to_string(reserved) + " reserved  |  " + std::to_string(pending) +
                         " waiting  |  max free = weight on one device";
    return PrintTable({"COMPUTE POOL", summary, "No compute Agents or pending sessions.", previous ? 2U : 3U, previous != nullptr},
                      columns, rows, rich_output, output, error);
}

bool PrintOperatorsTable(const std::vector<OperatorRow> &operators, bool rich_output, std::ostream &output,
                         std::string *error) {
    const std::vector<TableColumn> columns = {
        {"OPERATOR", 30}, {"VER", 4}, {"DEVICE", 20}, {"NODE", 20}, {"CODE", 8}, {"CHECK MS", 9}, {"STATE", 7},
    };
    std::vector<TableRow> rows;
    for (const auto &item : operators) {
        std::ostringstream time;
        time << std::fixed << std::setprecision(3) << static_cast<double>(item.sample_ns) / 1'000'000.0;
        TableRow row;
        row.cells = {
            Cell(item.name, TableTone::kAccent), Cell(item.version),
            Cell(item.target, item.target.rfind("sim-", 0) == 0 ? TableTone::kWarning : TableTone::kDefault),
            Cell(item.node), Cell(item.implementation), Cell(item.sample_ns == 0 ? "-" : time.str()),
            Cell(item.ready ? "ready" : "offline", item.ready ? TableTone::kSuccess : TableTone::kError),
        };
        rows.push_back(std::move(row));
    }
    return PrintTable({"OPERATORS", std::to_string(rows.size()) + " shown  |  check = one built-in sample",
                       "No compute Agent offers operators."},
                      columns, rows, rich_output, output, error);
}

} // namespace drex::client
