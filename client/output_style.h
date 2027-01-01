#pragma once

#include "drex/control/v1/controller.pb.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <string>
#include <string_view>
#include <utility>

namespace drex::client {

// Shared terminal vocabulary for the inventory and live compute views.
enum class TableTone : std::uint8_t {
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
    // The text already fits its column and is safe to print unchanged.
    bool formatted{false};
};

inline TableCell Cell(std::string text, TableTone tone = TableTone::kDefault) {
    return {std::move(text), tone};
}

// Pads by terminal display width; color is emitted only for rich output.
void WriteCell(std::ostream &output, std::string_view text, TableTone tone,
               std::size_t width, bool rich_output);
[[nodiscard]] std::string LowerEnumName(std::string name, std::string_view prefix);
[[nodiscard]] std::string HumanBytes(std::uint64_t bytes);
// The name a compute command accepts, such as gpu, sim-npu or custom:dsp.
[[nodiscard]] std::string TargetLabel(::drex::control::v1::ComputeKind kind, const std::string &custom_kind, bool reference);
// True if the session asked for a software reference, by profile or label.
[[nodiscard]] bool IsReferenceRequest(const ::drex::control::v1::ComputeRequirement &slot);
[[nodiscard]] std::string TaskNode(const ::drex::control::v1::TaskRecord &task);
[[nodiscard]] TableTone TaskStateTone(::drex::control::v1::TaskState state);

} // namespace drex::client
