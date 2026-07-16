#include "client_api.h"

#include "client_logging.h"

#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <thread>
#include <utility>

#include <sys/time.h>

namespace {

namespace fs = std::filesystem;
constexpr size_t kChunkSize = 1024 * 1024;
constexpr int64_t kLogFetchBytes = 64 * 1024;
constexpr int kCleanupRpcTimeoutMs = 3000;
constexpr int kControlRpcTimeoutMs = 10000;
constexpr int kLogFetchRpcTimeoutMs = 5000;
volatile std::sig_atomic_t g_interrupt_requested = 0;

std::string HumanReadableBytes(int64_t bytes) {
    if (bytes <= 0) {
        return "0 B";
    }
    static const char *kUnits[] = {"B", "KB", "MB", "GB", "TB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit + 1 < (sizeof(kUnits) / sizeof(kUnits[0]))) {
        value /= 1024.0;
        ++unit;
    }
    std::ostringstream oss;
    if (unit == 0) {
        oss << static_cast<int64_t>(value) << ' ' << kUnits[unit];
    } else {
        oss << std::fixed << std::setprecision(1) << value << ' ' << kUnits[unit];
    }
    return oss.str();
}

RpcStatus BrpcCallStatus(const brpc::Controller &cntl, const remote_service::Status &status) {
    if (cntl.Failed()) {
        return RpcStatus{false, cntl.ErrorText()};
    }
    if (status.errcode() != 0) {
        return RpcStatus{false, status.errmsg()};
    }
    return RpcStatus{};
}

void PrintRemoteOutput(const std::string &data) {
    if (!data.empty()) {
        std::cout.write(data.data(), static_cast<std::streamsize>(data.size()));
        std::cout.flush();
    }
}

void HandleClientInterrupt(int) {
    g_interrupt_requested = 1;
}

class ScopedInterruptHandler {
  public:
    ScopedInterruptHandler() {
        g_interrupt_requested = 0;
        struct sigaction action {};
        action.sa_handler = HandleClientInterrupt;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0;
        installed_int_ = sigaction(SIGINT, &action, &old_int_) == 0;
        installed_term_ = sigaction(SIGTERM, &action, &old_term_) == 0;
    }

    ~ScopedInterruptHandler() {
        if (installed_int_) {
            (void)sigaction(SIGINT, &old_int_, nullptr);
        }
        if (installed_term_) {
            (void)sigaction(SIGTERM, &old_term_, nullptr);
        }
    }

    ScopedInterruptHandler(const ScopedInterruptHandler &) = delete;
    ScopedInterruptHandler &operator=(const ScopedInterruptHandler &) = delete;

  private:
    bool installed_int_ = false;
    bool installed_term_ = false;
    struct sigaction old_int_ {};
    struct sigaction old_term_ {};
};

RpcStatus CancelRemoteTask(remote_service::TaskManage_Stub *stub, const std::string &workspace_subdir) {
    if (stub == nullptr || workspace_subdir.empty()) {
        return RpcStatus{};
    }
    remote_service::CancelTaskRequest request;
    remote_service::CancelTaskResponse response;
    request.set_workspace_subdir(workspace_subdir);
    brpc::Controller cntl;
    cntl.set_timeout_ms(kCleanupRpcTimeoutMs);
    stub->cancel_task(&cntl, &request, &response, nullptr);
    return BrpcCallStatus(cntl, response.status());
}

RpcStatus CheckInterrupted() {
    if (g_interrupt_requested == 0) {
        return RpcStatus{};
    }
    return RpcStatus{false, "Client cancelled request."};
}

class RemoteTaskCleanupGuard {
  public:
    RemoteTaskCleanupGuard(remote_service::TaskManage_Stub *stub, std::string workspace_subdir)
        : stub_(stub), workspace_subdir_(std::move(workspace_subdir)) {}

    ~RemoteTaskCleanupGuard() {
        if (active_) {
            RpcStatus status = CancelRemoteTask(stub_, workspace_subdir_);
            if (!status.ok) {
                LogClientWarn("failed to cleanup remote task: " + status.message);
            }
        }
    }

    RemoteTaskCleanupGuard(const RemoteTaskCleanupGuard &) = delete;
    RemoteTaskCleanupGuard &operator=(const RemoteTaskCleanupGuard &) = delete;

    void Dismiss() { active_ = false; }

  private:
    remote_service::TaskManage_Stub *stub_ = nullptr;
    std::string workspace_subdir_;
    bool active_ = true;
};

RpcStatus PollRemoteLogs(remote_service::TaskManage_Stub *stub, const std::string &workspace_subdir, std::string *all_logs) {
    if (all_logs == nullptr) {
        return RpcStatus{false, "Log buffer pointer must not be null."};
    }

    int64_t offset = 0;
    while (true) {
        RpcStatus interrupt_status = CheckInterrupted();
        if (!interrupt_status.ok) {
            return interrupt_status;
        }

        remote_service::FetchTaskLogsRequest request;
        remote_service::FetchTaskLogsResponse response;
        request.set_workspace_subdir(workspace_subdir);
        request.set_offset(offset);
        request.set_max_bytes(kLogFetchBytes);

        brpc::Controller cntl;
        cntl.set_timeout_ms(kLogFetchRpcTimeoutMs);
        stub->fetch_task_logs(&cntl, &request, &response, nullptr);
        RpcStatus status = BrpcCallStatus(cntl, response.status());
        if (!status.ok) {
            return status;
        }

        if (!response.data().empty()) {
            PrintRemoteOutput(response.data());
            all_logs->append(response.data());
        }
        offset = response.next_offset();
        if (response.finished()) {
            return RpcStatus{};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

} // namespace

bool CollectDirectoryFiles(const std::string &root_dir, std::vector<UploadFileSpec> *files) {
    if (files == nullptr) {
        return false;
    }
    files->clear();

    std::error_code ec;
    if (!fs::exists(root_dir, ec) || !fs::is_directory(root_dir, ec)) {
        std::cerr << "Directory does not exist: " << root_dir << std::endl;
        return false;
    }

    fs::path base = fs::canonical(root_dir, ec);
    if (ec) {
        std::cerr << "Failed to canonicalize directory: " << root_dir << std::endl;
        return false;
    }

    fs::recursive_directory_iterator it(base, fs::directory_options::follow_directory_symlink, ec);
    fs::recursive_directory_iterator end;
    if (ec) {
        std::cerr << "Failed to enumerate directory: " << ec.message() << std::endl;
        return false;
    }
    for (; it != end; it.increment(ec)) {
        if (ec) {
            std::cerr << "Skipping unreadable directory entry: " << ec.message() << std::endl;
            ec.clear();
            it.disable_recursion_pending();
            continue;
        }

        const fs::directory_entry &entry = *it;
        if (!entry.is_regular_file(ec)) {
            if (ec) {
                std::cerr << "Skipping unreadable file entry: " << entry.path() << ": " << ec.message() << std::endl;
                ec.clear();
            }
            continue;
        }

        fs::path rel = fs::relative(entry.path(), base, ec);
        if (ec) {
            std::cerr << "Skipping file with unresolved relative path: " << entry.path() << ": " << ec.message() << std::endl;
            ec.clear();
            continue;
        }
        UploadFileSpec spec;
        spec.local_path = entry.path().string();
        spec.relative_path = rel.generic_string();
        files->push_back(std::move(spec));
    }

    if (files->empty()) {
        std::cerr << "No files found under: " << root_dir << std::endl;
        return false;
    }
    return true;
}

bool ComputeUploadStats(const std::vector<UploadFileSpec> &files, UploadStats *stats) {
    if (stats == nullptr) {
        return false;
    }
    stats->file_count = files.size();
    stats->total_bytes = 0;
    for (const auto &file : files) {
        std::error_code ec;
        uintmax_t file_size = fs::file_size(file.local_path, ec);
        if (ec) {
            std::cerr << "Failed to stat file: " << file.local_path << std::endl;
            return false;
        }
        stats->total_bytes += static_cast<int64_t>(file_size);
    }
    return true;
}

RpcStatus ValidateUploadFiles(const std::vector<UploadFileSpec> &files) {
    for (const auto &file : files) {
        std::error_code ec;
        if (!fs::exists(file.local_path, ec) || !fs::is_regular_file(file.local_path, ec)) {
            return RpcStatus{false, "Local file missing or not readable: " + file.local_path};
        }
    }
    return RpcStatus{};
}

RemoteServiceClient::RemoteServiceClient(const std::string &target) {
    brpc::ChannelOptions options;
    options.protocol = "baidu_std";
    options.timeout_ms = kControlRpcTimeoutMs;
    options.max_retry = 0;
    if (channel_.Init(target.c_str(), "", &options) != 0) {
        init_status_ = RpcStatus{false, "failed to initialize bRPC channel: " + target};
        LogClientError(init_status_.message);
    }
}

RpcStatus RemoteServiceClient::TaskSubmit(const std::vector<UploadFileSpec> &files, const std::string &workspace_subdir,
                                          const std::string &command, TaskSubmitReport *report, const UploadStats *upload_stats,
                                          bool enable_pty, const XSchedConfig *xsched_config) {
    if (files.empty()) {
        return RpcStatus{false, "No files specified for upload."};
    }
    if (report == nullptr) {
        return RpcStatus{false, "TaskSubmitReport pointer must not be null."};
    }
    if (command.empty()) {
        return RpcStatus{false, "Command must not be empty."};
    }
    if (!init_status_.ok) {
        return init_status_;
    }

    timeval start, end;
    gettimeofday(&start, nullptr);

    ScopedInterruptHandler interrupt_handler;
    remote_service::TaskManage_Stub stub(&channel_);
    remote_service::PrepareTaskRequest prepare_req;
    remote_service::PrepareTaskResponse prepare_res;
    auto *config = prepare_req.mutable_config();
    config->set_workspace_subdir(workspace_subdir);
    config->set_command(command);
    config->set_output_subdir((fs::path(workspace_subdir) / "output").generic_string());
    config->set_enable_pty(enable_pty);
    if (xsched_config != nullptr && xsched_config->enabled) {
        config->set_xsched_enabled(true);
        config->set_xsched_utilization(xsched_config->xsched_utilization);
    }

    brpc::Controller prepare_cntl;
    prepare_cntl.set_timeout_ms(kControlRpcTimeoutMs);
    stub.prepare_task(&prepare_cntl, &prepare_req, &prepare_res, nullptr);
    RpcStatus status = BrpcCallStatus(prepare_cntl, prepare_res.status());
    if (!status.ok) {
        return status;
    }
    RemoteTaskCleanupGuard cleanup_guard(&stub, prepare_res.workspace_subdir());

    std::vector<char> buffer(kChunkSize);
    int64_t bytes_sent = 0;
    for (const auto &file : files) {
        status = CheckInterrupted();
        if (!status.ok) {
            return status;
        }

        std::ifstream infile(file.local_path, std::ios::binary);
        if (!infile.is_open()) {
            return RpcStatus{false, "Cannot open file: " + file.local_path};
        }

        std::error_code file_size_ec;
        const uintmax_t file_size = fs::file_size(file.local_path, file_size_ec);
        if (file_size_ec) {
            return RpcStatus{false, "Cannot stat file during upload: " + file.local_path + ": " + file_size_ec.message()};
        }

        if (file_size == 0) {
            status = CheckInterrupted();
            if (!status.ok) {
                return status;
            }

            remote_service::UploadFileChunkRequest upload_req;
            remote_service::UploadFileChunkResponse upload_res;
            upload_req.set_workspace_subdir(prepare_res.workspace_subdir());
            auto *chunk = upload_req.mutable_file_chunk();
            chunk->set_relative_path(file.relative_path);
            chunk->set_file_start(true);
            chunk->set_file_end(true);
            chunk->set_file_size(0);

            brpc::Controller upload_cntl;
            upload_cntl.set_timeout_ms(kControlRpcTimeoutMs);
            stub.upload_file_chunk(&upload_cntl, &upload_req, &upload_res, nullptr);
            status = BrpcCallStatus(upload_cntl, upload_res.status());
            if (!status.ok) {
                return status;
            }
            continue;
        }

        bool first_chunk = true;
        while (infile) {
            infile.read(buffer.data(), buffer.size());
            const std::streamsize bytes_read = infile.gcount();
            if (bytes_read <= 0) {
                break;
            }
            status = CheckInterrupted();
            if (!status.ok) {
                return status;
            }

            remote_service::UploadFileChunkRequest upload_req;
            remote_service::UploadFileChunkResponse upload_res;
            upload_req.set_workspace_subdir(prepare_res.workspace_subdir());
            auto *chunk = upload_req.mutable_file_chunk();
            chunk->set_relative_path(file.relative_path);
            chunk->set_data(buffer.data(), bytes_read);
            chunk->set_file_start(first_chunk);
            chunk->set_file_end(infile.eof());

            brpc::Controller upload_cntl;
            upload_cntl.set_timeout_ms(kControlRpcTimeoutMs);
            stub.upload_file_chunk(&upload_cntl, &upload_req, &upload_res, nullptr);
            status = BrpcCallStatus(upload_cntl, upload_res.status());
            if (!status.ok) {
                return status;
            }

            bytes_sent += bytes_read;
            first_chunk = false;
            if (upload_stats != nullptr && upload_stats->total_bytes > 0) {
                LogClientInfo("upload progress: " + HumanReadableBytes(bytes_sent) + " / " + HumanReadableBytes(upload_stats->total_bytes));
            }
        }
    }

    LogClientInfo("executing command on server");
    remote_service::StartTaskRequest start_req;
    remote_service::StartTaskResponse start_res;
    start_req.set_workspace_subdir(prepare_res.workspace_subdir());
    brpc::Controller start_cntl;
    start_cntl.set_timeout_ms(kControlRpcTimeoutMs);
    stub.start_task(&start_cntl, &start_req, &start_res, nullptr);
    status = BrpcCallStatus(start_cntl, start_res.status());
    if (!status.ok) {
        return status;
    }

    std::string terminal_output;
    status = PollRemoteLogs(&stub, prepare_res.workspace_subdir(), &terminal_output);
    if (!status.ok) {
        return status;
    }
    cleanup_guard.Dismiss();

    remote_service::QueryTaskStatusRequest query_req;
    remote_service::QueryTaskStatusResponse query_res;
    query_req.set_workspace_subdir(prepare_res.workspace_subdir());
    brpc::Controller query_cntl;
    query_cntl.set_timeout_ms(kControlRpcTimeoutMs);
    stub.query_task_status(&query_cntl, &query_req, &query_res, nullptr);
    status = BrpcCallStatus(query_cntl, query_res.status());
    if (!status.ok) {
        return status;
    }
    if (query_res.has_result()) {
        report->response = query_res.result();
    } else {
        report->response.set_status(query_res.task_status());
        report->response.set_message(query_res.message());
    }
    report->response.set_terminal_output(terminal_output);

    gettimeofday(&end, nullptr);
    report->elapsed_seconds = (end.tv_sec - start.tv_sec) + (end.tv_usec - start.tv_usec) / 1'000'000.0;
    report->bytes_sent = bytes_sent;
    return status;
}

RpcStatus RemoteServiceClient::UpdateUtilization(const std::string &workspace_subdir, int utilization,
                                                 remote_service::UpdateUtilizationResponse *response) {
    if (workspace_subdir.empty()) {
        return RpcStatus{false, "workspace_subdir must not be empty."};
    }
    if (utilization < 0 || utilization > 100) {
        return RpcStatus{false, "utilization must be in [0, 100]."};
    }
    if (response == nullptr) {
        return RpcStatus{false, "UpdateUtilizationResponse pointer must not be null."};
    }
    if (!init_status_.ok) {
        return init_status_;
    }

    remote_service::TaskManage_Stub stub(&channel_);
    remote_service::UpdateUtilizationRequest request;
    request.set_workspace_subdir(workspace_subdir);
    request.set_utilization(utilization);
    brpc::Controller cntl;
    cntl.set_timeout_ms(kControlRpcTimeoutMs);
    stub.update_utilization(&cntl, &request, response, nullptr);
    return BrpcCallStatus(cntl, response->status());
}
