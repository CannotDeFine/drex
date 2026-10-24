#include "agent/cgroup_v2_task_isolator.h"

#include <fcntl.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

namespace fs = std::filesystem;
using drex::agent::CgroupV2FileSystem;
using drex::agent::CgroupV2TaskIsolator;
using drex::agent::CgroupV2TaskIsolatorOptions;
using drex::agent::TaskIsolationCleanupState;
using drex::agent::TaskIsolationRequest;

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        const auto nonce =
            std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = fs::temp_directory_path() /
                ("drex-cgroup-test-" + std::to_string(getpid()) + "-" +
                 std::to_string(nonce));
        fs::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code error;
        fs::remove_all(path_, error);
    }

    TemporaryDirectory(const TemporaryDirectory &) = delete;
    TemporaryDirectory &operator=(const TemporaryDirectory &) = delete;

    [[nodiscard]] const fs::path &path() const { return path_; }

  private:
    fs::path path_;
};

bool WriteText(const fs::path &path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << contents;
    return output.good();
}

std::string ReadText(const fs::path &path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input),
            std::istreambuf_iterator<char>()};
}

class FakeCgroupFileSystem final : public CgroupV2FileSystem {
  public:
    explicit FakeCgroupFileSystem(fs::path root) : root_(std::move(root)) {
        WriteText(root_ / "cgroup.controllers", "cpuset cpu memory pids\n");
        WriteText(root_ / "cgroup.subtree_control", "");
        WriteText(root_ / "cpuset.cpus.effective", "2-3,8\n");
        WriteText(root_ / "cpuset.mems.effective", "0\n");
        WriteText(root_ / "memory.max", "8192\n");
    }

    bool IsCgroupV2(const fs::path &, std::string *error) const override {
        if (!is_cgroup_v2) {
            *error = "not cgroup v2";
        }
        return is_cgroup_v2;
    }

    drex::agent::CgroupFileReadResult ReadFile(
        const fs::path &path) const override {
        std::ifstream input(path, std::ios::binary);
        if (!input.is_open()) {
            return {false, {}, "read failed: " + path.string()};
        }
        return {true,
                {std::istreambuf_iterator<char>(input),
                 std::istreambuf_iterator<char>()},
                {}};
    }

    bool WriteFile(const fs::path &path, std::string_view contents,
                   std::string *error) const override {
        if (path.filename() == failing_write) {
            *error = "injected cgroup write failure";
            return false;
        }
        if (!WriteText(path, contents)) {
            *error = "write failed: " + path.string();
            return false;
        }
        return true;
    }

    bool CreateCgroup(const fs::path &path,
                      std::string *error) const override {
        std::error_code directory_error;
        if (!fs::create_directory(path, directory_error)) {
            *error = "create failed: " + directory_error.message();
            return false;
        }
        const std::vector<std::string> files = {
            "cpuset.mems", "cpuset.cpus", "memory.max",
            "memory.swap.max", "memory.oom.group", "pids.max",
            "cgroup.procs", "cgroup.kill", "cgroup.max.depth",
            "cgroup.max.descendants", "cpu.max"};
        for (const auto &file : files) {
            if (!WriteText(path / file, "")) {
                *error = "fixture creation failed";
                return false;
            }
        }
        return WriteText(path / "cgroup.events", "populated 0\n");
    }

    bool RemoveCgroup(const fs::path &path,
                      std::string *error) const override {
        std::error_code remove_error;
        fs::remove_all(path, remove_error);
        if (remove_error) {
            *error = "remove failed: " + remove_error.message();
            return false;
        }
        return true;
    }

    bool ListChildCgroups(const fs::path &root,
                          std::vector<fs::path> *children,
                          std::string *error) const override {
        std::error_code directory_error;
        for (const auto &entry : fs::directory_iterator(root, directory_error)) {
            if (entry.is_directory()) {
                children->push_back(entry.path());
            }
        }
        if (directory_error) {
            *error = directory_error.message();
            return false;
        }
        return true;
    }

    int OpenProcessFile(const fs::path &path,
                        std::string *error) const override {
        const int descriptor = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (descriptor < 0) {
            *error = "open process file failed";
        }
        return descriptor;
    }

    bool is_cgroup_v2{true};
    std::string failing_write;

  private:
    fs::path root_;
};

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool TestConfiguresAndCleansTaskCgroup() {
    TemporaryDirectory temporary;
    FakeCgroupFileSystem file_system(temporary.path());
    std::string fixture_error;
    if (!file_system.CreateCgroup(temporary.path() / "drex-task-stale",
                                  &fixture_error)) {
        return Expect(false, "stale task cgroup fixture should be created");
    }
    CgroupV2TaskIsolatorOptions options;
    options.root = temporary.path();
    options.pids_limit = 32;
    options.file_system = &file_system;
    auto created = CgroupV2TaskIsolator::Create(options);
    bool ok = Expect(created.ok(), "valid delegated cgroup root should initialize");
    if (!created.ok()) {
        return false;
    }
    ok &= Expect(created.isolator->available_cpu_ids() ==
                     std::vector<std::uint32_t>({2, 3, 8}),
                 "effective cgroup CPU IDs should be parsed exactly");
    ok &= Expect(created.isolator->delegated_memory_bytes() == 8'192,
                 "delegated cgroup memory limit should be discovered");
    ok &= Expect(ReadText(temporary.path() / "cgroup.subtree_control") ==
                     "+cpuset +memory +pids +cpu",
                 "required controllers should be enabled for task children");
    ok &= Expect(!fs::exists(temporary.path() / "drex-task-stale"),
                 "Agent startup should kill and remove stale task cgroups");

    TaskIsolationRequest request;
    request.allocation_id = "allocation/a";
    request.cpu_core_ids = {3, 8};
    request.memory_bytes = 4'096;
    auto prepared = created.isolator->Prepare(request);
    ok &= Expect(prepared.ok(), "valid task isolation should be prepared");
    if (!prepared.ok()) {
        return false;
    }

    std::vector<fs::path> groups;
    std::string list_error;
    ok &= Expect(file_system.ListChildCgroups(temporary.path(), &groups,
                                              &list_error),
                 "task cgroups should be listable");
    ok &= Expect(groups.size() == 1,
                 "probe cgroup should be removed before a task is prepared");
    fs::path task_group;
    if (!groups.empty()) {
        task_group = groups.front();
        const fs::path &group = task_group;
        ok &= Expect(group.parent_path() == temporary.path(),
                     "encoded allocation ID must remain under the delegated root");
        ok &= Expect(ReadText(group / "cpuset.cpus") == "3,8" &&
                         ReadText(group / "cpuset.mems") == "0" &&
                         ReadText(group / "memory.max") == "4096" &&
                         ReadText(group / "memory.swap.max") == "0" &&
                         ReadText(group / "memory.oom.group") == "1" &&
                         ReadText(group / "pids.max") == "32" &&
                         ReadText(group / "cgroup.max.depth") == "0" &&
                         ReadText(group / "cgroup.max.descendants") == "0",
                     "task cgroup should enforce CPU, memory, swap, OOM, and PID policy");
    }
    prepared.isolation->CloseAttachFile();
    ok &= Expect(WriteText(task_group / "cgroup.events", "populated 1\n"),
                 "populated task cgroup fixture should be writable");
    ok &= Expect(prepared.isolation->Cleanup().state ==
                     TaskIsolationCleanupState::kRetry,
                 "populated task cgroup cleanup should be retried");
    ok &= Expect(WriteText(task_group / "cgroup.events", "populated 0\n"),
                 "empty task cgroup fixture should be writable");
    ok &= Expect(prepared.isolation->Cleanup().state ==
                     TaskIsolationCleanupState::kComplete,
                 "empty task cgroup should be killed and removed");
    groups.clear();
    ok &= Expect(file_system.ListChildCgroups(temporary.path(), &groups,
                                              &list_error),
                 "cleaned cgroup root should be listable");
    ok &= Expect(groups.empty(), "completed isolation should leave no task cgroup");

    request.cpu_core_ids = {1};
    ok &= Expect(!created.isolator->Prepare(request).ok(),
                 "CPU outside the delegated set must be rejected");
    request.cpu_core_ids = {2};
    request.memory_bytes = 0;
    ok &= Expect(!created.isolator->Prepare(request).ok(),
                 "zero-memory task must be rejected by production isolation");
    request.memory_bytes = 16'384;
    ok &= Expect(!created.isolator->Prepare(request).ok(),
                 "task memory must not exceed the delegated cgroup limit");
    return ok;
}

bool TestFailsClosedWithoutCgroupV2() {
    TemporaryDirectory temporary;
    FakeCgroupFileSystem file_system(temporary.path());
    file_system.is_cgroup_v2 = false;
    CgroupV2TaskIsolatorOptions options;
    options.root = temporary.path();
    options.file_system = &file_system;
    const auto created = CgroupV2TaskIsolator::Create(options);
    return Expect(!created.ok() && created.error.find("not cgroup v2") !=
                                       std::string::npos,
                  "task execution must fail closed without cgroup v2");
}

bool TestCpuUtilizationBudgets() {
    TemporaryDirectory temporary;
    FakeCgroupFileSystem file_system(temporary.path());
    CgroupV2TaskIsolatorOptions options;
    options.root = temporary.path();
    options.file_system = &file_system;
    auto created = CgroupV2TaskIsolator::Create(options);
    if (!Expect(created.ok() && created.isolator->supports_cpu_utilization(),
                "delegated cpu controller must be probed before advertising quotas")) {
        return false;
    }
    bool ok = true;
    for (const auto percent : {0U, 1U, 25U, 75U, 100U}) {
        TaskIsolationRequest request;
        request.allocation_id = "cpu-quota";
        request.cpu_core_ids = {2, 3};
        request.memory_bytes = 4096;
        request.cpu_utilization_percent = percent;
        auto prepared = created.isolator->Prepare(request);
        if (!Expect(prepared.ok(), "valid CPU utilization must prepare")) {
            return false;
        }
        std::vector<fs::path> groups;
        std::string error;
        ok &= Expect(file_system.ListChildCgroups(temporary.path(), &groups, &error) && groups.size() == 1,
                     "exactly one task cgroup should exist");
        if (groups.size() == 1) {
            const auto quota = percent == 0 ? std::string("max") : std::to_string(2000ULL * percent);
            ok &= Expect(ReadText(groups.front() / "cpu.max") == quota + " 100000",
                         "quota must scale by allocated CPU count, not the node's total CPU count");
        }
        ok &= Expect(prepared.isolation->Cleanup().state == TaskIsolationCleanupState::kComplete,
                     "CPU quota cgroups must clean normally");
    }
    TaskIsolationRequest request{"bad-quota", {2}, 4096, 101};
    ok &= Expect(!created.isolator->Prepare(request).ok(), "CPU utilization above 100 must be rejected");
    request.cpu_utilization_percent = 25;
    file_system.failing_write = "cpu.max";
    ok &= Expect(!created.isolator->Prepare(request).ok(), "failed cpu.max writes must reject launch");
    std::vector<fs::path> groups;
    std::string error;
    ok &= Expect(file_system.ListChildCgroups(temporary.path(), &groups, &error) && groups.empty(),
                 "failed quota setup must not leave a task cgroup");
    return ok;
}

bool TestLegacyDelegationWithoutCpuController() {
    TemporaryDirectory temporary;
    FakeCgroupFileSystem file_system(temporary.path());
    WriteText(temporary.path() / "cgroup.controllers", "cpuset memory pids\n");
    CgroupV2TaskIsolatorOptions options;
    options.root = temporary.path();
    options.file_system = &file_system;
    auto created = CgroupV2TaskIsolator::Create(options);
    if (!Expect(created.ok() && !created.isolator->supports_cpu_utilization(),
                "legacy CPU execution must remain available without the cpu controller")) {
        return false;
    }
    TaskIsolationRequest request{"legacy", {2}, 4096, 25};
    bool ok = Expect(!created.isolator->Prepare(request).ok(), "fractional quotas must not be silently ignored");
    request.cpu_utilization_percent = 0;
    auto prepared = created.isolator->Prepare(request);
    ok &= Expect(prepared.ok(), "legacy full-core requests must still work");
    if (prepared.ok()) {
        ok &= Expect(prepared.isolation->Cleanup().state == TaskIsolationCleanupState::kComplete,
                     "legacy task should clean normally");
    }
    return ok;
}

bool TestRejectsSharedCgroupRoot() {
    TemporaryDirectory temporary;
    FakeCgroupFileSystem file_system(temporary.path());
    std::error_code directory_error;
    fs::create_directory(temporary.path() / "unrelated-service",
                         directory_error);
    if (directory_error) {
        return Expect(false, "unrelated cgroup fixture should be created");
    }
    CgroupV2TaskIsolatorOptions options;
    options.root = temporary.path();
    options.file_system = &file_system;
    const auto created = CgroupV2TaskIsolator::Create(options);
    return Expect(!created.ok() &&
                      created.error.find("unrelated child") != std::string::npos,
                  "task execution must require an exclusive delegated subtree");
}

} // namespace

int main() {
    if (TestConfiguresAndCleansTaskCgroup() &&
        TestCpuUtilizationBudgets() && TestLegacyDelegationWithoutCpuController() &&
        TestFailsClosedWithoutCgroupV2() && TestRejectsSharedCgroupRoot()) {
        std::cout << "cgroup_v2_task_isolator_test: PASS\n";
        return 0;
    }
    return 1;
}
