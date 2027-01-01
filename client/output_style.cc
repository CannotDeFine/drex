#include "client/output_style.h"

#include "common/diagnostic_text.h"
#include "compute/shape.h"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <iterator>
#include <ostream>
#include <sstream>

namespace drex::client {
namespace {
namespace api = ::drex::control::v1;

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

} // namespace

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

std::string TargetLabel(api::ComputeKind kind, const std::string &custom_kind, bool reference) {
    const auto name = kind == api::COMPUTE_KIND_CUSTOM && !custom_kind.empty()
                          ? "custom:" + custom_kind
                          : LowerEnumName(api::ComputeKind_Name(kind), "COMPUTE_KIND_");
    return (reference ? "sim-" : "") + name;
}

bool IsReferenceRequest(const api::ComputeRequirement &slot) {
    const auto simulated = slot.required_labels().find("simulated");
    return slot.profile() == compute::kReferenceProfile ||
           (simulated != slot.required_labels().end() && simulated->second == "true");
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

} // namespace drex::client
