#include "common/diagnostic_text.h"

#include "common/unicode_width_tables.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <utility>

namespace drex::diagnostics {
namespace {

struct EscapedToken {
    std::string text;
    std::size_t consumed{1};
};

struct Utf8CodePoint {
    std::uint32_t value{0};
    std::size_t bytes{0};
};

struct RenderedPrefix {
    std::size_t bytes{0};
    std::size_t columns{0};
};

bool IsContinuation(unsigned char byte) {
    return (byte & 0xC0U) == 0x80U;
}

Utf8CodePoint DecodeUtf8(std::string_view value) {
    if (value.empty()) {
        return {};
    }
    const auto first = static_cast<unsigned char>(value.front());
    if (first < 0x80U) {
        return {first, 1};
    }
    if (first >= 0xC2U && first <= 0xDFU) {
        if (value.size() < 2 ||
            !IsContinuation(static_cast<unsigned char>(value[1]))) {
            return {};
        }
        return {(static_cast<std::uint32_t>(first & 0x1FU) << 6U) |
                    (static_cast<unsigned char>(value[1]) & 0x3FU),
                2};
    }
    if (first >= 0xE0U && first <= 0xEFU) {
        if (value.size() < 3) {
            return {};
        }
        const auto second = static_cast<unsigned char>(value[1]);
        const auto third = static_cast<unsigned char>(value[2]);
        const bool valid_second =
            IsContinuation(second) && (first != 0xE0U || second >= 0xA0U) &&
            (first != 0xEDU || second <= 0x9FU);
        if (!valid_second || !IsContinuation(third)) {
            return {};
        }
        return {(static_cast<std::uint32_t>(first & 0x0FU) << 12U) |
                    (static_cast<std::uint32_t>(second & 0x3FU) << 6U) |
                    (third & 0x3FU),
                3};
    }
    if (first >= 0xF0U && first <= 0xF4U) {
        if (value.size() < 4) {
            return {};
        }
        const auto second = static_cast<unsigned char>(value[1]);
        const bool valid_second =
            IsContinuation(second) && (first != 0xF0U || second >= 0x90U) &&
            (first != 0xF4U || second <= 0x8FU);
        const auto third = static_cast<unsigned char>(value[2]);
        const auto fourth = static_cast<unsigned char>(value[3]);
        if (!valid_second || !IsContinuation(third) ||
            !IsContinuation(fourth)) {
            return {};
        }
        return {(static_cast<std::uint32_t>(first & 0x07U) << 18U) |
                    (static_cast<std::uint32_t>(second & 0x3FU) << 12U) |
                    (static_cast<std::uint32_t>(third & 0x3FU) << 6U) |
                    (fourth & 0x3FU),
                4};
    }
    return {};
}

std::string HexEscape(unsigned char byte) {
    constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6',
                                           '7', '8', '9', 'A', 'B', 'C', 'D',
                                           'E', 'F'};
    std::string escaped{"\\x00"};
    escaped[2] = kHex[byte >> 4U];
    escaped[3] = kHex[byte & 0x0FU];
    return escaped;
}

template <std::size_t Size>
bool ContainsCodePoint(
    const std::array<unicode14::CodePointRange, Size> &ranges,
    std::uint32_t code_point) {
    std::size_t first = 0;
    std::size_t last = ranges.size();
    while (first < last) {
        const std::size_t middle = first + (last - first) / 2;
        if (code_point < ranges[middle].first) {
            last = middle;
        } else if (code_point > ranges[middle].last) {
            first = middle + 1;
        } else {
            return true;
        }
    }
    return false;
}

bool IsUnicodeControl(std::uint32_t code_point) {
    return ContainsCodePoint(unicode14::kControlAndFormatRanges, code_point);
}

std::string UnicodeEscape(std::uint32_t code_point) {
    constexpr std::array<char, 16> kHex = {'0', '1', '2', '3', '4', '5', '6',
                                           '7', '8', '9', 'A', 'B', 'C', 'D',
                                           'E', 'F'};
    const bool short_escape = code_point <= 0xFFFFU;
    std::string escaped = short_escape ? "\\u0000" : "\\U00000000";
    const std::size_t digits = short_escape ? 4 : 8;
    for (std::size_t index = 0; index < digits; ++index) {
        escaped[escaped.size() - 1 - index] = kHex[code_point & 0x0FU];
        code_point >>= 4U;
    }
    return escaped;
}

EscapedToken EscapeNext(std::string_view value) {
    const auto first = static_cast<unsigned char>(value.front());
    switch (first) {
    case '\n':
        return {"\\n", 1};
    case '\r':
        return {"\\r", 1};
    case '\t':
        return {"\\t", 1};
    case '\\':
        return {"\\\\", 1};
    default:
        break;
    }
    if (first >= 0x20U && first <= 0x7EU) {
        return {std::string(1, static_cast<char>(first)), 1};
    }
    if (first < 0x80U) {
        return {HexEscape(first), 1};
    }
    const Utf8CodePoint code_point = DecodeUtf8(value);
    if (code_point.bytes == 0) {
        return {HexEscape(first), 1};
    }
    if (IsUnicodeControl(code_point.value)) {
        return {UnicodeEscape(code_point.value), code_point.bytes};
    }
    return {std::string(value.substr(0, code_point.bytes)), code_point.bytes};
}

bool IsZeroWidth(std::uint32_t code_point) {
    return ContainsCodePoint(unicode14::kZeroWidthRanges, code_point);
}

bool IsWide(std::uint32_t code_point) {
    return ContainsCodePoint(unicode14::kWideRanges, code_point);
}

std::size_t CodePointWidth(std::uint32_t code_point) {
    if (IsZeroWidth(code_point)) {
        return 0;
    }
    return IsWide(code_point) ? 2 : 1;
}

bool IsEmojiModifier(std::uint32_t code_point) {
    return code_point >= 0x1F3FBU && code_point <= 0x1F3FFU;
}

bool IsRegionalIndicator(std::uint32_t code_point) {
    return code_point >= 0x1F1E6U && code_point <= 0x1F1FFU;
}

bool IsKeycapBase(std::uint32_t code_point) {
    return code_point == '#' || code_point == '*' ||
           (code_point >= '0' && code_point <= '9');
}

RenderedPrefix RenderedToken(std::string_view value) {
    if (value.empty()) {
        return {};
    }
    if (value.front() == '\\') {
        if (value.size() >= 10 && value[1] == 'U') {
            return {10, 10};
        }
        if (value.size() >= 6 && value[1] == 'u') {
            return {6, 6};
        }
        if (value.size() >= 4 && value[1] == 'x') {
            return {4, 4};
        }
        const std::size_t bytes = std::min<std::size_t>(2, value.size());
        return {bytes, bytes};
    }
    const Utf8CodePoint first = DecodeUtf8(value);
    if (first.bytes == 0) {
        return {1, 1};
    }

    RenderedPrefix token{first.bytes, CodePointWidth(first.value)};
    const auto next_code_point = [&value, &token]() {
        return DecodeUtf8(value.substr(token.bytes));
    };
    const auto consume_zero_width = [&next_code_point, &token]() {
        while (true) {
            const Utf8CodePoint next = next_code_point();
            if (next.bytes == 0 || !IsZeroWidth(next.value)) {
                return;
            }
            token.bytes += next.bytes;
        }
    };

    if (IsRegionalIndicator(first.value)) {
        const Utf8CodePoint second = next_code_point();
        if (second.bytes != 0 && IsRegionalIndicator(second.value)) {
            token.bytes += second.bytes;
            token.columns = 2;
        }
        return token;
    }

    if (IsKeycapBase(first.value)) {
        const Utf8CodePoint variation = next_code_point();
        if (variation.bytes != 0 && variation.value == 0xFE0FU) {
            token.bytes += variation.bytes;
        }
        const Utf8CodePoint keycap = next_code_point();
        if (keycap.bytes != 0 && keycap.value == 0x20E3U) {
            token.bytes += keycap.bytes;
            token.columns = 2;
            return token;
        }
    }

    consume_zero_width();
    const Utf8CodePoint modifier = next_code_point();
    if (token.columns == 2 && modifier.bytes != 0 &&
        IsEmojiModifier(modifier.value)) {
        token.bytes += modifier.bytes;
        consume_zero_width();
    }
    return token;
}

std::size_t SafeRenderedBytePrefix(std::string_view value,
                                   std::size_t maximum_bytes) {
    std::size_t prefix = 0;
    while (prefix < value.size()) {
        const RenderedPrefix token = RenderedToken(value.substr(prefix));
        if (token.bytes > maximum_bytes - prefix) {
            break;
        }
        prefix += token.bytes;
    }
    return prefix;
}

RenderedPrefix SafeRenderedColumnPrefix(std::string_view value,
                                        std::size_t maximum_columns) {
    RenderedPrefix prefix;
    while (prefix.bytes < value.size()) {
        const RenderedPrefix token = RenderedToken(value.substr(prefix.bytes));
        if (token.columns > maximum_columns - prefix.columns) {
            break;
        }
        prefix.bytes += token.bytes;
        prefix.columns += token.columns;
    }
    return prefix;
}

std::string EscapeAll(std::string_view value) {
    std::string output;
    output.reserve(value.size());
    std::size_t offset = 0;
    while (offset < value.size()) {
        EscapedToken token = EscapeNext(value.substr(offset));
        output.append(token.text);
        offset += token.consumed;
    }
    return output;
}

std::string TruncateRenderedColumns(std::string_view value,
                                    std::size_t maximum_columns,
                                    std::string_view marker) {
    if (DisplayWidth(value) <= maximum_columns) {
        return std::string(value);
    }
    const std::size_t marker_width = DisplayWidth(marker);
    if (marker_width >= maximum_columns) {
        const RenderedPrefix prefix =
            SafeRenderedColumnPrefix(marker, maximum_columns);
        return std::string(marker.substr(0, prefix.bytes));
    }
    const RenderedPrefix prefix =
        SafeRenderedColumnPrefix(value, maximum_columns - marker_width);
    std::string output(value.substr(0, prefix.bytes));
    output.append(marker);
    return output;
}

} // namespace

std::string FormatValue(std::string_view value, std::size_t maximum_bytes,
                        std::string_view truncation_marker) {
    if (maximum_bytes == 0) {
        return {};
    }

    std::string output;
    output.reserve(std::min(value.size(), maximum_bytes));
    std::vector<std::size_t> token_boundaries;
    token_boundaries.reserve(std::min(value.size(), maximum_bytes));
    std::size_t offset = 0;
    while (offset < value.size()) {
        EscapedToken token = EscapeNext(value.substr(offset));
        if (token.text.size() > maximum_bytes - output.size()) {
            const std::string marker = EscapeAll(truncation_marker);
            const std::size_t marker_bytes =
                SafeRenderedBytePrefix(marker, maximum_bytes);
            while (!token_boundaries.empty() &&
                   output.size() > maximum_bytes - marker_bytes) {
                token_boundaries.pop_back();
                output.resize(token_boundaries.empty()
                                  ? 0
                                  : token_boundaries.back());
            }
            if (output.size() > maximum_bytes - marker_bytes) {
                output.clear();
            }
            output.append(marker.substr(0, marker_bytes));
            return output;
        }
        output.append(token.text);
        token_boundaries.push_back(output.size());
        offset += token.consumed;
    }
    return output;
}

std::size_t DisplayWidth(std::string_view value) {
    std::size_t width = 0;
    std::size_t offset = 0;
    while (offset < value.size()) {
        const RenderedPrefix token = RenderedToken(value.substr(offset));
        if (token.columns > std::numeric_limits<std::size_t>::max() - width) {
            return std::numeric_limits<std::size_t>::max();
        }
        width += token.columns;
        offset += token.bytes;
    }
    return width;
}

std::string FormatCell(std::string_view value, std::size_t maximum_columns,
                       std::string_view truncation_marker) {
    if (maximum_columns == 0) {
        return {};
    }
    constexpr std::size_t kMaximumBytesPerColumn = 4;
    const std::size_t maximum_bytes =
        maximum_columns > std::numeric_limits<std::size_t>::max() /
                              kMaximumBytesPerColumn
            ? std::numeric_limits<std::size_t>::max()
            : maximum_columns * kMaximumBytesPerColumn;
    const std::string formatted =
        FormatValue(value, maximum_bytes, truncation_marker);
    const std::string marker = EscapeAll(truncation_marker);
    return TruncateRenderedColumns(formatted, maximum_columns, marker);
}

std::vector<std::string> FormatLines(std::string_view value,
                                     std::size_t maximum_line_columns,
                                     std::size_t maximum_lines,
                                     std::string_view truncation_marker) {
    if (maximum_lines == 0) {
        return {};
    }
    if (maximum_line_columns == 0) {
        return {std::string{}};
    }
    const std::size_t maximum_formatted_columns =
        maximum_lines >
                std::numeric_limits<std::size_t>::max() / maximum_line_columns
            ? std::numeric_limits<std::size_t>::max()
            : maximum_lines * maximum_line_columns;
    std::string formatted = FormatCell(value, maximum_formatted_columns,
                                       truncation_marker);
    const std::string marker = EscapeAll(truncation_marker);
    std::string_view remaining = formatted;
    std::vector<std::string> lines;
    lines.reserve(maximum_lines);
    while (lines.size() < maximum_lines) {
        if (DisplayWidth(remaining) <= maximum_line_columns) {
            lines.emplace_back(remaining);
            return lines;
        }
        if (lines.size() + 1 == maximum_lines) {
            lines.push_back(TruncateRenderedColumns(
                remaining, maximum_line_columns, marker));
            return lines;
        }

        std::size_t split =
            SafeRenderedColumnPrefix(remaining, maximum_line_columns).bytes;
        const std::size_t word_boundary = remaining.rfind(' ', split);
        if (word_boundary != std::string_view::npos && word_boundary != 0) {
            split = word_boundary;
        }
        lines.emplace_back(remaining.substr(0, split));
        remaining.remove_prefix(split);
        while (!remaining.empty() && remaining.front() == ' ') {
            remaining.remove_prefix(1);
        }
    }
    return lines;
}

} // namespace drex::diagnostics
