#include "common/runtime_log.h"

#include "common/diagnostic_text.h"

#include <absl/base/log_severity.h>
#include <absl/log/globals.h>
#include <absl/log/log_entry.h>
#include <absl/log/log_sink_registry.h>
#include <absl/time/time.h>

#include <iomanip>
#include <cstdlib>
#include <iostream>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>

#include <unistd.h>

namespace drex::logging {
namespace {

const char *SeverityName(absl::LogSeverity severity) {
    switch (severity) {
    case absl::LogSeverity::kInfo:
        return "INFO";
    case absl::LogSeverity::kWarning:
        return "WARN";
    case absl::LogSeverity::kError:
        return "ERROR";
    case absl::LogSeverity::kFatal:
        return "FATAL";
    }
    return "UNKNOWN";
}

const char *SeverityColor(absl::LogSeverity severity) {
    switch (severity) {
    case absl::LogSeverity::kInfo:
        return "\033[1;32m";
    case absl::LogSeverity::kWarning:
        return "\033[1;33m";
    case absl::LogSeverity::kError:
    case absl::LogSeverity::kFatal:
        return "\033[1;31m";
    }
    return "\033[1m";
}

const char *EventColor(absl::LogSeverity severity) {
    switch (severity) {
    case absl::LogSeverity::kInfo:
        return "\033[1;36m";
    case absl::LogSeverity::kWarning:
        return "\033[1;33m";
    case absl::LogSeverity::kError:
    case absl::LogSeverity::kFatal:
        return "\033[1;31m";
    }
    return "\033[1m";
}

bool RichTerminal(int descriptor) {
    const char *term = std::getenv("TERM");
    return isatty(descriptor) != 0 && std::getenv("NO_COLOR") == nullptr &&
           term != nullptr && std::string_view(term) != "dumb";
}

} // namespace

RuntimeLogSink::RuntimeLogSink(std::string component, std::ostream &output,
                               bool rich_output)
    : component_(std::move(component)), output_(output),
      rich_output_(rich_output) {}

void RuntimeLogSink::Send(const absl::LogEntry &entry) {
    constexpr std::size_t kMaximumMessageBytes = 2'048;
    const std::string timestamp = absl::FormatTime(
        "%H:%M:%E3S", entry.timestamp(), absl::LocalTimeZone());
    const std::string_view severity = SeverityName(entry.log_severity());
    const std::string message = diagnostics::FormatValue(
        entry.text_message(), kMaximumMessageBytes, "... [truncated]");
    const std::string_view message_view = message;
    const std::size_t separator = message_view.find(' ');
    const std::string_view event = message_view.substr(0, separator);
    const std::string_view fields =
        separator == std::string_view::npos ? std::string_view{}
                                            : message_view.substr(separator + 1);
    const std::string level = "[" + std::string(severity) + "]";
    std::lock_guard<std::mutex> lock(mutex_);
    if (rich_output_) {
        output_ << "\033[2m" << timestamp << "\033[0m "
                << SeverityColor(entry.log_severity()) << level
                << "\033[0m \033[2;36m" << component_ << "\033[0m "
                << "\033[2m›\033[0m "
                << EventColor(entry.log_severity()) << event << "\033[0m";
        if (!fields.empty()) {
            output_ << " \033[2m·\033[0m " << fields;
        }
        output_ << '\n';
        return;
    }
    output_ << timestamp << ' ' << level << ' ' << component_ << " › "
            << event;
    if (!fields.empty()) {
        output_ << " · " << fields;
    }
    output_ << '\n';
}

void RuntimeLogSink::Flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    output_.flush();
}

RuntimeLogSession::RuntimeLogSession(std::string component)
    : sink_(std::move(component), std::cerr, RichTerminal(STDERR_FILENO)),
      stderr_threshold_(absl::LogSeverityAtLeast::kInfinity) {
    absl::AddLogSink(&sink_);
}

RuntimeLogSession::~RuntimeLogSession() {
    sink_.Flush();
    absl::RemoveLogSink(&sink_);
}

} // namespace drex::logging
