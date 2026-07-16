#ifndef REMOTE_CLIENT_API_H
#define REMOTE_CLIENT_API_H

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <brpc/channel.h>

#include "remote_service.pb.h"

struct UploadFileSpec {
    std::string local_path;
    std::string relative_path;
};

struct UploadStats {
    std::size_t file_count = 0;
    int64_t total_bytes = 0;
};

struct XSchedConfig {
    bool enabled = false;
    int xsched_utilization = -1;
};

struct RpcStatus {
    bool ok = true;
    std::string message;
};

bool CollectDirectoryFiles(const std::string &root_dir, std::vector<UploadFileSpec> *files);
bool ComputeUploadStats(const std::vector<UploadFileSpec> &files, UploadStats *stats);
RpcStatus ValidateUploadFiles(const std::vector<UploadFileSpec> &files);

class RemoteServiceClient {
  public:
    explicit RemoteServiceClient(const std::string &target);

    struct TaskSubmitReport {
        remote_service::TaskResult response;
        int64_t bytes_sent = 0;
        double elapsed_seconds = 0.0;
    };

    RpcStatus TaskSubmit(const std::vector<UploadFileSpec> &files, const std::string &workspace_subdir, const std::string &command,
                         TaskSubmitReport *report, const UploadStats *upload_stats = nullptr, bool enable_pty = false,
                         const XSchedConfig *xsched_config = nullptr);
    RpcStatus UpdateUtilization(const std::string &workspace_subdir, int utilization, remote_service::UpdateUtilizationResponse *response);

  private:
    brpc::Channel channel_;
    RpcStatus init_status_;
};

#endif
