#include "agent/task_result_outbox.h"

#include "common/control_limits.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

namespace api = ::drex::control::v1;
using namespace std::chrono_literals;
using drex::agent::AgentHeartbeat;
using drex::agent::ControllerCallResult;
using drex::agent::ControllerClient;
using drex::agent::DurableTaskResultOutbox;
using drex::agent::NodeCommandAcknowledgement;
using drex::agent::NodeCommandPollRequest;
using drex::agent::NodeCommandPollResult;
using drex::agent::ProcessExitEvent;
using drex::agent::ProcessExitKind;
using drex::agent::TaskResultOutboxOptions;
using drex::agent::TaskStateReport;
using drex::resource::NodeDescriptor;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool EndsWith(std::string_view value, std::string_view suffix) {
    return value.size() >= suffix.size() &&
           value.substr(value.size() - suffix.size()) == suffix;
}

class RecordingControllerClient final : public ControllerClient {
  public:
    explicit RecordingControllerClient(ControllerCallResult report_result)
        : report_results_({std::move(report_result)}) {}

    explicit RecordingControllerClient(
        std::deque<ControllerCallResult> report_results)
        : report_results_(std::move(report_results)) {}

    ControllerCallResult RegisterNode(const NodeDescriptor &, const std::string &,
                                      std::uint64_t,
                                      const drex::agent::AgentAdmissionStatus &) override {
        return ControllerCallResult::Success();
    }

    ControllerCallResult Heartbeat(const AgentHeartbeat &) override {
        return ControllerCallResult::Success();
    }

    NodeCommandPollResult PollNodeCommands(
        const NodeCommandPollRequest &) override {
        return {ControllerCallResult::Success(), {}};
    }

    ControllerCallResult AckNodeCommand(
        const NodeCommandAcknowledgement &) override {
        return ControllerCallResult::Success();
    }

    ControllerCallResult ReportTaskState(
        const TaskStateReport &report) override {
        ControllerCallResult result;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            reports_.push_back(report);
            result = report_results_.empty()
                         ? ControllerCallResult::Success()
                         : report_results_.front();
            if (report_results_.size() > 1) {
                report_results_.pop_front();
            }
        }
        wakeup_.notify_all();
        return result;
    }

    drex::agent::LeaseRenewalResult RenewLease(
        const drex::agent::LeaseRenewalRequest &) override {
        return {ControllerCallResult::Success(), 1, 30s};
    }

    bool WaitForReports(std::size_t count) {
        std::unique_lock<std::mutex> lock(mutex_);
        return wakeup_.wait_for(lock, 2s,
                                [&]() { return reports_.size() >= count; });
    }

    [[nodiscard]] std::vector<TaskStateReport> Reports() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return reports_;
    }

  private:
    mutable std::mutex mutex_;
    std::condition_variable wakeup_;
    std::deque<ControllerCallResult> report_results_;
    std::vector<TaskStateReport> reports_;
};

ProcessExitEvent MakeExit(std::string task_id, std::string allocation_id,
                          std::uint64_t generation, ProcessExitKind kind) {
    ProcessExitEvent event;
    event.task_id = std::move(task_id);
    event.allocation_id = std::move(allocation_id);
    event.lease_generation = generation;
    event.kind = kind;
    event.exit_code = kind == ProcessExitKind::kSucceeded ? 0 : -1;
    event.signal = kind == ProcessExitKind::kSucceeded ? 0 : 9;
    event.message = "test process exited";
    return event;
}

bool WaitForPending(DurableTaskResultOutbox *outbox, std::size_t count) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (std::chrono::steady_clock::now() < deadline) {
        if (outbox->Snapshot().pending_results == count) {
            return true;
        }
        std::this_thread::sleep_for(5ms);
    }
    return outbox->Snapshot().pending_results == count;
}

std::size_t PendingFiles(const std::filesystem::path &directory) {
    std::size_t count = 0;
    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
        const std::string name = entry.path().filename().string();
        if (name.size() >= 14 && name.compare(0, 6, "event-") == 0 &&
            name.compare(name.size() - 8, 8, ".pending") == 0) {
            ++count;
        }
    }
    return count;
}

std::size_t RejectedFiles(const std::filesystem::path &directory) {
    std::size_t count = 0;
    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
        const std::string name = entry.path().filename().string();
        if (name.size() >= 15 && name.compare(0, 6, "event-") == 0 &&
            name.compare(name.size() - 9, 9, ".rejected") == 0) {
            ++count;
        }
    }
    return count;
}

bool TestDurableRetryAndRecovery() {
    char directory_template[] = "/tmp/drex-task-outbox.XXXXXX";
    char *created_directory = mkdtemp(directory_template);
    if (!Expect(created_directory != nullptr,
                "outbox test directory should be created")) {
        return false;
    }
    const std::filesystem::path directory(created_directory);
    TaskResultOutboxOptions options;
    options.state_directory = directory;
    options.retry_interval = 10ms;

    bool ok = true;
    RecordingControllerClient unavailable(
        ControllerCallResult::Failure(111, "Controller unavailable"));
    {
        DurableTaskResultOutbox outbox(unavailable, options);
        ok &= Expect(outbox.Start(), "outbox should start with an empty directory");

        RecordingControllerClient other_client(ControllerCallResult::Success());
        DurableTaskResultOutbox competing(other_client, options);
        ok &= Expect(!competing.Start(),
                     "a second process must not own the same outbox directory");

        std::string enqueue_error;
        ok &= Expect(outbox.Enqueue(MakeExit("task-success", "allocation-1", 1,
                                             ProcessExitKind::kSucceeded),
                                    &enqueue_error),
                     "successful process result should be durable: " +
                         enqueue_error);
        ok &= Expect(unavailable.WaitForReports(1),
                     "outbox should attempt delivery while Controller is unavailable");
        ok &= Expect(outbox.Snapshot().pending_results == 1,
                     "failed delivery must remain pending");
        outbox.Stop();
    }
    ok &= Expect(PendingFiles(directory) == 1,
                 "pending result must survive outbox shutdown");

    RecordingControllerClient recovered(ControllerCallResult::Success());
    {
        DurableTaskResultOutbox outbox(recovered, options);
        ok &= Expect(outbox.Start(), "outbox should reload durable results");
        ok &= Expect(recovered.WaitForReports(1) && WaitForPending(&outbox, 0),
                     "recovered outbox should deliver and remove the saved result");

        ok &= Expect(outbox.Enqueue(MakeExit("task-expired", "allocation-2", 2,
                                             ProcessExitKind::kLeaseExpired)),
                     "lease-expiry result should be accepted");
        ok &= Expect(outbox.Enqueue(MakeExit("task-shutdown", "allocation-3", 3,
                                             ProcessExitKind::kAgentShutdown)),
                     "Agent-shutdown result should be accepted");
        ok &= Expect(recovered.WaitForReports(3) && WaitForPending(&outbox, 0),
                     "all terminal results should be acknowledged");
        outbox.Stop();
    }

    const auto reports = recovered.Reports();
    ok &= Expect(reports.size() == 3 &&
                     reports[0].state == api::TASK_STATE_SUCCEEDED &&
                     reports[1].state == api::TASK_STATE_EXPIRED &&
                     reports[2].state == api::TASK_STATE_FAILED,
                 "process exit kinds should map to stable Controller terminal states");
    ok &= Expect(PendingFiles(directory) == 0,
                 "acknowledged results should be removed from disk");

    std::error_code cleanup_error;
    std::filesystem::remove_all(directory, cleanup_error);
    ok &= Expect(!cleanup_error, "outbox test directory should be removable");
    return ok;
}

bool TestPermanentFailureDoesNotBlockLaterResults() {
    char directory_template[] = "/tmp/drex-task-outbox-rejected.XXXXXX";
    char *created_directory = mkdtemp(directory_template);
    if (!Expect(created_directory != nullptr,
                "rejected outbox test directory should be created")) {
        return false;
    }
    const std::filesystem::path directory(created_directory);
    TaskResultOutboxOptions options;
    options.state_directory = directory;
    options.retry_interval = 10ms;

    bool ok = true;
    RecordingControllerClient controller(
        std::deque<ControllerCallResult>{
            ControllerCallResult::Failure(api::ERROR_CODE_NOT_FOUND,
                                          "task was lost after Controller restart"),
            ControllerCallResult::Success()});
    {
        DurableTaskResultOutbox outbox(controller, options);
        ok &= Expect(outbox.Start(), "permanent-error outbox should start");
        ok &= Expect(outbox.Enqueue(MakeExit(
                         "lost-task", "allocation-lost", 7,
                         ProcessExitKind::kSucceeded)),
                     "lost task result should be persisted");
        ok &= Expect(outbox.Enqueue(MakeExit(
                         "later-task", "allocation-later", 8,
                         ProcessExitKind::kSucceeded)),
                     "later task result should be persisted");
        ok &= Expect(controller.WaitForReports(2) && WaitForPending(&outbox, 0),
                     "permanent error must not block a later result");
        const auto snapshot = outbox.Snapshot();
        ok &= Expect(!snapshot.healthy && snapshot.rejected_results == 1 &&
                         snapshot.pending_results == 0,
                     "quarantined result should make outbox health observable");
        outbox.Stop();
    }
    ok &= Expect(PendingFiles(directory) == 0 && RejectedFiles(directory) == 1,
                 "permanent error should retain one durable rejected record");

    RecordingControllerClient restarted(ControllerCallResult::Success());
    {
        DurableTaskResultOutbox outbox(restarted, options);
        ok &= Expect(outbox.Start(), "outbox should restart with rejected history");
        const auto snapshot = outbox.Snapshot();
        ok &= Expect(!snapshot.healthy && snapshot.rejected_results == 1,
                     "rejected health must survive Agent restart");
        outbox.Stop();
    }

    std::error_code cleanup_error;
    std::filesystem::remove_all(directory, cleanup_error);
    ok &= Expect(!cleanup_error,
                 "rejected outbox test directory should be removable");
    return ok;
}

bool TestRetryLaterRemainsPending() {
    char directory_template[] = "/tmp/drex-task-outbox-retry.XXXXXX";
    char *created_directory = mkdtemp(directory_template);
    if (!Expect(created_directory != nullptr,
                "retry-later outbox directory should be created")) {
        return false;
    }
    const std::filesystem::path directory(created_directory);
    TaskResultOutboxOptions options;
    options.state_directory = directory;
    options.retry_interval = 10ms;
    RecordingControllerClient controller(
        std::deque<ControllerCallResult>{
            ControllerCallResult::Failure(api::ERROR_CODE_RETRY_LATER,
                                          "Controller deadline is not reached"),
            ControllerCallResult::Success()});

    bool ok = true;
    {
        DurableTaskResultOutbox outbox(controller, options);
        ok &= Expect(outbox.Start(), "retry-later outbox should start");
        ok &= Expect(outbox.Enqueue(MakeExit(
                         "skewed-expiry", "allocation-skewed", 9,
                         ProcessExitKind::kLeaseExpired)),
                     "early expiry result should be persisted");
        ok &= Expect(controller.WaitForReports(2) && WaitForPending(&outbox, 0),
                     "retry-later result should eventually be acknowledged");
        const auto snapshot = outbox.Snapshot();
        ok &= Expect(snapshot.healthy && snapshot.rejected_results == 0,
                     "clock-skew retry must not quarantine the Agent result");
        outbox.Stop();
    }
    std::error_code cleanup_error;
    std::filesystem::remove_all(directory, cleanup_error);
    return ok && Expect(!cleanup_error,
                        "retry-later outbox directory should be removable");
}

bool TestProcessDiagnosticIsBoundedBeforePersistence() {
    char directory_template[] = "/tmp/drex-task-outbox-diagnostic.XXXXXX";
    char *created_directory = mkdtemp(directory_template);
    if (!Expect(created_directory != nullptr,
                "diagnostic outbox directory should be created")) {
        return false;
    }
    const std::filesystem::path directory(created_directory);
    TaskResultOutboxOptions options;
    options.state_directory = directory;
    options.retry_interval = 10ms;
    RecordingControllerClient controller(ControllerCallResult::Success());

    bool ok = true;
    {
        DurableTaskResultOutbox outbox(controller, options);
        ok &= Expect(outbox.Start(), "diagnostic outbox should start");
        ProcessExitEvent event = MakeExit(
            "bounded-task", "bounded-allocation", 10,
            ProcessExitKind::kFailed);
        ProcessExitEvent invalid_event = event;
        invalid_event.task_id.assign(
            drex::control_limits::kMaximumStableIdentifierBytes + 1, 't');
        std::string invalid_error;
        ok &= Expect(!outbox.Enqueue(invalid_event, &invalid_error) &&
                         !invalid_error.empty() &&
                         outbox.Snapshot().pending_results == 0,
                     "invalid process identity should be rejected before persistence");
        event.message.assign(
            drex::control_limits::kMaximumDiagnosticBytes + 1'024, 'x');
        ok &= Expect(outbox.Enqueue(event),
                     "oversized process diagnostic should be bounded and persisted");
        ok &= Expect(controller.WaitForReports(1) && WaitForPending(&outbox, 0),
                     "bounded process diagnostic should be delivered");
        outbox.Stop();
    }

    const auto reports = controller.Reports();
    constexpr std::string_view marker = "... [truncated]";
    constexpr std::string_view suffix =
        " [allocation=bounded-allocation, signal=9]";
    ok &= Expect(
        reports.size() == 1 &&
            reports.front().message.size() ==
                drex::control_limits::kMaximumDiagnosticBytes &&
            reports.front().message.find(marker) != std::string::npos &&
            EndsWith(reports.front().message, suffix),
        "delivered process diagnostic should retain its truncation marker and identity suffix");
    ok &= Expect(RejectedFiles(directory) == 0,
                 "locally generated diagnostics must not quarantine results");

    std::error_code cleanup_error;
    std::filesystem::remove_all(directory, cleanup_error);
    return ok && Expect(!cleanup_error,
                        "diagnostic outbox directory should be removable");
}

} // namespace

int main() {
    if (TestDurableRetryAndRecovery() &&
        TestPermanentFailureDoesNotBlockLaterResults() &&
        TestRetryLaterRemainsPending() &&
        TestProcessDiagnosticIsBoundedBeforePersistence()) {
        std::cout << "task_result_outbox_test: PASS\n";
        return 0;
    }
    return 1;
}
