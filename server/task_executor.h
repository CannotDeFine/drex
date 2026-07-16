
#ifndef TASK_EXECUTE_H
#define TASK_EXECUTE_H

#include <filesystem>
#include <functional>
#include <string>

#include <remote_service.pb.h>

struct ChildProcess {
    pid_t pid = -1;
    int read_fd = -1;
    bool use_pty = false;
};

class TaskExecutor {
  public:
    struct Status {
        bool ok = true;
        std::string message;
    };

    using LogCallback = std::function<void(const std::string &)>;

    TaskExecutor(const remote_service::TaskConfig &config, const std::filesystem::path &workspace_root, LogCallback log_callback = nullptr);

    Status Execute(remote_service::TaskResult *result) const;

  private:
    void LogExecutionContext(const std::filesystem::path &run_dir) const;
    Status StartChildProcess(ChildProcess *child) const;
    Status MonitorChildProcess(const ChildProcess &child, std::string *combined_output) const;
    Status RunCommand(std::string *combined_output) const;
    Status WriteTerminalOutput(const std::string &output, std::filesystem::path *output_dir) const;
    Status CreateOutputArchive(const std::filesystem::path &output_dir, std::string *archive_data) const;
    void EmitLogChunk(const std::string &chunk) const;

    remote_service::TaskConfig config_;
    std::filesystem::path workspace_root_;
    LogCallback log_callback_;
};

#endif
