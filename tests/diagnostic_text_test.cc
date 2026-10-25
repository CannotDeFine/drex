#include "common/diagnostic_text.h"

#include <iostream>
#include <string>
#include <vector>

namespace {

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

} // namespace

int main() {
    bool ok = true;
    // Escaped Unicode fixtures exercise byte preservation and terminal width
    // without embedding localized text or emoji in the source file.
    const std::string formatted = drex::diagnostics::FormatValue(
        "phase one\n\t\x1b[31m \u4E2D\u6587\\tail", 128);
    ok &= Expect(formatted == "phase one\\n\\t\\x1B[31m \u4E2D\u6587\\\\tail",
                 "diagnostic values should escape controls and preserve UTF-8");

    const std::string unicode_controls = drex::diagnostics::FormatValue(
        "safe\u009B31m\u0600\u2028line\u2029paragraph\u202Efield", 128);
    ok &= Expect(
        unicode_controls ==
            "safe\\u009B31m\\u0600\\u2028line\\u2029paragraph\\u202Efield",
        "Unicode control and direction characters should be escaped");

    const std::string invalid{"bad\xC3 value", 10};
    ok &= Expect(drex::diagnostics::FormatValue(invalid, 128) ==
                     "bad\\xC3 value",
                 "invalid UTF-8 bytes should be rendered explicitly");

    const std::string bounded =
        drex::diagnostics::FormatValue("ab\u4E2Dcd", 5, "...");
    ok &= Expect(bounded == "ab..." && bounded.size() == 5,
                 "bounded values should not split a UTF-8 sequence");
    ok &= Expect(drex::diagnostics::FormatValue("abcdef", 2, "…") ==
                     "ab",
                 "a multibyte truncation marker should never be split");

    ok &= Expect(drex::diagnostics::DisplayWidth("ascii") == 5 &&
                     drex::diagnostics::DisplayWidth("\u4E2D\u6587") == 4 &&
                     drex::diagnostics::DisplayWidth("e\u0301") == 1 &&
                     drex::diagnostics::DisplayWidth("\u05D0\u05B0") == 1 &&
                     drex::diagnostics::DisplayWidth("\U0001F44D\U0001F3FD") == 2 &&
                     drex::diagnostics::DisplayWidth("\U0001F1FA\U0001F1F8") == 2 &&
                     drex::diagnostics::DisplayWidth("1\uFE0F\u20E3") == 2,
                 "display width should account for wide and combining characters");
    ok &= Expect(drex::diagnostics::FormatCell("\U0001F44D\U0001F3FD", 2) == "\U0001F44D\U0001F3FD" &&
                     drex::diagnostics::FormatCell("\U0001F1FA\U0001F1F8", 2) == "\U0001F1FA\U0001F1F8",
                 "terminal cells should preserve common emoji clusters");
    const std::string cell =
        drex::diagnostics::FormatCell("\u8282\u70B9-alpha", 8);
    ok &= Expect(drex::diagnostics::DisplayWidth(cell) <= 8 &&
                     cell.find("...") != std::string::npos,
                 "terminal cells should truncate by display columns");

    const std::vector<std::string> lines = drex::diagnostics::FormatLines(
        std::string(1'000, 'x'), 40, 3);
    ok &= Expect(lines.size() == 3 &&
                     drex::diagnostics::DisplayWidth(lines.back()) <= 40 &&
                     lines.back().find("use --output=json") !=
                         std::string::npos,
                 "human diagnostics should be bounded and direct users to JSON");
    if (ok) {
        std::cout << "diagnostic_text_test: PASS\n";
        return 0;
    }
    return 1;
}
