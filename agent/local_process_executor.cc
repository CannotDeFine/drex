#include "agent/local_process_executor.h"

#include "agent/scheduling/allocation_validator.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <optional>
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

enum class TerminationReason {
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
    std::int64_t lease_expiry_unix_ms{0};
    std::string process_spec;
    bool running{true};
    bool finished{false};
    int wait_status{0};
    std::unique_ptr<PreparedTaskIsolation> isolation;
    std::string isolation_error;
    TerminationReason termination_reason{TerminationReason::kNone};
};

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

std::string ValidateProcessSpec(const api::ProcessSpec &process) {
    constexpr std::size_t kMaximumArguments = 256;
    constexpr std::size_t kMaximumEnvironmentEntries = 256;
    constexpr std::size_t kMaximumArgumentBytes = 4'096;
    constexpr std::size_t kMaximumEnvironmentKeyBytes = 255;
    constexpr std::size_t kMaximumEnvironmentValueBytes = 8'192;
    constexpr std::size_t kMaximumProcessBytes = 65'536;
    if (process.argv().empty() ||
        static_cast<std::size_t>(process.argv_size()) > kMaximumArguments ||
        static_cast<std::size_t>(process.environment_size()) >
            kMaximumEnvironmentEntries) {
        return "process argv and environment exceed their allowed counts";
    }
    std::size_t process_bytes = process.working_directory().size();
    for (const auto &argument : process.argv()) {
        if (argument.size() > kMaximumArgumentBytes ||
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
        process.working_directory().size() > kMaximumArgumentBytes ||
        process.working_directory().find('\0') != std::string::npos) {
        return "process working directory must be a bounded absolute path";
    }
    for (const auto &[key, value] : process.environment()) {
        if (key.empty() || key.size() > kMaximumEnvironmentKeyBytes ||
            key.find('=') != std::string::npos ||
            key.find('\0') != std::string::npos ||
            value.size() > kMaximumEnvironmentValueBytes ||
            value.find('\0') != std::string::npos) {
            return "process environment contains an invalid key or value";
        }
        process_bytes += key.size() + value.size();
    }
    if (process_bytes > kMaximumProcessBytes) {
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

int Spawn(const PreparedProcess &process, int isolation_attach_file, pid_t *pid) {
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
        if (child_error == 0) {
            child_error = AttachCurrentProcess(isolation_attach_file);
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
            options_.reap_interval <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("process executor intervals must be positive");
        }
        if (options_.task_isolator == nullptr) {
            throw std::invalid_argument("process executor requires a task isolator");
        }
        if (!options_.unix_now_ms) {
            options_.unix_now_ms = SystemUnixNowMilliseconds;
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
                    (void)process.isolation->Kill(&isolation_error);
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
        }
        const auto validation =
            validator_.Validate(launch.allocation(), options_.unix_now_ms());
        if (!validation.ok()) {
            return CommandExecutionResult::Rejected(validation.error);
        }
        if (launch.allocation().has_network()) {
            return CommandExecutionResult::Rejected(
                "network allocation enforcement is not configured");
        }
        const bool requires_scheduling_backend = std::any_of(
            validation.request->compute_resources().begin(),
            validation.request->compute_resources().end(),
            [](const AssignedComputeResource &assigned) {
                return assigned.kind != resource::ComputeKind::kCpu;
            });
        if (requires_scheduling_backend && options_.scheduling_backend == nullptr) {
            return CommandExecutionResult::Rejected(
                "compute allocation requires a configured scheduling backend");
        }
        std::string error;
        std::optional<PreparedProcess> prepared =
            Prepare(launch, *validation.request, &error);
        if (!prepared.has_value()) {
            return CommandExecutionResult::Rejected(std::move(error));
        }

        std::lock_guard<std::mutex> lock(mutex_);
        const auto existing = ExistingLaunchLocked(launch);
        if (existing.has_value()) {
            return *existing;
        }

        TaskIsolationRequest isolation_request;
        isolation_request.allocation_id = launch.allocation().allocation_id();
        isolation_request.cpu_core_ids.assign(
            launch.allocation().cpu_core_ids().begin(),
            launch.allocation().cpu_core_ids().end());
        isolation_request.memory_bytes = launch.allocation().memory_bytes();
        TaskIsolationPrepareResult isolation =
            options_.task_isolator->Prepare(isolation_request);
        if (!isolation.ok()) {
            return CommandExecutionResult::Rejected(
                "failed to prepare task isolation: " + isolation.error);
        }
        if (isolation.isolation->attach_file_descriptor() < 0) {
            return CommandExecutionResult::Rejected(
                "task isolator returned an invalid attach file");
        }

        pid_t pid = -1;
        const int spawn_error =
            Spawn(*prepared, isolation.isolation->attach_file_descriptor(), &pid);
        isolation.isolation->CloseAttachFile();
        if (spawn_error != 0) {
            const TaskIsolationCleanupResult cleanup =
                isolation.isolation->Cleanup();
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
        process.lease_expiry_unix_ms =
            launch.allocation().lease().expires_at_unix_ms();
        process.process_spec = ProcessFingerprint(launch.process());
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
        if (process->second.task_id != cancellation.task_id() ||
            process->second.lease_generation != cancellation.lease_generation()) {
            return CommandExecutionResult::Rejected(
                "cancellation does not match the local allocation process");
        }
        if (!process->second.running) {
            if (!process->second.finished &&
                !exited_.wait_for(lock, options_.termination_grace,
                                  [&process]() { return process->second.finished; })) {
                return CommandExecutionResult::Rejected(
                    "allocation process exited but its cgroup is not clean");
            }
            if (!process->second.isolation_error.empty()) {
                return CommandExecutionResult::Rejected(
                    "task isolation cleanup failed: " +
                    process->second.isolation_error);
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
        if (!exited_.wait_for(lock, options_.termination_grace,
                              [&process]() { return process->second.finished; })) {
            std::string isolation_error;
            if (!process->second.isolation->Kill(&isolation_error)) {
                return CommandExecutionResult::Rejected(
                    "failed to kill the workload cgroup: " + isolation_error);
            }
            if (!SignalProcessGroup(process->second.pid, SIGKILL)) {
                return CommandExecutionResult::Rejected(
                    "failed to kill the workload process group");
            }
            wakeup_.notify_all();
            if (!exited_.wait_for(lock, options_.termination_grace,
                                  [&process]() { return process->second.finished; })) {
                return CommandExecutionResult::Rejected(
                    "workload cgroup did not stop and clean up after SIGKILL");
            }
        }
        if (!process->second.isolation_error.empty()) {
            return CommandExecutionResult::Rejected(
                "task isolation cleanup failed: " +
                process->second.isolation_error);
        }
        return CommandExecutionResult::Applied("workload process group stopped");
    }

  private:
    std::optional<PreparedProcess> Prepare(
        const api::LaunchTaskCommand &launch,
        const ValidatedSchedulingRequest &validated, std::string *error) const {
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
        if (options_.scheduling_backend != nullptr) {
            SchedulingPreparationResult result =
                options_.scheduling_backend->Prepare(validated);
            if (!result.ok()) {
                *error = "scheduling backend rejected launch: " + result.error;
                return std::nullopt;
            }
            scheduling = std::move(*result.launch_config);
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
            existing->second.process_spec != ProcessFingerprint(launch.process())) {
            return CommandExecutionResult::Rejected(
                "allocation ID is already bound to a different process");
        }
        if (existing->second.running) {
            existing->second.lease_expiry_unix_ms =
                std::max(existing->second.lease_expiry_unix_ms,
                         launch.allocation().lease().expires_at_unix_ms());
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
            const std::int64_t now = options_.unix_now_ms();
            std::vector<std::pair<std::string, pid_t>> running;
            for (auto &[allocation_id, process] : processes_) {
                if (process.running &&
                    process.termination_reason == TerminationReason::kNone &&
                    now >= process.lease_expiry_unix_ms) {
                    process.termination_reason = TerminationReason::kLeaseExpired;
                    std::string isolation_error;
                    (void)process.isolation->Kill(&isolation_error);
                    SignalProcessGroup(process.pid, SIGKILL);
                }
                if (process.running) {
                    running.emplace_back(allocation_id, process.pid);
                }
            }
            lock.unlock();

            std::vector<std::pair<std::string, int>> exited;
            for (const auto &[allocation_id, pid] : running) {
                int status = 0;
                const pid_t result = waitpid(pid, &status, WNOHANG);
                if (result < 0 && errno == ECHILD) {
                    status = 1 << 8;
                }
                if (result == pid || (result < 0 && errno == ECHILD)) {
                    exited.emplace_back(allocation_id, status);
                }
            }

            lock.lock();
            for (const auto &[allocation_id, status] : exited) {
                const auto process = processes_.find(allocation_id);
                if (process == processes_.end() || !process->second.running) {
                    continue;
                }
                process->second.running = false;
                process->second.wait_status = status;
            }

            bool newly_finished = false;
            for (auto &[allocation_id, process] : processes_) {
                (void)allocation_id;
                if (process.running || process.finished) {
                    continue;
                }
                const TaskIsolationCleanupResult cleanup =
                    process.isolation->Cleanup();
                if (cleanup.state == TaskIsolationCleanupState::kRetry) {
                    continue;
                }
                ProcessExitEvent event =
                    MakeExitEvent(process, process.wait_status);
                if (cleanup.state == TaskIsolationCleanupState::kFailed) {
                    process.isolation_error = cleanup.error;
                    if (process.termination_reason ==
                        TerminationReason::kCancellation) {
                        process.finished = true;
                        newly_finished = true;
                        continue;
                    }
                    event.kind = ProcessExitKind::kFailed;
                    event.message = "task isolation cleanup failed: " +
                                    process.isolation_error;
                }
                process.finished = true;
                pending_exit_events_.push_back(std::move(event));
                newly_finished = true;
            }
            if (newly_finished) {
                exited_.notify_all();
            }
            const ProcessExitObserver observer = options_.exit_observer;
            const std::vector<ProcessExitEvent> events(
                pending_exit_events_.begin(), pending_exit_events_.end());
            lock.unlock();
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
    std::deque<ProcessExitEvent> pending_exit_events_;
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

} // namespace drex::agent
