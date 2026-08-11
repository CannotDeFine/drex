#include "agent/task_result_outbox.h"

#include "common/control_limits.h"

#include "drex/control/v1/controller.pb.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace drex::agent {
namespace {

namespace api = ::drex::control::v1;

constexpr std::size_t kMaximumRecordBytes = 1U << 20U;

struct PendingResult {
    std::filesystem::path path;
    TaskStateReport report;
};

bool StartsWith(std::string_view value, std::string_view prefix) {
    return value.size() >= prefix.size() &&
           value.substr(0, prefix.size()) == prefix;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.substr(value.size() - suffix.size()) == suffix;
}

std::string SystemErrorMessage(std::string message, int error) {
    message.append(": ");
    message.append(std::error_code(error, std::generic_category()).message());
    return control_limits::BoundDiagnostic(message);
}

bool IsTerminalReportState(api::TaskState state) {
    return state == api::TASK_STATE_SUCCEEDED ||
           state == api::TASK_STATE_FAILED ||
           state == api::TASK_STATE_CANCELED ||
           state == api::TASK_STATE_EXPIRED;
}

bool IsPermanentApplicationError(int error_code) {
    return error_code == api::ERROR_CODE_INVALID_ARGUMENT ||
           error_code == api::ERROR_CODE_ALREADY_EXISTS ||
           error_code == api::ERROR_CODE_NOT_FOUND ||
           error_code == api::ERROR_CODE_FAILED_PRECONDITION;
}

std::string ExitMessage(const ProcessExitEvent &event) {
    std::string message = event.message;
    if (message.empty()) {
        message = "workload process reached a terminal state";
    }
    std::string suffix = " [allocation=";
    suffix.append(event.allocation_id);
    if (event.exit_code >= 0) {
        suffix.append(", exit_code=");
        suffix.append(std::to_string(event.exit_code));
    }
    if (event.signal > 0) {
        suffix.append(", signal=");
        suffix.append(std::to_string(event.signal));
    }
    suffix.push_back(']');

    const std::size_t message_budget =
        control_limits::kMaximumDiagnosticBytes - suffix.size();
    std::string bounded =
        control_limits::BoundUtf8Bytes(message, message_budget);
    bounded.append(suffix);
    return bounded;
}

std::optional<TaskStateReport> ToTaskStateReport(
    const ProcessExitEvent &event, std::string *error) {
    if (!control_limits::IsStableIdentifier(event.task_id) ||
        !control_limits::IsStableIdentifier(event.allocation_id) ||
        event.lease_generation == 0) {
        *error = "process exit identity is incomplete or exceeds its bound";
        return std::nullopt;
    }

    api::TaskState state = api::TASK_STATE_FAILED;
    switch (event.kind) {
    case ProcessExitKind::kSucceeded:
        state = api::TASK_STATE_SUCCEEDED;
        break;
    case ProcessExitKind::kFailed:
    case ProcessExitKind::kAgentShutdown:
        state = api::TASK_STATE_FAILED;
        break;
    case ProcessExitKind::kCanceled:
        state = api::TASK_STATE_CANCELED;
        break;
    case ProcessExitKind::kLeaseExpired:
        state = api::TASK_STATE_EXPIRED;
        break;
    }
    return TaskStateReport{event.task_id, event.lease_generation, state,
                           ExitMessage(event)};
}

bool ValidateReport(const TaskStateReport &report, std::string *error) {
    if (!control_limits::IsStableIdentifier(report.task_id) ||
        report.lease_generation == 0 ||
        !IsTerminalReportState(report.state) ||
        !control_limits::IsDiagnostic(report.message)) {
        *error = "outbox record must contain bounded task identity and diagnostic, a terminal state, and an allocation generation";
        return false;
    }
    return true;
}

std::string SerializeReport(const TaskStateReport &report) {
    api::ReportTaskStateRequest request;
    request.set_task_id(report.task_id);
    request.set_lease_generation(report.lease_generation);
    request.set_state(report.state);
    request.set_message(report.message);
    return request.SerializeAsString();
}

std::optional<TaskStateReport> ParseReport(const std::string &payload,
                                           std::string *error) {
    api::ReportTaskStateRequest request;
    if (!request.ParseFromString(payload)) {
        *error = "outbox record is not a valid task-state protobuf";
        return std::nullopt;
    }
    TaskStateReport report{request.task_id(), request.lease_generation(),
                           request.state(), request.message()};
    if (!ValidateReport(report, error)) {
        return std::nullopt;
    }
    return report;
}

bool WriteAll(int descriptor, const std::string &payload, int *error) {
    std::size_t offset = 0;
    while (offset < payload.size()) {
        const ssize_t written =
            write(descriptor, payload.data() + offset, payload.size() - offset);
        if (written > 0) {
            offset += static_cast<std::size_t>(written);
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        *error = written == 0 ? EIO : errno;
        return false;
    }
    return true;
}

int ConfigureTemporaryRecord(int descriptor) {
    if (fcntl(descriptor, F_SETFD, FD_CLOEXEC) != 0) {
        return errno;
    }
    if (fchmod(descriptor, 0600) != 0) {
        return errno;
    }
    return 0;
}

std::optional<std::string> ReadRecord(const std::filesystem::path &path,
                                      std::string *error) {
    const int descriptor =
        open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (descriptor < 0) {
        *error = SystemErrorMessage("failed to open outbox record", errno);
        return std::nullopt;
    }

    struct stat metadata {};
    const int metadata_result = fstat(descriptor, &metadata);
    if (metadata_result != 0 || !S_ISREG(metadata.st_mode) ||
        metadata.st_size <= 0 ||
        static_cast<std::uint64_t>(metadata.st_size) > kMaximumRecordBytes) {
        const int failure = metadata_result != 0 ? errno : EINVAL;
        close(descriptor);
        *error = SystemErrorMessage("outbox record has invalid metadata", failure);
        return std::nullopt;
    }

    std::string payload(static_cast<std::size_t>(metadata.st_size), '\0');
    std::size_t offset = 0;
    while (offset < payload.size()) {
        const ssize_t count =
            read(descriptor, payload.data() + offset, payload.size() - offset);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        const int failure = count == 0 ? EIO : errno;
        close(descriptor);
        *error = SystemErrorMessage("failed to read complete outbox record",
                                    failure);
        return std::nullopt;
    }
    if (close(descriptor) != 0) {
        *error = SystemErrorMessage("failed to close outbox record", errno);
        return std::nullopt;
    }
    return payload;
}

} // namespace

class DurableTaskResultOutbox::Impl {
  public:
    Impl(ControllerClient &controller_client, TaskResultOutboxOptions options)
        : controller_client_(controller_client), options_(std::move(options)) {}

    ~Impl() { Stop(); }

    bool Start() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_) {
            return false;
        }
        last_error_code_ = 0;
        last_error_.clear();
        std::string error;
        if (!InitializeStorage(&error)) {
            last_error_code_ = errno == 0 ? -1 : errno;
            last_error_ = std::move(error);
            CloseStorage();
            return false;
        }
        stop_requested_ = false;
        running_ = true;
        try {
            worker_ = std::thread([this]() { Run(); });
        } catch (const std::system_error &thread_error) {
            running_ = false;
            last_error_code_ = thread_error.code().value();
            last_error_ = thread_error.what();
            CloseStorage();
            return false;
        }
        return true;
    }

    void Stop() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!running_) {
                return;
            }
            stop_requested_ = true;
        }
        wakeup_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        running_ = false;
        CloseStorage();
    }

    bool Enqueue(const ProcessExitEvent &event, std::string *output_error) {
        std::string error;
        const std::optional<TaskStateReport> report =
            ToTaskStateReport(event, &error);
        if (!report.has_value()) {
            AssignError(output_error, error);
            return false;
        }
        if (!ValidateReport(*report, &error)) {
            AssignError(output_error, error);
            return false;
        }
        const std::string payload = SerializeReport(*report);
        if (payload.empty() || payload.size() > kMaximumRecordBytes) {
            error = "serialized task result exceeds the outbox record limit";
            AssignError(output_error, error);
            return false;
        }

        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || directory_descriptor_ < 0) {
            error = "task result outbox is not running";
            AssignError(output_error, error);
            return false;
        }
        std::optional<std::filesystem::path> path = Persist(payload, &error);
        if (!path.has_value()) {
            last_error_code_ = errno == 0 ? -1 : errno;
            last_error_ = error;
            AssignError(output_error, error);
            return false;
        }
        pending_.push_back(PendingResult{std::move(*path), *report});
        wakeup_.notify_all();
        return true;
    }

    TaskResultOutboxSnapshot Snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {running_, rejected_results_ == 0, pending_.size(),
                rejected_results_, last_error_code_, last_error_};
    }

  private:
    static void AssignError(std::string *output, const std::string &error) {
        if (output != nullptr) {
            *output = error;
        }
    }

    bool InitializeStorage(std::string *error) {
        if (options_.state_directory.empty() ||
            !options_.state_directory.is_absolute() ||
            options_.retry_interval <= std::chrono::milliseconds::zero()) {
            *error = "outbox state directory must be absolute and retry interval must be positive";
            errno = EINVAL;
            return false;
        }

        std::error_code filesystem_error;
        std::filesystem::create_directories(options_.state_directory,
                                            filesystem_error);
        if (filesystem_error) {
            *error = "failed to create outbox state directory: " +
                     filesystem_error.message();
            errno = filesystem_error.value();
            return false;
        }
        state_directory_ =
            std::filesystem::canonical(options_.state_directory, filesystem_error);
        if (filesystem_error ||
            !std::filesystem::is_directory(state_directory_, filesystem_error)) {
            *error = "outbox state path is not a directory";
            errno = filesystem_error ? filesystem_error.value() : ENOTDIR;
            return false;
        }

        directory_descriptor_ = open(state_directory_.c_str(),
                                     O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_descriptor_ < 0) {
            *error = SystemErrorMessage("failed to open outbox state directory",
                                        errno);
            return false;
        }
        lock_descriptor_ =
            openat(directory_descriptor_, ".lock",
                   O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (lock_descriptor_ < 0 || flock(lock_descriptor_, LOCK_EX | LOCK_NB) != 0) {
            *error = SystemErrorMessage(
                "outbox state directory is already owned or cannot be locked",
                errno);
            return false;
        }

        pending_.clear();
        rejected_results_ = 0;
        std::vector<std::filesystem::path> paths;
        for (std::filesystem::directory_iterator iterator(state_directory_,
                                                          filesystem_error),
             end;
             !filesystem_error && iterator != end;
             iterator.increment(filesystem_error)) {
            const std::string name = iterator->path().filename().string();
            if (StartsWith(name, "event-") && EndsWith(name, ".pending")) {
                paths.push_back(iterator->path());
            } else if (StartsWith(name, "event-") &&
                       EndsWith(name, ".rejected")) {
                ++rejected_results_;
            }
        }
        if (filesystem_error) {
            *error = "failed to enumerate outbox records: " +
                     filesystem_error.message();
            errno = filesystem_error.value();
            return false;
        }
        std::sort(paths.begin(), paths.end());
        for (const auto &path : paths) {
            std::optional<std::string> payload = ReadRecord(path, error);
            if (!payload.has_value()) {
                errno = EINVAL;
                return false;
            }
            std::optional<TaskStateReport> report = ParseReport(*payload, error);
            if (!report.has_value()) {
                errno = EINVAL;
                return false;
            }
            pending_.push_back(PendingResult{path, std::move(*report)});
        }
        if (rejected_results_ != 0) {
            last_error_code_ = api::ERROR_CODE_FAILED_PRECONDITION;
            last_error_ = "task result outbox contains " +
                          std::to_string(rejected_results_) +
                          " rejected result(s) requiring operator reconciliation";
        }
        return true;
    }

    void CloseStorage() {
        if (lock_descriptor_ >= 0) {
            close(lock_descriptor_);
            lock_descriptor_ = -1;
        }
        if (directory_descriptor_ >= 0) {
            close(directory_descriptor_);
            directory_descriptor_ = -1;
        }
        pending_.clear();
        state_directory_.clear();
    }

    std::optional<std::filesystem::path> Persist(const std::string &payload,
                                                 std::string *error) {
        for (int attempt = 0; attempt < 64; ++attempt) {
            std::string temporary_template =
                (state_directory_ / ".tmp.XXXXXX").string();
            std::vector<char> temporary_name(temporary_template.begin(),
                                             temporary_template.end());
            temporary_name.push_back('\0');
            const int descriptor = mkstemp(temporary_name.data());
            if (descriptor < 0) {
                *error = SystemErrorMessage(
                    "failed to create temporary outbox record", errno);
                return std::nullopt;
            }
            const std::filesystem::path temporary_path(temporary_name.data());
            const std::string suffix =
                temporary_path.filename().string().substr(5);
            const std::filesystem::path final_path =
                state_directory_ / ("event-" + suffix + ".pending");

            int failure = ConfigureTemporaryRecord(descriptor);
            if (failure == 0 && WriteAll(descriptor, payload, &failure) &&
                fsync(descriptor) != 0) {
                failure = errno;
            }
            if (close(descriptor) != 0 && failure == 0) {
                failure = errno;
            }
            if (failure != 0) {
                unlink(temporary_path.c_str());
                *error = SystemErrorMessage("failed to persist outbox record",
                                            failure);
                errno = failure;
                return std::nullopt;
            }
            if (link(temporary_path.c_str(), final_path.c_str()) != 0) {
                const int link_error = errno;
                unlink(temporary_path.c_str());
                if (link_error == EEXIST) {
                    continue;
                }
                *error = SystemErrorMessage("failed to publish outbox record",
                                            link_error);
                errno = link_error;
                return std::nullopt;
            }
            if (fsync(directory_descriptor_) != 0) {
                const int sync_error = errno;
                unlink(temporary_path.c_str());
                *error = SystemErrorMessage(
                    "failed to synchronize published outbox record", sync_error);
                errno = sync_error;
                return std::nullopt;
            }
            (void)unlink(temporary_path.c_str());
            (void)fsync(directory_descriptor_);
            return final_path;
        }
        *error = "failed to allocate a unique outbox record name";
        errno = EEXIST;
        return std::nullopt;
    }

    bool Remove(const std::filesystem::path &path, std::string *error) const {
        if (unlink(path.c_str()) != 0 && errno != ENOENT) {
            *error = SystemErrorMessage("failed to remove acknowledged outbox record",
                                        errno);
            return false;
        }
        if (fsync(directory_descriptor_) != 0) {
            *error = SystemErrorMessage("failed to synchronize outbox removal",
                                        errno);
            return false;
        }
        return true;
    }

    bool Quarantine(const std::filesystem::path &path,
                    std::string *error) const {
        std::filesystem::path rejected = path;
        rejected.replace_extension(".rejected");
        if (rename(path.c_str(), rejected.c_str()) != 0 &&
            !(errno == ENOENT && access(rejected.c_str(), F_OK) == 0)) {
            *error = SystemErrorMessage(
                "failed to quarantine rejected outbox record", errno);
            return false;
        }
        if (fsync(directory_descriptor_) != 0) {
            *error = SystemErrorMessage(
                "failed to synchronize rejected outbox record", errno);
            return false;
        }
        return true;
    }

    void Run() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!stop_requested_) {
            if (pending_.empty()) {
                wakeup_.wait(lock, [this]() {
                    return stop_requested_ || !pending_.empty();
                });
                continue;
            }
            const PendingResult pending = pending_.front();
            lock.unlock();

            ControllerCallResult result;
            try {
                result = controller_client_.ReportTaskState(pending.report);
            } catch (const std::exception &exception) {
                result = ControllerCallResult::Failure(-1, exception.what());
            } catch (...) {
                result = ControllerCallResult::Failure(
                    -1, "Controller client threw an unknown exception");
            }

            lock.lock();
            if (result.ok()) {
                std::string removal_error;
                if (Remove(pending.path, &removal_error)) {
                    pending_.pop_front();
                    if (rejected_results_ == 0) {
                        last_error_code_ = 0;
                        last_error_.clear();
                    }
                    continue;
                }
                last_error_code_ = errno == 0 ? -1 : errno;
                last_error_ = std::move(removal_error);
            } else {
                last_error_code_ = result.error_code;
                last_error_ = std::move(result.message);
                if (IsPermanentApplicationError(result.error_code)) {
                    std::string quarantine_error;
                    if (Quarantine(pending.path, &quarantine_error)) {
                        pending_.pop_front();
                        ++rejected_results_;
                        continue;
                    }
                    last_error_code_ = errno == 0 ? -1 : errno;
                    last_error_ = std::move(quarantine_error);
                }
            }
            wakeup_.wait_for(lock, options_.retry_interval,
                             [this]() { return stop_requested_; });
        }
    }

    ControllerClient &controller_client_;
    TaskResultOutboxOptions options_;
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    std::deque<PendingResult> pending_;
    std::filesystem::path state_directory_;
    int directory_descriptor_{-1};
    int lock_descriptor_{-1};
    std::size_t rejected_results_{0};
    int last_error_code_{0};
    std::string last_error_;
    bool running_{false};
    bool stop_requested_{false};
    std::thread worker_;
};

DurableTaskResultOutbox::DurableTaskResultOutbox(
    ControllerClient &controller_client, TaskResultOutboxOptions options)
    : impl_(std::make_unique<Impl>(controller_client, std::move(options))) {}

DurableTaskResultOutbox::~DurableTaskResultOutbox() = default;

bool DurableTaskResultOutbox::Start() { return impl_->Start(); }

void DurableTaskResultOutbox::Stop() { impl_->Stop(); }

bool DurableTaskResultOutbox::Enqueue(const ProcessExitEvent &event,
                                      std::string *error) {
    return impl_->Enqueue(event, error);
}

TaskResultOutboxSnapshot DurableTaskResultOutbox::Snapshot() const {
    return impl_->Snapshot();
}

} // namespace drex::agent
