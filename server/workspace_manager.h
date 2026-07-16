#ifndef WORKSPACE_MANAGER_H
#define WORKSPACE_MANAGER_H

#include <filesystem>
#include <string>

#include "remote_service.pb.h"

struct WorkspaceStatus {
    bool ok = true;
    std::string message;
};

struct ResolvedTaskPaths {
    std::string workspace_subdir;
    std::string output_subdir;
    std::filesystem::path workspace_path;
    std::filesystem::path output_path;
};

std::filesystem::path ServerWorkspaceRoot();
WorkspaceStatus ResolveServerWorkspaceRoot(std::filesystem::path *workspace_root);
bool IsSubPath(const std::filesystem::path &base, const std::filesystem::path &candidate);
std::filesystem::path LexicallyNormalized(const std::filesystem::path &base, const std::filesystem::path &suffix);
WorkspaceStatus ResolveTaskPaths(const std::filesystem::path &workspace_root, const remote_service::TaskConfig &config,
                                 ResolvedTaskPaths *paths);
bool WriteRuntimeUtilizationFile(const std::string &workspace_subdir, int utilization, std::string *error);

class WorkspaceLockGuard {
  public:
    explicit WorkspaceLockGuard(const std::filesystem::path &workspace_root);
    ~WorkspaceLockGuard();

    WorkspaceStatus Acquire(const std::string &subdir_key);
    void RegisterCleanupTargets(const std::string &workspace_subdir, const std::string &output_subdir);
    void Release();

  private:
    void Cleanup();

    std::filesystem::path workspace_root_;
    std::string key_;
    std::string workspace_subdir_;
    std::string output_subdir_;
    bool locked_ = false;
    bool cleanup_registered_ = false;
};

#endif
