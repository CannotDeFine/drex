#include "client_api.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() / ("drex-client-api-test-" + std::to_string(getpid()) + "-" + std::to_string(nonce));
        fs::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ec;
        fs::remove_all(path_, ec);
    }

    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;

    const fs::path &path() const { return path_; }

  private:
    fs::path path_;
};

bool WriteFile(const fs::path &path, const std::string &contents) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << contents;
    return output.good();
}

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << std::endl;
    }
    return condition;
}

bool TestCollectAndMeasureWorkspace() {
    TemporaryDirectory workspace;
    if (!WriteFile(workspace.path() / "root.txt", "abc") || !WriteFile(workspace.path() / "nested" / "data.bin", "12345")) {
        return Expect(false, "failed to create test workspace");
    }

    std::vector<UploadFileSpec> files;
    if (!Expect(CollectDirectoryFiles(workspace.path().string(), &files), "workspace collection should succeed")) {
        return false;
    }

    std::vector<std::string> relative_paths;
    for (const auto &file : files) {
        relative_paths.push_back(file.relative_path);
    }
    std::sort(relative_paths.begin(), relative_paths.end());

    bool ok = true;
    ok &= Expect(relative_paths == std::vector<std::string>({"nested/data.bin", "root.txt"}), "collector should preserve relative paths");

    UploadStats stats;
    ok &= Expect(ComputeUploadStats(files, &stats), "workspace statistics should succeed");
    ok &= Expect(stats.file_count == 2, "workspace should contain two files");
    ok &= Expect(stats.total_bytes == 8, "workspace byte count should match file contents");
    ok &= Expect(ValidateUploadFiles(files).ok, "collected files should validate");
    return ok;
}

bool TestInvalidInputs() {
    TemporaryDirectory workspace;
    std::vector<UploadFileSpec> files;
    bool ok = true;

    ok &= Expect(!CollectDirectoryFiles((workspace.path() / "missing").string(), &files), "missing directory should be rejected");
    ok &= Expect(!ComputeUploadStats(files, nullptr), "null statistics output should be rejected");

    UploadFileSpec missing;
    missing.local_path = (workspace.path() / "missing.txt").string();
    missing.relative_path = "missing.txt";
    ok &= Expect(!ValidateUploadFiles({missing}).ok, "missing upload file should be rejected");
    return ok;
}

} // namespace

int main() {
    const bool ok = TestCollectAndMeasureWorkspace() && TestInvalidInputs();
    if (ok) {
        std::cout << "client_api_test: PASS" << std::endl;
        return 0;
    }
    return 1;
}
