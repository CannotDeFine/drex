#include "agent/local_process_executor.h"

#include "agent/process_group.h"

#include "agent/scheduling/allocation_validator.h"
#include "common/control_limits.h"

#include <cstdint>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <sys/types.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

namespace drex::agent {
namespace {

namespace api = ::drex::control::v1;

bool RequiresSchedulingBackend(
    const ValidatedSchedulingRequest &request) {
    return std::any_of(
        request.compute_resources().begin(),
        request.compute_resources().end(),
        [](const AssignedComputeResource &assigned) {
            return assigned.kind != resource::ComputeKind::kCpu;
        });
}

enum class TerminationReason : std::uint8_t {
    kNone,
    kCancellation,
    kLeaseExpired,
    kAgentShutdown,
};

struct ChildProcess {
    pid_t pid{-1};
    std::string task_id;
    std::string allocation_id;
    std::uint64_t lease_generation{0};
    std::chrono::steady_clock::time_point lease_expiry;
    std::string process_spec;
    std::uint32_t cpu_utilization_percent{0};
    std::vector<AssignedComputeResource> compute_resources;
    std::uint64_t scheduling_revision{0};
    bool runtime_tracking_required{false};
    bool runtime_tracking_pending{false};
    std::string runtime_tracking_error;
    bool running{true};
    bool finished{false};
    int wait_status{0};
    bool leader_waitable{true};
    std::unique_ptr<PreparedTaskIsolation> isolation;
    std::string isolation_error;
    TerminationReason termination_reason{TerminationReason::kNone};
};

SchedulingRuntimeWorkload RuntimeWorkload(const ChildProcess &process) {
    return {process.task_id, process.allocation_id,
            static_cast<std::int64_t>(process.pid),
            process.compute_resources};
}

struct PreparedProcess {
    std::filesystem::path executable;
    std::filesystem::path working_directory;
    std::vector<std::string> arguments;
    std::vector<std::string> environment;
};

std::int64_t SystemUnixNowMilliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::chrono::steady_clock::time_point SystemMonotonicNow() {
    return std::chrono::steady_clock::now();
}

std::optional<std::chrono::milliseconds> LeaseRemaining(
    const api::Lease &lease, std::int64_t unix_now_ms) {
    if (lease.remaining_duration_ms() != 0) {
        if (lease.remaining_duration_ms() >
            static_cast<std::uint64_t>(
                std::numeric_limits<std::int64_t>::max())) {
            return std::nullopt;
        }
        return std::chrono::milliseconds(static_cast<std::int64_t>(
            lease.remaining_duration_ms()));
    }
    if (lease.expires_at_unix_ms() <= unix_now_ms) {
        return std::nullopt;
    }
    return std::chrono::milliseconds(lease.expires_at_unix_ms() - unix_now_ms);
}

std::string ValidateProcessSpec(const api::ProcessSpec &process) {
    if (!process.compute_session_digest().empty()) {
        return "compute sessions cannot launch local processes";
    }
    if (process.argv().empty() ||
        static_cast<std::size_t>(process.argv_size()) >
            control_limits::kMaximumArguments ||
        static_cast<std::size_t>(process.environment_size()) >
            control_limits::kMaximumEnvironmentEntries) {
        return "process argv and environment exceed their allowed counts";
    }
    std::size_t process_bytes = process.working_directory().size();
    for (const auto &argument : process.argv()) {
        if (argument.size() > control_limits::kMaximumArgumentBytes ||
            argument.find('\0') != std::string::npos) {
            return "process arguments must be bounded and contain no NUL bytes";
        }
        process_bytes += argument.size();
    }
    if (process.argv(0).empty() || process.argv(0).front() != '/') {
        return "process executable must be an absolute path";
    }
    if (process.working_directory().empty() ||
        process.working_directory().front() != '/' ||
        process.working_directory().size() >
            control_limits::kMaximumArgumentBytes ||
        process.working_directory().find('\0') != std::string::npos) {
        return "process working directory must be a bounded absolute path";
    }
    for (const auto &[key, value] : process.environment()) {
        if (key.empty() ||
            key.size() > control_limits::kMaximumEnvironmentKeyBytes ||
            key.find('=') != std::string::npos ||
            key.find('\0') != std::string::npos ||
            value.size() > control_limits::kMaximumEnvironmentValueBytes ||
            value.find('\0') != std::string::npos) {
            return "process environment contains an invalid key or value";
        }
        process_bytes += key.size() + value.size();
    }
    if (process_bytes > control_limits::kMaximumProcessBytes) {
        return "process specification exceeds 65536 bytes";
    }
    return {};
}

void AppendFingerprintField(std::string_view value, std::string *fingerprint) {
    fingerprint->append(std::to_string(value.size()));
    fingerprint->push_back(':');
    fingerprint->append(value);
}

std::string ProcessFingerprint(const api::ProcessSpec &process) {
    std::string fingerprint;
    for (const auto &argument : process.argv()) {
        AppendFingerprintField(argument, &fingerprint);
    }
    fingerprint.push_back('|');
    std::map<std::string, std::string> ordered_environment;
    for (const auto &[key, value] : process.environment()) {
        ordered_environment.emplace(key, value);
    }
    for (const auto &[key, value] : ordered_environment) {
        AppendFingerprintField(key, &fingerprint);
        AppendFingerprintField(value, &fingerprint);
    }
    fingerprint.push_back('|');
    AppendFingerprintField(process.working_directory(), &fingerprint);
    return fingerprint;
}

bool IsWithin(const std::filesystem::path &path,
              const std::filesystem::path &root) {
    auto path_part = path.begin();
    auto root_part = root.begin();
    for (; root_part != root.end(); ++root_part, ++path_part) {
        if (path_part == path.end() || *path_part != *root_part) {
            return false;
        }
    }
    return true;
}

std::optional<std::filesystem::path> CanonicalPath(
    const std::filesystem::path &input, bool require_directory,
    std::string *error) {
    std::error_code filesystem_error;
    std::filesystem::path canonical =
        std::filesystem::canonical(input, filesystem_error);
    if (filesystem_error) {
        *error = "path cannot be resolved: " + input.string();
        return std::nullopt;
    }
    const bool valid = require_directory
                           ? std::filesystem::is_directory(canonical, filesystem_error)
                           : std::filesystem::is_regular_file(canonical, filesystem_error);
    if (filesystem_error || !valid) {
        *error = require_directory ? "working path is not a directory"
                                   : "executable path is not a regular file";
        return std::nullopt;
    }
    return canonical;
}

std::map<std::string, std::string> InheritedEnvironment() {
    std::map<std::string, std::string> result;
    for (char **entry = environ; entry != nullptr && *entry != nullptr; ++entry) {
        const std::string value(*entry);
        const std::size_t separator = value.find('=');
        if (separator != std::string::npos && separator != 0) {
            result.emplace(value.substr(0, separator), value.substr(separator + 1));
        }
    }
    return result;
}

std::string JoinLibraryPaths(
    const std::vector<std::filesystem::path> &paths,
    const std::string &existing) {
    std::string result;
    for (const auto &path : paths) {
        if (!result.empty()) {
            result.push_back(':');
        }
        result.append(path.string());
    }
    if (!existing.empty()) {
        if (!result.empty()) {
            result.push_back(':');
        }
        result.append(existing);
    }
    return result;
}

int AttachCurrentProcess(int descriptor) {
    if (descriptor < 0) {
        return EBADF;
    }
    constexpr char kCurrentProcess[] = "0";
    ssize_t result = 0;
    do {
        result = write(descriptor, kCurrentProcess, sizeof(kCurrentProcess) - 1);
    } while (result < 0 && errno == EINTR);
    if (result != static_cast<ssize_t>(sizeof(kCurrentProcess) - 1)) {
        return result < 0 ? errno : EIO;
    }
    return 0;
}

int Spawn(const PreparedProcess &process, std::optional<int> isolation_attach_file, pid_t *pid) {
    std::vector<char *> arguments;
    arguments.reserve(process.arguments.size() + 1);
    for (const auto &argument : process.arguments) {
        arguments.push_back(const_cast<char *>(argument.c_str()));
    }
    arguments.push_back(nullptr);

    std::vector<char *> environment;
    environment.reserve(process.environment.size() + 1);
    for (const auto &entry : process.environment) {
        environment.push_back(const_cast<char *>(entry.c_str()));
    }
    environment.push_back(nullptr);

    int error_pipe[2]{};
    if (pipe2(error_pipe, O_CLOEXEC) != 0) {
        return errno;
    }
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child < 0) {
        const int error = errno;
        close(error_pipe[0]);
        close(error_pipe[1]);
        return error;
    }
    if (child == 0) {
        close(error_pipe[0]);
        int child_error = 0;
        sigset_t empty_signals{};
        if (sigemptyset(&empty_signals) != 0) {
            child_error = errno;
        }
        if (child_error == 0 && isolation_attach_file.has_value()) {
            child_error = AttachCurrentProcess(*isolation_attach_file);
        }
        if (child_error == 0 &&
            sigprocmask(SIG_SETMASK, &empty_signals, nullptr) != 0) {
            child_error = errno;
        }
        if (child_error == 0 && prctl(PR_SET_PDEATHSIG, SIGKILL) != 0) {
            child_error = errno;
        }
        if (child_error == 0 && getppid() != parent) {
            child_error = ECHILD;
        }
        if (child_error == 0 && setpgid(0, 0) != 0) {
            child_error = errno;
        }
        if (child_error == 0 &&
            chdir(process.working_directory.c_str()) != 0) {
            child_error = errno;
        }
        if (child_error == 0) {
            execve(process.executable.c_str(), arguments.data(), environment.data());
            child_error = errno;
        }
        const ssize_t ignored = write(error_pipe[1], &child_error,
                                      sizeof(child_error));
        (void)ignored;
        _exit(127);
    }

    close(error_pipe[1]);
    int child_error = 0;
    ssize_t bytes = 0;
    do {
        bytes = read(error_pipe[0], &child_error, sizeof(child_error));
    } while (bytes < 0 && errno == EINTR);
    close(error_pipe[0]);
    if (bytes > 0) {
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        return child_error;
    }
    if (bytes < 0) {
        const int error = errno;
        kill(child, SIGKILL);
        int status = 0;
        while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
        }
        return error;
    }
    (void)setpgid(child, child);
    *pid = child;
    return 0;
}

bool SignalProcessGroup(pid_t pid, int signal) {
    if (kill(-pid, signal) == 0) {
        return true;
    }
    if (errno == ESRCH && kill(pid, signal) == 0) {
        return true;
    }
    return errno == ESRCH;
}

ProcessExitEvent MakeExitEvent(const ChildProcess &process, int status) {
    ProcessExitEvent event;
    event.task_id = process.task_id;
    event.allocation_id = process.allocation_id;
    event.lease_generation = process.lease_generation;
    if (WIFEXITED(status)) {
        event.exit_code = WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        event.signal = WTERMSIG(status);
    }
    switch (process.termination_reason) {
    case TerminationReason::kCancellation:
        event.kind = ProcessExitKind::kCanceled;
        event.message = "workload process group stopped after cancellation";
        return event;
    case TerminationReason::kLeaseExpired:
        event.kind = ProcessExitKind::kLeaseExpired;
        event.message = "workload process group stopped at lease expiry";
        return event;
    case TerminationReason::kAgentShutdown:
        event.kind = ProcessExitKind::kAgentShutdown;
        event.message = "workload process group stopped during Agent shutdown";
        return event;
    case TerminationReason::kNone:
        break;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        event.kind = ProcessExitKind::kSucceeded;
        event.message = "workload process exited successfully";
    } else {
        event.kind = ProcessExitKind::kFailed;
        event.message = "workload process exited unsuccessfully";
    }
    return event;
}

} // namespace

class LocalProcessExecutor::Impl {
  public:
    Impl(resource::NodeDescriptor inventory, LocalProcessExecutorOptions options)
        : validator_(std::move(inventory)), options_(std::move(options)) {
        if (options_.termination_grace <= std::chrono::milliseconds::zero() ||
            options_.reap_interval <= std::chrono::milliseconds::zero() ||
            options_.max_retained_processes == 0) {
            throw std::invalid_argument("process executor intervals must be positive");
        }
        if (!options_.unix_now_ms) {
            options_.unix_now_ms = SystemUnixNowMilliseconds;
        }
        if (!options_.monotonic_now) {
            options_.monotonic_now = SystemMonotonicNow;
        }
        reaper_ = std::thread([this]() { ReapLoop(); });
    }

    ~Impl() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_requested_ = true;
            for (auto &[allocation_id, process] : processes_) {
                (void)allocation_id;
                if (process.running) {
                    process.termination_reason = TerminationReason::kAgentShutdown;
                    std::string isolation_error;
                    if (process.isolation) {
                        (void)process.isolation->Kill(&isolation_error);
                    }
                    SignalProcessGroup(process.pid, SIGKILL);
                }
            }
        }
        wakeup_.notify_all();
        if (reaper_.joinable()) {
            reaper_.join();
        }
    }

    CommandExecutionResult Launch(const api::LaunchTaskCommand &launch) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto existing = ExistingLaunchLocked(launch);
            if (existing.has_value()) {
                return *existing;
            }
            if (CleanupBlocks(launch.allocation())) {
                return CommandExecutionResult::Rejected(
                    "Agent admission is blocked by an unresolved task isolation cleanup failure");
            }
            if (options_.admission_error) {
                const std::string error = options_.admission_error();
                if (!error.empty()) {
                    return CommandExecutionResult::Rejected(
                        "Agent admission is blocked: " + error);
                }
            }
        }
        const auto validation =
            validator_.Validate(launch.allocation(), options_.unix_now_ms());
        if (!validation.ok() || !validation.request) {
            return CommandExecutionResult::Rejected(validation.error);
        }
        const auto lease_remaining = LeaseRemaining(
            launch.allocation().lease(), options_.unix_now_ms());
        if (!lease_remaining.has_value()) {
            return CommandExecutionResult::Rejected(
                "allocation lease duration is invalid");
        }
        const auto local_lease_expiry =
            options_.monotonic_now() + *lease_remaining;
        if (launch.allocation().has_network()) {
            return CommandExecutionResult::Rejected(
                "network allocation enforcement is not configured");
        }
        const bool requires_scheduling_backend =
            RequiresSchedulingBackend(*validation.request);
        if (requires_scheduling_backend && options_.scheduling_backend == nullptr) {
            return CommandExecutionResult::Rejected(
                "compute allocation requires a configured scheduling backend");
        }
        std::string error;
        bool retryable = false;
        std::optional<PreparedProcess> prepared =
            Prepare(launch, *validation.request, &retryable, &error);
        if (!prepared.has_value()) {
            return retryable
                       ? CommandExecutionResult::Retryable(std::move(error))
                       : CommandExecutionResult::Rejected(std::move(error));
        }

        std::lock_guard<std::mutex> lock(mutex_);
        const auto existing = ExistingLaunchLocked(launch);
        if (existing.has_value()) {
            return *existing;
        }

        if (CleanupBlocks(launch.allocation())) {
            return CommandExecutionResult::Rejected("device cleanup is blocked");
        }
        const bool requires_host_isolation = !launch.allocation().cpu_core_ids().empty();
        if (requires_host_isolation && options_.task_isolator == nullptr) {
            return CommandExecutionResult::Rejected("CPU allocation requires a configured cgroup task isolator");
        }
        TaskIsolationRequest isolation_request;
        isolation_request.cpu_utilization_percent =
            launch.allocation().cpu_utilization_percent();
        isolation_request.allocation_id = launch.allocation().allocation_id();
        isolation_request.cpu_core_ids.assign(
            launch.allocation().cpu_core_ids().begin(),
            launch.allocation().cpu_core_ids().end());
        isolation_request.memory_bytes = launch.allocation().memory_bytes();
        TaskIsolationPrepareResult isolation;
        if (requires_host_isolation) {
            isolation = options_.task_isolator->Prepare(isolation_request);
        }
        if (requires_host_isolation && !isolation.ok()) {
            return CommandExecutionResult::Rejected(
                "failed to prepare task isolation: " + isolation.error);
        }
        if (isolation.isolation && isolation.isolation->attach_file_descriptor() < 0) {
            return CommandExecutionResult::Rejected(
                "task isolator returned an invalid attach file");
        }

        pid_t pid = -1;
        std::optional<int> attach;
        if (isolation.isolation) {
            attach = isolation.isolation->attach_file_descriptor();
        }
        const int spawn_error =
            Spawn(*prepared, attach, &pid);
        if (isolation.isolation) {
            isolation.isolation->CloseAttachFile();
        }
        if (spawn_error != 0) {
            const TaskIsolationCleanupResult cleanup =
                isolation.isolation ? isolation.isolation->Cleanup()
                                    : TaskIsolationCleanupResult::Complete();
            std::string cleanup_message;
            if (cleanup.state != TaskIsolationCleanupState::kComplete) {
                cleanup_message = "; task isolation cleanup failed";
                if (!cleanup.error.empty()) {
                    cleanup_message += ": " + cleanup.error;
                }
            }
            return CommandExecutionResult::Rejected(
                "failed to launch workload: " +
                std::error_code(spawn_error, std::generic_category()).message() +
                cleanup_message);
        }
        ChildProcess process;
        process.pid = pid;
        process.task_id = launch.allocation().task_id();
        process.allocation_id = launch.allocation().allocation_id();
        process.lease_generation = launch.allocation().lease().generation();
        process.lease_expiry = local_lease_expiry;
        process.process_spec = ProcessFingerprint(launch.process());
        process.cpu_utilization_percent = launch.allocation().cpu_utilization_percent();
        process.compute_resources = validation.request->compute_resources();
        process.runtime_tracking_required = requires_scheduling_backend;
        process.runtime_tracking_pending = requires_scheduling_backend;
        if (requires_scheduling_backend) {
            process.runtime_tracking_error =
                "runtime scheduling tracking is pending";
        }
        process.isolation = std::move(isolation.isolation);
        processes_.emplace(process.allocation_id, std::move(process));
        wakeup_.notify_all();
        return CommandExecutionResult::Applied("workload process started");
    }

    CommandExecutionResult Cancel(const api::CancelTaskCommand &cancellation) {
        std::unique_lock<std::mutex> lock(mutex_);
        const auto process = processes_.find(cancellation.allocation_id());
        if (process == processes_.end()) {
            return CommandExecutionResult::Applied(
                "allocation has no local process");
        }
        const auto matches = [&cancellation](const ChildProcess &child) {
            return child.task_id == cancellation.task_id() &&
                   child.lease_generation == cancellation.lease_generation();
        };
        if (!matches(process->second)) {
            return CommandExecutionResult::Rejected(
                "cancellation does not match the local allocation process");
        }
        // ReapLoop only finishes a child after successful isolation cleanup.
        // It can evict that record before we wake, so look up the original
        // child under the lock on every check and ignore any replacement.
        const auto cleaned_up = [this, &cancellation, &matches, pid = process->second.pid] {
            const auto current = processes_.find(cancellation.allocation_id());
            return current == processes_.end() || current->second.pid != pid ||
                   !matches(current->second) || current->second.finished;
        };
        if (!process->second.running) {
            if (!exited_.wait_for(lock, options_.termination_grace, cleaned_up)) {
                return CommandExecutionResult::Rejected(
                    "allocation process exited but its cgroup is not clean");
            }
            return CommandExecutionResult::Applied(
                "allocation process is already stopped");
        }
        process->second.termination_reason = TerminationReason::kCancellation;
        if (!SignalProcessGroup(process->second.pid, SIGTERM)) {
            return CommandExecutionResult::Rejected(
                "failed to signal the workload process group");
        }
        wakeup_.notify_all();
        if (!exited_.wait_for(lock, options_.termination_grace, cleaned_up)) {
            // The final predicate check found the same unfinished child, and
            // we still hold the lock through both kill operations.
            const auto &child = processes_.at(cancellation.allocation_id());
            std::string isolation_error;
            if (child.isolation && !child.isolation->Kill(&isolation_error)) {
                return CommandExecutionResult::Rejected(
                    "failed to kill the workload cgroup: " + isolation_error);
            }
            if (!SignalProcessGroup(child.pid, SIGKILL)) {
                return CommandExecutionResult::Rejected(
                    "failed to kill the workload process group");
            }
            wakeup_.notify_all();
            if (!exited_.wait_for(lock, options_.termination_grace, cleaned_up)) {
                return CommandExecutionResult::Rejected(
                    "workload cgroup did not stop and clean up after SIGKILL");
            }
        }
        return CommandExecutionResult::Applied("workload process group stopped");
    }

    CommandExecutionResult UpdateComputeShare(
        const api::UpdateTaskComputeShareCommand &update) {
        if (update.task_id().empty() || update.allocation_id().empty() ||
            update.lease_generation() == 0 || update.revision() == 0 ||
            update.resource_id().empty() ||
            update.utilization_percent() == 0 ||
            update.utilization_percent() > 100) {
            return CommandExecutionResult::Rejected(
                "runtime compute-share update is incomplete or invalid");
        }
        if (options_.scheduling_backend == nullptr) {
            return CommandExecutionResult::Rejected(
                "runtime compute-share update requires a scheduling backend");
        }

        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto process = processes_.find(update.allocation_id());
            if (process == processes_.end() || !process->second.running) {
                return CommandExecutionResult::Rejected(
                    "allocation process is no longer running");
            }
            if (process->second.task_id != update.task_id() ||
                process->second.lease_generation !=
                    update.lease_generation()) {
                return CommandExecutionResult::Rejected(
                    "runtime compute-share update does not match the local allocation process");
            }
            if (process->second.termination_reason !=
                    TerminationReason::kNone ||
                options_.monotonic_now() >=
                    process->second.lease_expiry) {
                return CommandExecutionResult::Rejected(
                    "runtime compute-share update arrived after the local allocation lease expired or stopped");
            }
            if (process->second.runtime_tracking_pending) {
                return CommandExecutionResult::Retryable(
                    "runtime scheduling tracking is not ready: " +
                    process->second.runtime_tracking_error);
            }
            const auto resource = std::find_if(
                process->second.compute_resources.begin(),
                process->second.compute_resources.end(),
                [&update](const auto &candidate) {
                    return candidate.resource_id == update.resource_id() &&
                           candidate.kind != resource::ComputeKind::kCpu;
                });
            if (resource == process->second.compute_resources.end()) {
                return CommandExecutionResult::Rejected(
                    "runtime compute-share update references an unassigned accelerator resource");
            }
            if (update.revision() <
                    process->second.scheduling_revision ||
                (update.revision() ==
                     process->second.scheduling_revision &&
                 update.utilization_percent() !=
                     resource->utilization_percent)) {
                return CommandExecutionResult::Rejected(
                    "runtime compute-share update is stale or conflicting");
            }
            if (update.revision() ==
                process->second.scheduling_revision) {
                return CommandExecutionResult::Applied(
                    "runtime compute scheduling share was already applied");
            }
        }

        SchedulingRuntimeUpdateResult result;
        try {
            result = options_.scheduling_backend->UpdateRuntimeShare(
                {update.task_id(), update.allocation_id(),
                 update.revision(), update.resource_id(),
                 update.utilization_percent()});
        } catch (const std::exception &error) {
            return CommandExecutionResult::Retryable(
                "runtime scheduling update threw an exception: " +
                std::string(error.what()));
        } catch (...) {
            return CommandExecutionResult::Retryable(
                "runtime scheduling update threw an unknown exception");
        }
        if (!result.ok()) {
            return result.retryable()
                       ? CommandExecutionResult::Retryable(
                             std::move(result.error))
                       : CommandExecutionResult::Rejected(
                             std::move(result.error));
        }

        std::lock_guard<std::mutex> lock(mutex_);
        const auto process = processes_.find(update.allocation_id());
        if (process != processes_.end() && process->second.running &&
            process->second.task_id == update.task_id()) {
            const auto resource = std::find_if(
                process->second.compute_resources.begin(),
                process->second.compute_resources.end(),
                [&update](const auto &candidate) {
                    return candidate.resource_id == update.resource_id();
                });
            if (resource != process->second.compute_resources.end()) {
                resource->utilization_percent =
                    update.utilization_percent();
            }
            process->second.scheduling_revision = update.revision();
        }
        return CommandExecutionResult::Applied(
            "runtime compute scheduling share updated");
    }

    LocalProcessExecutorSnapshot Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::size_t running = 0;
        for (const auto &[allocation_id, process] : processes_) {
            (void)allocation_id;
            if (process.running) {
                ++running;
            }
        }
        return {running, processes_.size(), isolation_cleanup_blocked_, accelerator_cleanup_blocked_};
    }

    std::vector<TrackedTaskLease> ActiveLeases() const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto now = options_.monotonic_now();
        std::vector<TrackedTaskLease> leases;
        for (const auto &[allocation_id, process] : processes_) {
            if (!process.running ||
                process.termination_reason != TerminationReason::kNone) {
                continue;
            }
            const auto remaining = process.lease_expiry > now
                                       ? std::chrono::duration_cast<
                                             std::chrono::milliseconds>(
                                             process.lease_expiry - now)
                                       : std::chrono::milliseconds::zero();
            leases.push_back({process.task_id, allocation_id,
                              process.lease_generation, remaining});
        }
        return leases;
    }

    bool ApplyLeaseRenewal(
        const TrackedTaskLease &lease,
        std::chrono::milliseconds remaining_duration) {
        if (remaining_duration <= std::chrono::milliseconds::zero()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto process = processes_.find(lease.allocation_id);
        if (process == processes_.end() || !process->second.running) {
            return true;
        }
        if (process->second.task_id != lease.task_id ||
            process->second.lease_generation != lease.generation ||
            process->second.termination_reason != TerminationReason::kNone) {
            return false;
        }
        process->second.lease_expiry = std::max(
            process->second.lease_expiry,
            options_.monotonic_now() + remaining_duration);
        wakeup_.notify_all();
        return true;
    }

  private:
    bool CleanupBlocks(const api::Allocation &allocation) const {
        const bool has_accelerator = std::any_of(
            allocation.compute_resources().begin(), allocation.compute_resources().end(),
            [](const auto &device) { return device.kind() != api::COMPUTE_KIND_CPU; });
        return (!allocation.cpu_core_ids().empty() && isolation_cleanup_blocked_) ||
               (has_accelerator && accelerator_cleanup_blocked_);
    }

    std::optional<PreparedProcess> Prepare(
        const api::LaunchTaskCommand &launch,
        const ValidatedSchedulingRequest &validated, bool *retryable,
        std::string *error) const {
        *retryable = false;
        const std::string process_error = ValidateProcessSpec(launch.process());
        if (!process_error.empty()) {
            *error = process_error;
            return std::nullopt;
        }
        std::optional<std::filesystem::path> workspace_root =
            CanonicalPath(options_.workspace_root, true, error);
        if (!workspace_root.has_value()) {
            return std::nullopt;
        }
        std::optional<std::filesystem::path> working_directory =
            CanonicalPath(launch.process().working_directory(), true, error);
        if (!working_directory.has_value() ||
            !IsWithin(*working_directory, *workspace_root)) {
            *error = "process working directory escapes the Agent workspace root";
            return std::nullopt;
        }
        if (launch.process().argv().empty()) {
            *error = "process argument vector must not be empty";
            return std::nullopt;
        }
        std::optional<std::filesystem::path> executable =
            CanonicalPath(launch.process().argv(0), false, error);
        if (!executable.has_value()) {
            return std::nullopt;
        }
        bool executable_allowed = false;
        for (const auto &root : options_.executable_roots) {
            std::string root_error;
            const auto canonical_root = CanonicalPath(root, true, &root_error);
            if (canonical_root.has_value() && IsWithin(*executable, *canonical_root)) {
                executable_allowed = true;
                break;
            }
        }
        if (!executable_allowed) {
            *error = "process executable is outside the Agent executable roots";
            return std::nullopt;
        }

        SchedulingLaunchConfig scheduling;
        if (RequiresSchedulingBackend(validated) &&
            options_.scheduling_backend != nullptr) {
            SchedulingPreparationResult result =
                options_.scheduling_backend->Prepare(validated);
            if (!result.ok()) {
                *retryable = result.retryable();
                *error =
                    "scheduling backend rejected launch: " + result.error();
                return std::nullopt;
            }
            scheduling = std::move(result).TakeLaunchConfig();
        }

        PreparedProcess process;
        process.executable = *executable;
        process.working_directory = *working_directory;
        process.arguments.assign(launch.process().argv().begin(),
                                 launch.process().argv().end());
        process.arguments.front() = executable->string();
        std::map<std::string, std::string> environment = InheritedEnvironment();
        for (const auto &[key, value] : launch.process().environment()) {
            environment[key] = value;
        }
        for (const auto &[key, value] : scheduling.environment) {
            environment[key] = value;
        }
        if (!scheduling.prepend_library_paths.empty()) {
            environment["LD_LIBRARY_PATH"] = JoinLibraryPaths(
                scheduling.prepend_library_paths, environment["LD_LIBRARY_PATH"]);
        }
        process.environment.reserve(environment.size());
        for (const auto &[key, value] : environment) {
            std::string entry;
            entry.reserve(key.size() + value.size() + 1);
            entry.append(key);
            entry.push_back('=');
            entry.append(value);
            process.environment.push_back(std::move(entry));
        }
        return process;
    }

    std::optional<CommandExecutionResult> ExistingLaunchLocked(
        const api::LaunchTaskCommand &launch) {
        const auto existing = processes_.find(launch.allocation().allocation_id());
        if (existing == processes_.end()) {
            return std::nullopt;
        }
        if (existing->second.task_id != launch.allocation().task_id() ||
            existing->second.lease_generation !=
                launch.allocation().lease().generation() ||
            existing->second.process_spec != ProcessFingerprint(launch.process()) ||
            existing->second.cpu_utilization_percent != launch.allocation().cpu_utilization_percent()) {
            return CommandExecutionResult::Rejected(
                "allocation ID is already bound to a different process");
        }
        if (existing->second.running) {
            const auto remaining = LeaseRemaining(
                launch.allocation().lease(), options_.unix_now_ms());
            if (!remaining.has_value()) {
                return CommandExecutionResult::Rejected(
                    "redelivered allocation lease duration is invalid");
            }
            existing->second.lease_expiry = std::max(
                existing->second.lease_expiry,
                options_.monotonic_now() + *remaining);
        }
        return CommandExecutionResult::Applied(
            "allocation process was already launched");
    }

    bool HasUnfinishedProcess() const {
        for (const auto &[allocation_id, process] : processes_) {
            (void)allocation_id;
            if (!process.finished) {
                return true;
            }
        }
        return false;
    }

    void ReapLoop() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stop_requested_ || HasUnfinishedProcess()) {
            const auto now = options_.monotonic_now();
            std::vector<std::pair<std::string, pid_t>> running;
            std::vector<SchedulingRuntimeWorkload> pending_runtime_tracks;
            for (auto &[allocation_id, process] : processes_) {
                if (process.running &&
                    process.termination_reason == TerminationReason::kNone &&
                    now >= process.lease_expiry) {
                    process.termination_reason = TerminationReason::kLeaseExpired;
                    std::string isolation_error;
                    if (process.isolation) {
                        (void)process.isolation->Kill(&isolation_error);
                    }
                    SignalProcessGroup(process.pid, SIGKILL);
                }
                if (process.running) {
                    running.emplace_back(allocation_id, process.pid);
                    if (process.runtime_tracking_pending) {
                        pending_runtime_tracks.push_back(
                            RuntimeWorkload(process));
                    }
                }
            }
            lock.unlock();

            std::vector<std::string> completed_runtime_tracks;
            if (options_.scheduling_backend != nullptr) {
                for (const auto &workload : pending_runtime_tracks) {
                    try {
                        options_.scheduling_backend->TrackRuntimeWorkload(
                            workload);
                        completed_runtime_tracks.push_back(
                            workload.allocation_id);
                    } catch (...) {
                        continue; // Retain the pending track for the next iteration.
                    }
                }
            }

            std::vector<std::pair<std::string, int>> exited;
            for (const auto &[allocation_id, pid] : running) {
                siginfo_t info{};
                const int result = waitid(P_PID, static_cast<id_t>(pid), &info,
                                          WEXITED | WNOHANG | WNOWAIT);
                if (result == 0 && info.si_pid == pid) {
                    const int status = info.si_code == CLD_EXITED
                                           ? info.si_status << 8
                                           : info.si_status | (info.si_code == CLD_DUMPED ? 0x80 : 0);
                    exited.emplace_back(allocation_id, status);
                } else if (result < 0 && errno == ECHILD) {
                    exited.emplace_back(allocation_id, -1);
                }
            }

            lock.lock();
            for (const auto &allocation_id : completed_runtime_tracks) {
                const auto process = processes_.find(allocation_id);
                if (process != processes_.end() &&
                    process->second.running) {
                    process->second.runtime_tracking_pending = false;
                    process->second.runtime_tracking_error.clear();
                }
            }
            for (const auto &[allocation_id, status] : exited) {
                const auto process = processes_.find(allocation_id);
                if (process == processes_.end() || !process->second.running) {
                    continue;
                }
                process->second.running = false;
                process->second.leader_waitable = status != -1;
                process->second.wait_status = status == -1 ? 1 << 8 : status;
            }

            bool newly_finished = false;
            for (auto &[allocation_id, process] : processes_) {
                (void)allocation_id;
                if (process.running || process.finished) {
                    continue;
                }
                const TaskIsolationCleanupResult cleanup =
                    process.isolation         ? process.isolation->Cleanup()
                    : process.leader_waitable ? CleanupProcessGroup(process.pid)
                                              : TaskIsolationCleanupResult::Failed("workload leader was reaped externally; process-group identity is lost");
                if (cleanup.state == TaskIsolationCleanupState::kRetry) {
                    continue;
                }
                if (cleanup.state == TaskIsolationCleanupState::kFailed) {
                    process.isolation_error = cleanup.error;
                    if (process.isolation) {
                        isolation_cleanup_blocked_ = true;
                    } else {
                        accelerator_cleanup_blocked_ = true;
                    }
                    continue;
                }
                process.isolation_error.clear();
                isolation_cleanup_blocked_ = std::any_of(
                    processes_.begin(), processes_.end(),
                    [](const auto &entry) {
                        return !entry.second.finished &&
                               entry.second.isolation &&
                               !entry.second.isolation_error.empty();
                    });
                accelerator_cleanup_blocked_ = std::any_of(
                    processes_.begin(), processes_.end(), [](const auto &entry) {
                        return !entry.second.finished && !entry.second.isolation &&
                               !entry.second.isolation_error.empty();
                    });
                if (process.leader_waitable) {
                    int ignored_status = 0;
                    while (waitpid(process.pid, &ignored_status, 0) < 0 && errno == EINTR) {
                    }
                    process.leader_waitable = false;
                }
                ProcessExitEvent event =
                    MakeExitEvent(process, process.wait_status);
                process.finished = true;
                finished_order_.push_back(process.allocation_id);
                if (process.runtime_tracking_required) {
                    process.runtime_tracking_pending = false;
                    pending_runtime_forgets_.insert(
                        process.allocation_id);
                }
                pending_exit_events_.push_back(std::move(event));
                newly_finished = true;
            }
            while (finished_order_.size() >
                   options_.max_retained_processes) {
                std::string allocation_id =
                    std::move(finished_order_.front());
                finished_order_.pop_front();
                const auto process = processes_.find(allocation_id);
                if (process != processes_.end() && process->second.finished) {
                    processes_.erase(process);
                }
            }
            if (newly_finished) {
                exited_.notify_all();
            }
            const ProcessExitObserver observer = options_.exit_observer;
            const std::vector<ProcessExitEvent> events(
                pending_exit_events_.begin(), pending_exit_events_.end());
            const std::vector<std::string> pending_runtime_forgets(
                pending_runtime_forgets_.begin(),
                pending_runtime_forgets_.end());
            lock.unlock();
            std::vector<std::string> completed_runtime_forgets;
            if (options_.scheduling_backend != nullptr) {
                for (const auto &allocation_id : pending_runtime_forgets) {
                    try {
                        options_.scheduling_backend->ForgetRuntimeWorkload(
                            allocation_id);
                        completed_runtime_forgets.push_back(allocation_id);
                    } catch (...) {
                        continue; // Retry before considering the workload forgotten.
                    }
                }
            }
            std::size_t delivered = observer ? 0 : events.size();
            if (observer) {
                for (const auto &event : events) {
                    try {
                        if (!observer(event)) {
                            break;
                        }
                        ++delivered;
                    } catch (...) {
                        break;
                    }
                }
            }
            lock.lock();
            for (const auto &allocation_id : completed_runtime_forgets) {
                pending_runtime_forgets_.erase(allocation_id);
            }
            while (delivered > 0 && !pending_exit_events_.empty()) {
                pending_exit_events_.pop_front();
                --delivered;
            }
            wakeup_.wait_for(lock, options_.reap_interval);
        }
    }

    NodeAllocationValidator validator_;
    LocalProcessExecutorOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    std::condition_variable exited_;
    std::map<std::string, ChildProcess> processes_;
    std::deque<std::string> finished_order_;
    std::deque<ProcessExitEvent> pending_exit_events_;
    std::set<std::string> pending_runtime_forgets_;
    bool isolation_cleanup_blocked_{false};
    bool accelerator_cleanup_blocked_{false};
    bool stop_requested_{false};
    std::thread reaper_;
};

LocalProcessExecutor::LocalProcessExecutor(resource::NodeDescriptor inventory,
                                           LocalProcessExecutorOptions options)
    : impl_(std::make_unique<Impl>(std::move(inventory), std::move(options))) {}

LocalProcessExecutor::~LocalProcessExecutor() = default;

CommandExecutionResult LocalProcessExecutor::Launch(
    const api::LaunchTaskCommand &launch) {
    return impl_->Launch(launch);
}

CommandExecutionResult LocalProcessExecutor::Cancel(
    const api::CancelTaskCommand &cancellation) {
    return impl_->Cancel(cancellation);
}

CommandExecutionResult LocalProcessExecutor::UpdateComputeShare(
    const api::UpdateTaskComputeShareCommand &update) {
    return impl_->UpdateComputeShare(update);
}

LocalProcessExecutorSnapshot LocalProcessExecutor::Snapshot() const {
    return impl_->Snapshot();
}

std::vector<TrackedTaskLease> LocalProcessExecutor::ActiveLeases() const {
    return impl_->ActiveLeases();
}

bool LocalProcessExecutor::ApplyLeaseRenewal(
    const TrackedTaskLease &lease,
    std::chrono::milliseconds remaining_duration) {
    return impl_->ApplyLeaseRenewal(lease, remaining_duration);
}

} // namespace drex::agent
