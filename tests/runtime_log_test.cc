#include "common/runtime_log.h"

#include <absl/log/absl_log.h>
#include <absl/log/initialize.h>
#include <absl/time/time.h>

#include <algorithm>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

namespace {

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

} // namespace

int main() {
    absl::InitializeLog();
    std::ostringstream output;
    drex::logging::RuntimeLogSink sink("controller", output);
    ABSL_LOG(WARNING)
            .ToSinkOnly(&sink)
            .WithTimestamp(absl::FromUnixMillis(1'700'000'000'123))
        << "node.runtime_changed node=node-a admission=draining";

    const std::string line = output.str();
    bool ok =
        Expect(line.size() > 12 && line[2] == ':' && line[5] == ':' &&
                   line[8] == '.',
               "runtime log should use a compact local timestamp") &&
        Expect(line.find("WARN") != std::string::npos,
               "runtime log should expose a compact severity") &&
        Expect(line.find("controller") != std::string::npos,
               "runtime log should expose its component") &&
        Expect(line.find("node.runtime_changed") != std::string::npos &&
                   line.find("node=node-a") != std::string::npos &&
                   line.find("admission=draining") != std::string::npos,
               "runtime log should preserve structured event fields") &&
        Expect(line.find("›") != std::string::npos &&
                   line.find("·") != std::string::npos &&
                   line.find("│") == std::string::npos &&
                   line.find("  ") == std::string::npos &&
                   line.find("\033[") == std::string::npos &&
                   line.find("2023-") == std::string::npos,
               "plain runtime logs should use compact uncolored sections") &&
        Expect(line.find("runtime_log_test.cc") == std::string::npos,
               "runtime log should omit source-file noise");

    std::ostringstream rich_output;
    drex::logging::RuntimeLogSink rich_sink("agent", rich_output, true);
    ABSL_LOG(INFO).ToSinkOnly(&rich_sink) << "server.started endpoint=:8071";
    ABSL_LOG(WARNING).ToSinkOnly(&rich_sink)
        << "controller.retry error=unavailable";
    ABSL_LOG(ERROR).ToSinkOnly(&rich_sink)
        << "task_result.persist_failed error=read-only";
    ok &= Expect(rich_output.str().find("\033[1;32m[INFO]\033[0m") !=
                         std::string::npos &&
                     rich_output.str().find("\033[2;36magent\033[0m") !=
                         std::string::npos &&
                     rich_output.str().find(
                         "\033[1;36mserver.started\033[0m") !=
                         std::string::npos &&
                     rich_output.str().find(
                         "\033[1;33mcontroller.retry\033[0m") !=
                         std::string::npos &&
                     rich_output.str().find(
                         "\033[1;31mtask_result.persist_failed\033[0m") !=
                         std::string::npos,
                 "interactive logs should color events by severity");

    std::ostringstream event_only_output;
    drex::logging::RuntimeLogSink event_only_sink("controller",
                                                  event_only_output);
    ABSL_LOG(INFO).ToSinkOnly(&event_only_sink) << "server.stopped";
    const std::string event_only_line = event_only_output.str();
    constexpr std::string_view event_only_suffix = "server.stopped\n";
    ok &= Expect(event_only_line.size() >= event_only_suffix.size() &&
                     event_only_line.compare(
                         event_only_line.size() - event_only_suffix.size(),
                         event_only_suffix.size(), event_only_suffix) == 0,
                 "event-only runtime logs should not contain trailing spaces");

    std::ostringstream unsafe_output;
    drex::logging::RuntimeLogSink unsafe_sink("agent", unsafe_output);
    // Preserve multibyte data while escaping injected terminal controls.
    ABSL_LOG(ERROR).ToSinkOnly(&unsafe_sink)
        << "task.finished status=\u9636\u6BB5\u4E00\n\t\x1b[31m\u2028\u2029\u202E"
        << std::string(4'096, 'x');
    const std::string unsafe_line = unsafe_output.str();
    ok &= Expect(unsafe_line.find(
                     "\u9636\u6BB5\u4E00\\n\\t\\x1B[31m\\u2028\\u2029\\u202E") !=
                         std::string::npos &&
                     unsafe_line.find('\x1b') == std::string::npos &&
                     unsafe_line.find("[truncated]") != std::string::npos &&
                     std::count(unsafe_line.begin(), unsafe_line.end(), '\n') ==
                         1 &&
                     unsafe_line.size() < 2'200,
                 "runtime logs should escape and bound untrusted diagnostics");
    if (ok) {
        std::cout << "runtime_log_test: PASS\n";
        return 0;
    }
    return 1;
}
