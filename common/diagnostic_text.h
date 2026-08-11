#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace drex::diagnostics {

// Escapes control characters and invalid UTF-8 bytes, then bounds the rendered
// value without splitting a valid UTF-8 sequence.
std::string FormatValue(std::string_view value, std::size_t maximum_bytes,
                        std::string_view truncation_marker = "...");

// Formats one terminal cell using pinned Unicode 14.0 display properties and
// bounding it by display columns rather than UTF-8 bytes. Control and format
// characters are rendered as printable escape sequences.
std::string FormatCell(std::string_view value, std::size_t maximum_columns,
                       std::string_view truncation_marker = "...");

// Returns the terminal display width of printable, valid UTF-8 text. Escaped
// diagnostic sequences such as \x1B and \u202E count as their visible ASCII
// characters.
std::size_t DisplayWidth(std::string_view value);

// Formats untrusted diagnostic text for a bounded human-readable table field.
// Each returned line is printable, valid UTF-8, and no wider than
// maximum_line_columns when rendered in a terminal.
std::vector<std::string> FormatLines(
    std::string_view value, std::size_t maximum_line_columns,
    std::size_t maximum_lines,
    std::string_view truncation_marker = "... [use --output=json]");

} // namespace drex::diagnostics
