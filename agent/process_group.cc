#include "agent/process_group.h"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <system_error>

namespace drex::agent {

TaskIsolationCleanupResult CleanupProcessGroup(pid_t leader) {
    if (leader <= 1) {
        return TaskIsolationCleanupResult::Failed("invalid workload process group");
    }
    if (kill(-leader, SIGKILL) != 0 && errno != ESRCH) {
        return TaskIsolationCleanupResult::Failed("cannot terminate workload process group");
    }
    // kill(..., 0) includes zombies, which may be reaped by another parent.
    // Check for live members instead, while retaining our own leader zombie.
    // A process whose main thread exited first is already shown as a zombie.
    // Its remaining threads still hold device files and memory, so only a
    // zombie without other threads has released its resources.
    std::error_code error;
    std::filesystem::directory_iterator entries("/proc", error);
    const std::filesystem::directory_iterator end;
    for (; !error && entries != end; entries.increment(error)) {
        const auto name = entries->path().filename().string();
        if (name.empty() || !std::all_of(name.begin(), name.end(),
                                         [](char value) { return value >= '0' && value <= '9'; })) {
            continue;
        }
        std::ifstream input(entries->path() / "stat");
        if (!input) {
            if (!std::filesystem::exists(entries->path(), error) && !error) {
                continue; // Process exited during the scan.
            }
            return TaskIsolationCleanupResult::Failed("cannot inspect workload process-group members");
        }
        std::string stat;
        std::getline(input, stat);
        const auto command_end = stat.rfind(')');
        if (command_end == std::string::npos) {
            return TaskIsolationCleanupResult::Failed("invalid process status during group cleanup");
        }
        std::istringstream fields(stat.substr(command_end + 1));
        char state = 0;
        pid_t parent = 0;
        pid_t group = 0;
        if (!(fields >> state >> parent >> group)) {
            return TaskIsolationCleanupResult::Failed("incomplete process status during group cleanup");
        }
        if (group != leader) {
            continue;
        }
        // num_threads is field 20 of proc_pid_stat(5); the group ID is field 5.
        constexpr int kFieldsBeforeThreadCount = 14;
        std::string skipped;
        for (int field = 0; field < kFieldsBeforeThreadCount; ++field) {
            fields >> skipped;
        }
        long threads = 0;
        if (!(fields >> threads)) {
            return TaskIsolationCleanupResult::Failed("incomplete process status during group cleanup");
        }
        if ((state != 'Z' && state != 'X') || threads > 1) {
            return TaskIsolationCleanupResult::Retry();
        }
    }
    return error ? TaskIsolationCleanupResult::Failed(error.message())
                 : TaskIsolationCleanupResult::Complete();
}

} // namespace drex::agent
