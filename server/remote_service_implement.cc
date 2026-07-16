#include "remote_service_implement.h"

#include "server_logging.h"
#include "task_executor.h"
#include "task_runtime_control.h"
#include "workspace_manager.h"

#include <brpc/closure_guard.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <signal.h>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <vector>

namespace fs = std::filesystem;

namespace {

struct TaskSession {
    remote_service::TaskConfig config;
    ResolvedTaskPaths paths;
    remote_service::TaskStatus status = remote_service::kRunning;
    std::string message;
    std::string logs;
    remote_service::TaskResult result;
    fs::path current_file_path;
    std::shared_ptr<std::mutex> upload_mu = std::make_shared<std::mutex>();
    std::chrono::steady_clock::time_point updated_at = std::chrono::steady_clock::now();
    bool upload_ready = false;
    bool started = false;
    bool cleanup_done = false;
};

struct WorkspaceCleanupTarget {
    std::string workspace_subdir;
    std::string output_subdir;
    std::shared_ptr<std::mutex> upload_mu;
};

std::mutex g_task_mu;
std::unordered_map<std::string, TaskSession> g_tasks;
std::once_flag g_task_reaper_once;
constexpr auto kCompletedTaskTtl = std::chrono::minutes(30);
constexpr auto kPreparedTaskTtl = std::chrono::minutes(30);
constexpr auto kTaskReaperInterval = std::chrono::minutes(5);

void SetStatus(remote_service::Status *status, int errcode, const std::string &message) {
    status->set_errcode(errcode);
    status->set_errmsg(message);
}

void SetOk(remote_service::Status *status) {
    SetStatus(status, 0, "OK");
}

void RemoveWorkspaceTree(const fs::path &workspace_root, const std::string &workspace_subdir, const std::string &output_subdir) {
    std::error_code ec;
    if (!workspace_subdir.empty()) {
        fs::remove_all((workspace_root / workspace_subdir).lexically_normal(), ec);
    }
    if (!output_subdir.empty() && output_subdir != workspace_subdir) {
        fs::remove_all((workspace_root / output_subdir).lexically_normal(), ec);
    }
}

bool ResolveRootOrRespond(remote_service::Status *status, fs::path *workspace_root) {
    WorkspaceStatus root_status = ResolveServerWorkspaceRoot(workspace_root);
    if (!root_status.ok) {
        SetStatus(status, 1, root_status.message);
        return false;
    }
    return true;
}

void RemoveWorkspaceTrees(const fs::path &workspace_root, const std::vector<WorkspaceCleanupTarget> &targets) {
    for (const auto &target : targets) {
        if (target.upload_mu != nullptr) {
            std::lock_guard<std::mutex> upload_guard(*target.upload_mu);
            RemoveWorkspaceTree(workspace_root, target.workspace_subdir, target.output_subdir);
            continue;
        }
        RemoveWorkspaceTree(workspace_root, target.workspace_subdir, target.output_subdir);
    }
}

std::vector<WorkspaceCleanupTarget> PruneExpiredTasksLocked() {
    std::vector<WorkspaceCleanupTarget> cleanup_targets;
    const auto now = std::chrono::steady_clock::now();
    for (auto it = g_tasks.begin(); it != g_tasks.end();) {
        const bool expired_completed = it->second.status != remote_service::kRunning && now - it->second.updated_at > kCompletedTaskTtl;
        const bool expired_prepared = it->second.status == remote_service::kRunning && !it->second.started &&
                                      now - it->second.updated_at > kPreparedTaskTtl;
        if (expired_completed || expired_prepared) {
            if (expired_prepared) {
                cleanup_targets.push_back(
                    {it->second.paths.workspace_subdir, it->second.paths.output_subdir, it->second.upload_mu});
            }
            it = g_tasks.erase(it);
        } else {
            ++it;
        }
    }
    return cleanup_targets;
}

void PruneExpiredTasksBestEffort() {
    fs::path workspace_root;
    if (!ResolveServerWorkspaceRoot(&workspace_root).ok) {
        return;
    }
    std::vector<WorkspaceCleanupTarget> cleanup_targets;
    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        cleanup_targets = PruneExpiredTasksLocked();
    }
    RemoveWorkspaceTrees(workspace_root, cleanup_targets);
}

void EnsureTaskReaperStarted() {
    std::call_once(g_task_reaper_once, []() {
        std::thread([]() {
            for (;;) {
                std::this_thread::sleep_for(kTaskReaperInterval);
                PruneExpiredTasksBestEffort();
            }
        }).detach();
    });
}

bool WriteChunk(const fs::path &workspace_path, const remote_service::TaskFileChunk &chunk, fs::path *current_file_path, std::string *error) {
    if (!chunk.has_relative_path() || chunk.relative_path().empty()) {
        *error = "File chunk missing relative path";
        return false;
    }

    const fs::path target_path = LexicallyNormalized(workspace_path, chunk.relative_path());
    if (!IsSubPath(workspace_path, target_path)) {
        *error = "File path escapes uploaded workspace";
        return false;
    }

    std::ios_base::openmode mode = std::ios::binary | std::ios::out;
    if (chunk.file_start() || *current_file_path != target_path) {
        mode |= std::ios::trunc;
        *current_file_path = target_path;
    } else {
        mode |= std::ios::app;
    }

    std::error_code ec;
    fs::create_directories(target_path.parent_path(), ec);
    if (ec) {
        *error = "Failed to prepare workspace directory: " + ec.message();
        return false;
    }

    std::ofstream outfile(target_path, mode);
    if (!outfile.is_open()) {
        *error = "Failed to open file for writing";
        return false;
    }
    if (!chunk.data().empty()) {
        outfile.write(chunk.data().data(), static_cast<std::streamsize>(chunk.data().size()));
    }
    if (!outfile.good()) {
        *error = "Failed to write file chunk";
        return false;
    }
    if (chunk.file_end()) {
        current_file_path->clear();
    }
    return true;
}

} // namespace

void RemoteServiceImplement::prepare_task(google::protobuf::RpcController *controller, const remote_service::PrepareTaskRequest *request,
                                          remote_service::PrepareTaskResponse *response, google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    EnsureTaskReaperStarted();

    fs::path workspace_root;
    if (!ResolveRootOrRespond(response->mutable_status(), &workspace_root)) {
        return;
    }

    if (request == nullptr || !request->has_config()) {
        SetStatus(response->mutable_status(), 1, "missing task config");
        return;
    }

    ResolvedTaskPaths paths;
    WorkspaceStatus path_status = ResolveTaskPaths(workspace_root, request->config(), &paths);
    if (!path_status.ok) {
        SetStatus(response->mutable_status(), 1, path_status.message);
        return;
    }

    remote_service::TaskConfig config = request->config();
    config.set_workspace_subdir(paths.workspace_subdir);
    config.set_output_subdir(paths.output_subdir);

    PruneExpiredTasksBestEffort();

    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto existing = g_tasks.find(paths.workspace_subdir);
        if (existing != g_tasks.end()) {
            if (existing->second.status == remote_service::kRunning) {
                SetStatus(response->mutable_status(), 1, "workspace_subdir is currently occupied, choose a unique subdirectory");
                return;
            }
            g_tasks.erase(existing);
        }
        TaskSession session;
        session.config = config;
        session.paths = paths;
        session.status = remote_service::kRunning;
        session.message = "prepared";
        session.updated_at = std::chrono::steady_clock::now();
        g_tasks[paths.workspace_subdir] = std::move(session);
    }

    std::error_code remove_ec;
    fs::remove_all(paths.workspace_path, remove_ec);
    if (remove_ec) {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(paths.workspace_subdir);
        if (it != g_tasks.end() && !it->second.started) {
            g_tasks.erase(it);
        }
        SetStatus(response->mutable_status(), 1, "failed to remove existing workspace directory: " + remove_ec.message());
        return;
    }

    std::error_code create_ec;
    fs::create_directories(paths.workspace_path, create_ec);
    if (create_ec) {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(paths.workspace_subdir);
        if (it != g_tasks.end() && !it->second.started) {
            g_tasks.erase(it);
        }
        RemoveWorkspaceTree(workspace_root, paths.workspace_subdir, paths.output_subdir);
        SetStatus(response->mutable_status(), 1, "failed to prepare workspace directory: " + create_ec.message());
        return;
    }

    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(paths.workspace_subdir);
        if (it == g_tasks.end() || it->second.started) {
            RemoveWorkspaceTree(workspace_root, paths.workspace_subdir, paths.output_subdir);
            SetStatus(response->mutable_status(), 1, "task state changed while preparing workspace");
            return;
        }
        it->second.upload_ready = true;
        it->second.updated_at = std::chrono::steady_clock::now();
    }

    response->set_workspace_subdir(paths.workspace_subdir);
    response->set_output_subdir(paths.output_subdir);
    SetOk(response->mutable_status());
}

void RemoteServiceImplement::upload_file_chunk(google::protobuf::RpcController *controller, const remote_service::UploadFileChunkRequest *request,
                                               remote_service::UploadFileChunkResponse *response, google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    EnsureTaskReaperStarted();

    if (request == nullptr || !request->has_workspace_subdir() || !request->has_file_chunk()) {
        SetStatus(response->mutable_status(), 1, "missing workspace_subdir or file_chunk");
        return;
    }

    std::shared_ptr<std::mutex> upload_mu;
    fs::path workspace_path;
    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it == g_tasks.end()) {
            SetStatus(response->mutable_status(), 1, "task is not prepared");
            return;
        }
        if (it->second.started) {
            SetStatus(response->mutable_status(), 1, "task has already started");
            return;
        }
        if (!it->second.upload_ready) {
            SetStatus(response->mutable_status(), 1, "task workspace is not ready for upload");
            return;
        }
        upload_mu = it->second.upload_mu;
        workspace_path = it->second.paths.workspace_path;
    }

    std::lock_guard<std::mutex> upload_guard(*upload_mu);
    fs::path current_file_path;
    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it == g_tasks.end()) {
            SetStatus(response->mutable_status(), 1, "task is not prepared");
            return;
        }
        if (it->second.started) {
            SetStatus(response->mutable_status(), 1, "task has already started");
            return;
        }
        if (!it->second.upload_ready) {
            SetStatus(response->mutable_status(), 1, "task workspace is not ready for upload");
            return;
        }
        workspace_path = it->second.paths.workspace_path;
        current_file_path = it->second.current_file_path;
    }

    std::string error;
    if (!WriteChunk(workspace_path, request->file_chunk(), &current_file_path, &error)) {
        SetStatus(response->mutable_status(), 1, error);
        return;
    }

    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it == g_tasks.end()) {
            SetStatus(response->mutable_status(), 1, "task is not prepared");
            return;
        }
        if (it->second.started) {
            SetStatus(response->mutable_status(), 1, "task has already started");
            return;
        }
        it->second.current_file_path = current_file_path;
        it->second.updated_at = std::chrono::steady_clock::now();
    }
    SetOk(response->mutable_status());
}

void RemoteServiceImplement::start_task(google::protobuf::RpcController *controller, const remote_service::StartTaskRequest *request,
                                        remote_service::StartTaskResponse *response, google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    EnsureTaskReaperStarted();

    if (request == nullptr || !request->has_workspace_subdir()) {
        SetStatus(response->mutable_status(), 1, "missing workspace_subdir");
        return;
    }

    remote_service::TaskConfig config;
    ResolvedTaskPaths paths;
    std::shared_ptr<std::mutex> upload_mu;
    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it == g_tasks.end()) {
            SetStatus(response->mutable_status(), 1, "task is not prepared");
            return;
        }
        if (it->second.started) {
            SetStatus(response->mutable_status(), 1, "task has already started");
            return;
        }
        if (!it->second.upload_ready) {
            SetStatus(response->mutable_status(), 1, "task workspace is not ready for execution");
            return;
        }
        upload_mu = it->second.upload_mu;
    }

    std::lock_guard<std::mutex> upload_guard(*upload_mu);
    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it == g_tasks.end()) {
            SetStatus(response->mutable_status(), 1, "task is not prepared");
            return;
        }
        if (it->second.started) {
            SetStatus(response->mutable_status(), 1, "task has already started");
            return;
        }
        if (!it->second.upload_ready) {
            SetStatus(response->mutable_status(), 1, "task workspace is not ready for execution");
            return;
        }
        it->second.started = true;
        it->second.status = remote_service::kRunning;
        it->second.message = "Task is running.";
        it->second.logs.clear();
        it->second.result.Clear();
        it->second.result.set_status(remote_service::kRunning);
        it->second.result.set_message(it->second.message);
        it->second.updated_at = std::chrono::steady_clock::now();
        config = it->second.config;
        paths = it->second.paths;
    }

    fs::path workspace_root;
    if (!ResolveRootOrRespond(response->mutable_status(), &workspace_root)) {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it != g_tasks.end()) {
            it->second.started = false;
            it->second.message = "prepared";
        }
        return;
    }

    const std::string workspace_subdir = paths.workspace_subdir;
    std::thread([workspace_subdir, config, workspace_root]() {
        TaskExecutor executor(config, workspace_root, [workspace_subdir](const std::string &chunk) {
            std::lock_guard<std::mutex> guard(g_task_mu);
            auto it = g_tasks.find(workspace_subdir);
            if (it != g_tasks.end()) {
                it->second.logs.append(chunk);
                it->second.updated_at = std::chrono::steady_clock::now();
            }
        });

        remote_service::TaskResult result;
        TaskExecutor::Status exec_status = executor.Execute(&result);

        WorkspaceCleanupTarget cleanup_target;
        {
            std::lock_guard<std::mutex> guard(g_task_mu);
            auto it = g_tasks.find(workspace_subdir);
            if (it == g_tasks.end()) {
                return;
            }
            if (!exec_status.ok) {
                result.set_status(remote_service::kFailed);
                result.set_message(exec_status.message);
            }
            result.set_terminal_output(it->second.logs);
            it->second.status = result.status();
            it->second.message = result.message();
            it->second.result = result;
            it->second.updated_at = std::chrono::steady_clock::now();
            if (it->second.cleanup_done) {
                return;
            }
            it->second.cleanup_done = true;
            cleanup_target = {it->second.paths.workspace_subdir, it->second.paths.output_subdir, nullptr};
        }
        RemoveWorkspaceTree(workspace_root, cleanup_target.workspace_subdir, cleanup_target.output_subdir);
    }).detach();

    SetOk(response->mutable_status());
    response->mutable_result()->set_status(remote_service::kRunning);
    response->mutable_result()->set_message("Task started.");
}

void RemoteServiceImplement::fetch_task_logs(google::protobuf::RpcController *controller, const remote_service::FetchTaskLogsRequest *request,
                                             remote_service::FetchTaskLogsResponse *response, google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    EnsureTaskReaperStarted();
    if (request == nullptr || !request->has_workspace_subdir()) {
        SetStatus(response->mutable_status(), 1, "missing workspace_subdir");
        return;
    }
    PruneExpiredTasksBestEffort();
    std::lock_guard<std::mutex> guard(g_task_mu);
    auto it = g_tasks.find(request->workspace_subdir());
    if (it == g_tasks.end()) {
        SetStatus(response->mutable_status(), 1, "task logs are not available");
        return;
    }
    const int64_t offset = std::max<int64_t>(0, request->offset());
    const int32_t max_bytes = std::max<int32_t>(1, request->max_bytes());
    if (offset < static_cast<int64_t>(it->second.logs.size())) {
        response->set_data(it->second.logs.substr(static_cast<size_t>(offset), static_cast<size_t>(max_bytes)));
    }
    response->set_next_offset(offset + response->data().size());
    response->set_finished(it->second.status != remote_service::kRunning &&
                           response->next_offset() >= static_cast<int64_t>(it->second.logs.size()));
    it->second.updated_at = std::chrono::steady_clock::now();
    SetOk(response->mutable_status());
}

void RemoteServiceImplement::query_task_status(google::protobuf::RpcController *controller, const remote_service::QueryTaskStatusRequest *request,
                                               remote_service::QueryTaskStatusResponse *response, google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    EnsureTaskReaperStarted();
    if (request == nullptr || !request->has_workspace_subdir()) {
        SetStatus(response->mutable_status(), 1, "missing workspace_subdir");
        return;
    }
    PruneExpiredTasksBestEffort();
    std::lock_guard<std::mutex> guard(g_task_mu);
    auto it = g_tasks.find(request->workspace_subdir());
    if (it == g_tasks.end()) {
        SetStatus(response->mutable_status(), 1, "task not found");
        return;
    }
    response->set_task_status(it->second.status);
    response->set_message(it->second.message);
    it->second.updated_at = std::chrono::steady_clock::now();
    if (it->second.status != remote_service::kRunning) {
        *response->mutable_result() = it->second.result;
    } else {
        response->mutable_result()->set_status(it->second.status);
        response->mutable_result()->set_message(it->second.message);
        response->mutable_result()->set_terminal_output(it->second.logs);
    }
    SetOk(response->mutable_status());
}

void RemoteServiceImplement::update_utilization(google::protobuf::RpcController *controller, const remote_service::UpdateUtilizationRequest *request,
                                                remote_service::UpdateUtilizationResponse *response, google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    EnsureTaskReaperStarted();
    if (request == nullptr || !request->has_workspace_subdir()) {
        SetStatus(response->mutable_status(), 1, "missing workspace_subdir");
        return;
    }

    const UtilizationUpdateResult result = UpdateTaskProcessUtilization(request->workspace_subdir(), request->utilization());
    for (pid_t pid : result.pids) {
        response->add_pids(static_cast<int>(pid));
    }
    if (!result.success) {
        SetStatus(response->mutable_status(), 1, result.message);
        return;
    }

    std::string runtime_file_error;
    const bool runtime_file_updated = WriteRuntimeUtilizationFile(request->workspace_subdir(), request->utilization(), &runtime_file_error);
    if (!runtime_file_updated) {
        SetStatus(response->mutable_status(), 1, runtime_file_error);
        return;
    }
    SetOk(response->mutable_status());
}

void RemoteServiceImplement::cancel_task(google::protobuf::RpcController *controller, const remote_service::CancelTaskRequest *request,
                                         remote_service::CancelTaskResponse *response, google::protobuf::Closure *done) {
    (void)controller;
    brpc::ClosureGuard done_guard(done);
    EnsureTaskReaperStarted();
    if (request == nullptr || !request->has_workspace_subdir()) {
        SetStatus(response->mutable_status(), 1, "missing workspace_subdir");
        return;
    }
    fs::path workspace_root;
    if (!ResolveRootOrRespond(response->mutable_status(), &workspace_root)) {
        return;
    }
    std::shared_ptr<std::mutex> upload_mu;
    ResolvedTaskPaths cleanup_paths;
    bool cleanup_unstarted = false;
    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it == g_tasks.end()) {
            SetStatus(response->mutable_status(), 1, "task not found");
            return;
        }
        if (!it->second.started) {
            upload_mu = it->second.upload_mu;
            cleanup_paths = it->second.paths;
            cleanup_unstarted = true;
        } else if (it->second.status != remote_service::kRunning) {
            SetOk(response->mutable_status());
            return;
        } else {
            it->second.message = "Cancellation requested.";
            it->second.updated_at = std::chrono::steady_clock::now();
        }
    }

    if (cleanup_unstarted) {
        std::lock_guard<std::mutex> upload_guard(*upload_mu);
        {
            std::lock_guard<std::mutex> guard(g_task_mu);
            auto it = g_tasks.find(request->workspace_subdir());
            if (it == g_tasks.end()) {
                SetStatus(response->mutable_status(), 1, "task not found");
                return;
            }
            if (it->second.started) {
                SetStatus(response->mutable_status(), 1, "task has already started");
                return;
            }
            cleanup_paths = it->second.paths;
            g_tasks.erase(it);
        }
        RemoveWorkspaceTree(workspace_root, cleanup_paths.workspace_subdir, cleanup_paths.output_subdir);
        SetOk(response->mutable_status());
        return;
    }

    {
        std::lock_guard<std::mutex> guard(g_task_mu);
        auto it = g_tasks.find(request->workspace_subdir());
        if (it == g_tasks.end()) {
            SetStatus(response->mutable_status(), 1, "task not found");
            return;
        }
        if (it->second.status != remote_service::kRunning) {
            SetOk(response->mutable_status());
            return;
        }
    }

    const TaskSignalResult result = SignalTaskProcessGroup(request->workspace_subdir(), SIGTERM);
    if (!result.success) {
        SetStatus(response->mutable_status(), 1, result.message);
        return;
    }
    std::thread([pgid = result.pgid]() { KillRemainingTaskProcessGroup(pgid); }).detach();
    SetOk(response->mutable_status());
}
