#include "workspace_manager.h"

#include "server_config.h"

#include <fstream>
#include <mutex>
#include <system_error>
#include <unordered_set>

namespace fs = std::filesystem;

namespace {

std::mutex g_workspace_lock_mu;
std::unordered_set<std::string> g_locked_subdirs;

std::string DefaultIfEmpty(const std::string &value, const std::string &fallback) {
    return value.empty() ? fallback : value;
}

fs::path RuntimeUtilizationPath(const fs::path &workspace_dir) {
    return workspace_dir / ".drex_utilization";
}

} // namespace

fs::path ServerWorkspaceRoot() {
    return GetServerConfig().workspace_root;
}

WorkspaceStatus ResolveServerWorkspaceRoot(fs::path *workspace_root) {
    if (workspace_root == nullptr) {
        return WorkspaceStatus{false, "Workspace root pointer must not be null."};
    }

    std::error_code ec;
    *workspace_root = fs::weakly_canonical(ServerWorkspaceRoot(), ec);
    if (ec) {
        return WorkspaceStatus{false, "Failed to determine server workspace!"};
    }
    return WorkspaceStatus{};
}

bool IsSubPath(const fs::path &base, const fs::path &candidate) {
    auto base_it = base.begin();
    auto candidate_it = candidate.begin();
    for (; base_it != base.end(); ++base_it, ++candidate_it) {
        if (candidate_it == candidate.end() || *base_it != *candidate_it) {
            return false;
        }
    }
    return true;
}

fs::path LexicallyNormalized(const fs::path &base, const fs::path &suffix) {
    return (base / suffix).lexically_normal();
}

WorkspaceStatus ResolveTaskPaths(const fs::path &workspace_root, const remote_service::TaskConfig &config, ResolvedTaskPaths *paths) {
    if (paths == nullptr) {
        return WorkspaceStatus{false, "ResolvedTaskPaths pointer must not be null."};
    }

    const std::string workspace_subdir = DefaultIfEmpty(config.workspace_subdir(), "uploaded_task");
    const std::string default_output = (fs::path(workspace_subdir) / "output").generic_string();
    const std::string output_subdir = DefaultIfEmpty(config.output_subdir(), default_output);

    const fs::path workspace_path = LexicallyNormalized(workspace_root, workspace_subdir);
    const fs::path output_path = LexicallyNormalized(workspace_root, output_subdir);
    // Reject any path that escapes the dedicated server workspace, even if the
    // client sends "../" components.
    if (!IsSubPath(workspace_root, workspace_path) || !IsSubPath(workspace_root, output_path)) {
        return WorkspaceStatus{false, "Workspace or output directory escapes server workspace!"};
    }

    paths->workspace_subdir = fs::relative(workspace_path, workspace_root).generic_string();
    paths->output_subdir = fs::relative(output_path, workspace_root).generic_string();
    paths->workspace_path = workspace_path;
    paths->output_path = output_path;
    return WorkspaceStatus{};
}

bool WriteRuntimeUtilizationFile(const std::string &workspace_subdir, int utilization, std::string *error) {
    if (workspace_subdir.empty()) {
        if (error != nullptr) {
            *error = "workspace_subdir must not be empty";
        }
        return false;
    }
    if (utilization < 0 || utilization > 100) {
        if (error != nullptr) {
            *error = "utilization must be in [0, 100]";
        }
        return false;
    }

    fs::path workspace_root;
    WorkspaceStatus root_status = ResolveServerWorkspaceRoot(&workspace_root);
    if (!root_status.ok) {
        if (error != nullptr) {
            *error = "failed to determine server workspace: " + root_status.message;
        }
        return false;
    }

    const fs::path workspace_path = LexicallyNormalized(workspace_root, workspace_subdir);
    if (!IsSubPath(workspace_root, workspace_path)) {
        if (error != nullptr) {
            *error = "workspace_subdir escapes server workspace";
        }
        return false;
    }

    std::error_code ec;
    fs::create_directories(workspace_path, ec);
    if (ec) {
        if (error != nullptr) {
            *error = "failed to prepare workspace directory: " + ec.message();
        }
        return false;
    }

    std::ofstream file(RuntimeUtilizationPath(workspace_path), std::ios::out | std::ios::trunc);
    if (!file.is_open()) {
        if (error != nullptr) {
            *error = "failed to open runtime utilization file";
        }
        return false;
    }
    file << utilization << std::endl;
    if (!file.good()) {
        if (error != nullptr) {
            *error = "failed to write runtime utilization file";
        }
        return false;
    }
    return true;
}

WorkspaceLockGuard::WorkspaceLockGuard(const fs::path &workspace_root) : workspace_root_(workspace_root) {}

WorkspaceLockGuard::~WorkspaceLockGuard() {
    Cleanup();
    Release();
}

WorkspaceStatus WorkspaceLockGuard::Acquire(const std::string &subdir_key) {
    if (locked_) {
        if (subdir_key == key_) {
            return WorkspaceStatus{};
        }
        return WorkspaceStatus{false, "Workspace lock already acquired."};
    }
    if (subdir_key.empty()) {
        return WorkspaceStatus{false, "workspace_subdir must not be empty."};
    }

    std::lock_guard<std::mutex> guard(g_workspace_lock_mu);
    if (g_locked_subdirs.find(subdir_key) != g_locked_subdirs.end()) {
        return WorkspaceStatus{false, "workspace_subdir is currently occupied, choose a unique subdirectory."};
    }
    g_locked_subdirs.insert(subdir_key);
    key_ = subdir_key;
    locked_ = true;
    return WorkspaceStatus{};
}

void WorkspaceLockGuard::RegisterCleanupTargets(const std::string &workspace_subdir, const std::string &output_subdir) {
    workspace_subdir_ = workspace_subdir;
    output_subdir_ = output_subdir;
    cleanup_registered_ = true;
}

void WorkspaceLockGuard::Release() {
    if (!locked_) {
        return;
    }
    std::lock_guard<std::mutex> guard(g_workspace_lock_mu);
    g_locked_subdirs.erase(key_);
    key_.clear();
    locked_ = false;
}

void WorkspaceLockGuard::Cleanup() {
    if (!cleanup_registered_) {
        return;
    }
    // Each submission owns a private subtree. Cleanup on every exit path keeps
    // later runs from inheriting stale files.
    auto remove_path = [&](const std::string &relative) {
        if (relative.empty()) {
            return;
        }
        std::error_code ec;
        fs::remove_all((workspace_root_ / relative).lexically_normal(), ec);
    };
    remove_path(workspace_subdir_);
    if (output_subdir_ != workspace_subdir_) {
        remove_path(output_subdir_);
    }
    cleanup_registered_ = false;
}
