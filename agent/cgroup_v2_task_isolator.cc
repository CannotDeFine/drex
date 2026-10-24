#include "agent/cgroup_v2_task_isolator.h"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <limits>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <linux/magic.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

namespace drex::agent {
namespace {

constexpr std::string_view kTaskPrefix = "drex-task-";
constexpr std::string_view kProbePrefix = "drex-probe-";
constexpr std::string_view kRequiredControllers = "+cpuset +memory +pids";
constexpr std::size_t kMaximumAllocationIdBytes = 120;

std::string_view Trim(std::string_view value) {
    const std::size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool WriteAll(int descriptor, std::string_view contents, int *error) {
    std::size_t written = 0;
    while (written < contents.size()) {
        const ssize_t result =
            write(descriptor, contents.data() + written, contents.size() - written);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            *error = errno;
            return false;
        }
        if (result == 0) {
            *error = EIO;
            return false;
        }
        written += static_cast<std::size_t>(result);
    }
    return true;
}

class PosixCgroupV2FileSystem final : public CgroupV2FileSystem {
  public:
    bool IsCgroupV2(const std::filesystem::path &root,
                    std::string *error) const override {
        struct statfs file_system_status {};
        if (statfs(root.c_str(), &file_system_status) != 0) {
            *error = "failed to inspect cgroup filesystem: " +
                     std::error_code(errno, std::generic_category()).message();
            return false;
        }
        if (static_cast<unsigned long>(file_system_status.f_type) !=
            static_cast<unsigned long>(CGROUP2_SUPER_MAGIC)) {
            *error = "configured cgroup root is not on a cgroup v2 filesystem";
            return false;
        }
        return true;
    }

    CgroupFileReadResult ReadFile(
        const std::filesystem::path &path) const override {
        std::ifstream input(path);
        if (!input.is_open()) {
            return {false, {}, "failed to open " + path.string()};
        }
        std::ostringstream buffer;
        buffer << input.rdbuf();
        if (input.bad()) {
            return {false, {}, "failed to read " + path.string()};
        }
        return {true, buffer.str(), {}};
    }

    bool WriteFile(const std::filesystem::path &path, std::string_view contents,
                   std::string *error) const override {
        const int descriptor = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (descriptor < 0) {
            *error = "failed to open " + path.string() + ": " +
                     std::error_code(errno, std::generic_category()).message();
            return false;
        }
        int write_error = 0;
        const bool success = WriteAll(descriptor, contents, &write_error);
        const int close_error = close(descriptor) == 0 ? 0 : errno;
        if (!success) {
            *error = "failed to write " + path.string() + ": " +
                     std::error_code(write_error, std::generic_category()).message();
            return false;
        }
        if (close_error != 0) {
            *error = "failed to close " + path.string() + ": " +
                     std::error_code(close_error, std::generic_category()).message();
            return false;
        }
        return true;
    }

    bool CreateCgroup(const std::filesystem::path &path,
                      std::string *error) const override {
        if (mkdir(path.c_str(), 0750) == 0) {
            return true;
        }
        *error = "failed to create cgroup " + path.string() + ": " +
                 std::error_code(errno, std::generic_category()).message();
        return false;
    }

    bool RemoveCgroup(const std::filesystem::path &path,
                      std::string *error) const override {
        if (rmdir(path.c_str()) == 0 || errno == ENOENT) {
            return true;
        }
        *error = "failed to remove cgroup " + path.string() + ": " +
                 std::error_code(errno, std::generic_category()).message();
        return false;
    }

    bool ListChildCgroups(const std::filesystem::path &root,
                          std::vector<std::filesystem::path> *children,
                          std::string *error) const override {
        std::error_code directory_error;
        for (const auto &entry :
             std::filesystem::directory_iterator(root, directory_error)) {
            if (entry.is_directory(directory_error)) {
                children->push_back(entry.path());
            }
            if (directory_error) {
                break;
            }
        }
        if (directory_error) {
            *error = "failed to list cgroup root: " + directory_error.message();
            return false;
        }
        return true;
    }

    int OpenProcessFile(const std::filesystem::path &path,
                        std::string *error) const override {
        const int descriptor = open(path.c_str(), O_WRONLY | O_CLOEXEC);
        if (descriptor < 0) {
            *error = "failed to open " + path.string() + ": " +
                     std::error_code(errno, std::generic_category()).message();
        }
        return descriptor;
    }
};

CgroupV2FileSystem &DefaultFileSystem() {
    static PosixCgroupV2FileSystem file_system;
    return file_system;
}

bool ParseUint32(std::string_view input, std::uint32_t *value) {
    std::uint32_t parsed = 0;
    const auto result =
        std::from_chars(input.data(), input.data() + input.size(), parsed);
    if (input.empty() || result.ec != std::errc{} ||
        result.ptr != input.data() + input.size()) {
        return false;
    }
    *value = parsed;
    return true;
}

bool ParseUint64(std::string_view input, std::uint64_t *value) {
    std::uint64_t parsed = 0;
    const auto result =
        std::from_chars(input.data(), input.data() + input.size(), parsed);
    if (input.empty() || result.ec != std::errc{} ||
        result.ptr != input.data() + input.size()) {
        return false;
    }
    *value = parsed;
    return true;
}

bool ParseCpuSet(std::string_view input, std::vector<std::uint32_t> *cpu_ids,
                 std::string *error) {
    std::set<std::uint32_t> parsed_ids;
    input = Trim(input);
    while (!input.empty()) {
        const std::size_t comma = input.find(',');
        const std::string_view token = Trim(input.substr(0, comma));
        const std::size_t dash = token.find('-');
        std::uint32_t first = 0;
        std::uint32_t last = 0;
        if (dash == std::string_view::npos) {
            if (!ParseUint32(token, &first)) {
                *error = "invalid CPU ID in cgroup effective set";
                return false;
            }
            last = first;
        } else if (token.find('-', dash + 1) != std::string_view::npos ||
                   !ParseUint32(Trim(token.substr(0, dash)), &first) ||
                   !ParseUint32(Trim(token.substr(dash + 1)), &last) ||
                   first > last) {
            *error = "invalid CPU range in cgroup effective set";
            return false;
        }
        constexpr std::uint64_t kMaximumCpuCount = 1'048'576;
        const std::uint64_t range_size =
            static_cast<std::uint64_t>(last) - first + 1;
        if (range_size > kMaximumCpuCount ||
            parsed_ids.size() + range_size > kMaximumCpuCount) {
            *error = "cgroup effective CPU set is unreasonably large";
            return false;
        }
        for (std::uint64_t cpu = first; cpu <= last; ++cpu) {
            parsed_ids.insert(static_cast<std::uint32_t>(cpu));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        input.remove_prefix(comma + 1);
    }
    if (parsed_ids.empty()) {
        *error = "cgroup effective CPU set is empty";
        return false;
    }
    cpu_ids->assign(parsed_ids.begin(), parsed_ids.end());
    return true;
}

std::string FormatCpuSet(std::vector<std::uint32_t> cpu_ids) {
    std::sort(cpu_ids.begin(), cpu_ids.end());
    cpu_ids.erase(std::unique(cpu_ids.begin(), cpu_ids.end()), cpu_ids.end());
    std::ostringstream output;
    for (std::size_t index = 0; index < cpu_ids.size();) {
        const std::uint32_t first = cpu_ids[index];
        std::uint32_t last = first;
        while (index + 1 < cpu_ids.size() && cpu_ids[index + 1] == last + 1) {
            ++index;
            last = cpu_ids[index];
        }
        if (output.tellp() > 0) {
            output << ',';
        }
        output << first;
        if (last != first) {
            output << '-' << last;
        }
        ++index;
    }
    return output.str();
}

bool ContainsWords(std::string_view input,
                   const std::vector<std::string_view> &required) {
    std::set<std::string> words;
    std::istringstream stream{std::string(input)};
    std::string word;
    while (stream >> word) {
        words.insert(std::move(word));
    }
    return std::all_of(required.begin(), required.end(), [&words](auto item) {
        return words.find(std::string(item)) != words.end();
    });
}

std::string EncodeAllocationId(std::string_view allocation_id) {
    std::ostringstream output;
    output << kTaskPrefix << std::hex << std::setfill('0');
    for (const unsigned char character : allocation_id) {
        output << std::setw(2) << static_cast<unsigned int>(character);
    }
    return output.str();
}

bool IsPopulated(std::string_view events, bool *populated) {
    std::istringstream lines{std::string(events)};
    std::string key;
    int value = -1;
    while (lines >> key >> value) {
        if (key == "populated" && (value == 0 || value == 1)) {
            *populated = value == 1;
            return true;
        }
    }
    return false;
}

class CgroupTaskIsolation final : public PreparedTaskIsolation {
  public:
    CgroupTaskIsolation(std::filesystem::path path,
                        CgroupV2FileSystem &file_system, int attach_file)
        : path_(std::move(path)), file_system_(file_system),
          attach_file_(attach_file) {}

    ~CgroupTaskIsolation() override {
        CloseAttachFile();
        if (!removed_) {
            std::string ignored;
            (void)Kill(&ignored);
            (void)Cleanup();
        }
    }

    int attach_file_descriptor() const override { return attach_file_; }

    void CloseAttachFile() override {
        if (attach_file_ >= 0) {
            (void)close(attach_file_);
            attach_file_ = -1;
        }
    }

    bool Kill(std::string *error) override {
        if (removed_) {
            return true;
        }
        return file_system_.WriteFile(path_ / "cgroup.kill", "1", error);
    }

    TaskIsolationCleanupResult Cleanup() override {
        if (removed_) {
            return TaskIsolationCleanupResult::Complete();
        }
        CloseAttachFile();
        std::string error;
        if (!Kill(&error)) {
            return TaskIsolationCleanupResult::Failed(std::move(error));
        }
        CgroupFileReadResult events =
            file_system_.ReadFile(path_ / "cgroup.events");
        if (!events.success) {
            return TaskIsolationCleanupResult::Failed(std::move(events.error));
        }
        bool populated = false;
        if (!IsPopulated(events.contents, &populated)) {
            return TaskIsolationCleanupResult::Failed(
                "cgroup.events does not contain a valid populated field");
        }
        if (populated) {
            return TaskIsolationCleanupResult::Retry();
        }
        if (!file_system_.RemoveCgroup(path_, &error)) {
            return TaskIsolationCleanupResult::Failed(std::move(error));
        }
        removed_ = true;
        return TaskIsolationCleanupResult::Complete();
    }

  private:
    std::filesystem::path path_;
    CgroupV2FileSystem &file_system_;
    int attach_file_{-1};
    bool removed_{false};
};

bool ConfigureGroup(const std::filesystem::path &path,
                    std::string_view cpu_set, std::string_view memory_nodes,
                    std::uint64_t memory_bytes, std::uint32_t pids_limit,
                    CgroupV2FileSystem &file_system, std::string *error) {
    return file_system.WriteFile(path / "cpuset.mems", memory_nodes, error) &&
           file_system.WriteFile(path / "cpuset.cpus", cpu_set, error) &&
           file_system.WriteFile(path / "memory.max",
                                 std::to_string(memory_bytes), error) &&
           file_system.WriteFile(path / "memory.swap.max", "0", error) &&
           file_system.WriteFile(path / "memory.oom.group", "1", error) &&
           file_system.WriteFile(path / "pids.max", std::to_string(pids_limit),
                                 error) &&
           file_system.WriteFile(path / "cgroup.max.depth", "0", error) &&
           file_system.WriteFile(path / "cgroup.max.descendants", "0", error);
}

bool CleanupGroupSynchronously(CgroupTaskIsolation *group,
                               std::string *error) {
    constexpr auto kCleanupTimeout = std::chrono::seconds(2);
    constexpr auto kRetryDelay = std::chrono::milliseconds(10);
    const auto deadline = std::chrono::steady_clock::now() + kCleanupTimeout;
    while (true) {
        const TaskIsolationCleanupResult result = group->Cleanup();
        if (result.state == TaskIsolationCleanupState::kComplete) {
            return true;
        }
        if (result.state == TaskIsolationCleanupState::kFailed) {
            *error = result.error;
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            *error = "timed out cleaning a populated task cgroup";
            return false;
        }
        std::this_thread::sleep_for(kRetryDelay);
    }
}

bool ConfigureCpuBudget(const std::filesystem::path &path,
                        std::uint32_t utilization_percent, std::size_t cpu_count,
                        bool supported, CgroupV2FileSystem &file_system,
                        std::string *error) {
    if (!supported) {
        return true;
    }
    constexpr std::uint64_t kCpuPeriodMicroseconds = 100'000;
    const std::string quota = utilization_percent == 0
                                  ? "max"
                                  : std::to_string(kCpuPeriodMicroseconds * cpu_count * utilization_percent / 100);
    return file_system.WriteFile(path / "cpu.max",
                                 quota + " " + std::to_string(kCpuPeriodMicroseconds), error);
}

bool ProbeAttachFile(int attach_file, std::string *error) {
    const pid_t child = fork();
    if (child < 0) {
        *error = "failed to fork cgroup attach probe: " +
                 std::error_code(errno, std::generic_category()).message();
        return false;
    }
    if (child == 0) {
        int write_error = 0;
        const bool attached = WriteAll(attach_file, "0", &write_error);
        _exit(attached ? 0 : 1);
    }
    int status = 0;
    pid_t waited = -1;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        *error = "failed to attach probe process to delegated cgroup";
        return false;
    }
    return true;
}

} // namespace

class CgroupV2TaskIsolator::Impl {
  public:
    explicit Impl(CgroupV2TaskIsolatorOptions options)
        : options_(std::move(options)),
          file_system_(options_.file_system == nullptr ? DefaultFileSystem()
                                                       : *options_.file_system) {}

    bool Initialize(std::string *error) {
        if (!options_.root.is_absolute() || options_.pids_limit == 0) {
            *error = "cgroup root must be absolute and pids_limit must be positive";
            return false;
        }
        std::error_code canonical_error;
        options_.root = std::filesystem::canonical(options_.root, canonical_error);
        if (canonical_error || !std::filesystem::is_directory(options_.root)) {
            *error = "cgroup root must be an existing directory";
            return false;
        }
        if (!file_system_.IsCgroupV2(options_.root, error)) {
            return false;
        }

        CgroupFileReadResult controllers =
            file_system_.ReadFile(options_.root / "cgroup.controllers");
        if (!controllers.success ||
            !ContainsWords(controllers.contents, {"cpuset", "memory", "pids"})) {
            if (!controllers.success) {
                *error = std::move(controllers.error);
            } else {
                *error = "cgroup root must delegate cpuset, memory, and pids controllers";
            }
            return false;
        }
        cpu_controller_enabled_ = ContainsWords(controllers.contents, {"cpu"});
        std::string enabled_controllers(kRequiredControllers);
        if (cpu_controller_enabled_) {
            enabled_controllers += " +cpu";
        }
        if (!file_system_.WriteFile(options_.root / "cgroup.subtree_control",
                                    enabled_controllers, error)) {
            return false;
        }

        CgroupFileReadResult effective_cpus =
            file_system_.ReadFile(options_.root / "cpuset.cpus.effective");
        if (!effective_cpus.success) {
            *error = std::move(effective_cpus.error);
            return false;
        }
        if (!ParseCpuSet(effective_cpus.contents, &available_cpu_ids_, error)) {
            return false;
        }
        effective_cpu_set_ = FormatCpuSet(available_cpu_ids_);
        CgroupFileReadResult effective_memory_nodes =
            file_system_.ReadFile(options_.root / "cpuset.mems.effective");
        if (!effective_memory_nodes.success) {
            *error = std::move(effective_memory_nodes.error);
            return false;
        }
        effective_memory_nodes_ = std::move(effective_memory_nodes.contents);
        effective_memory_nodes_ = std::string(Trim(effective_memory_nodes_));
        if (effective_memory_nodes_.empty()) {
            *error = "cgroup effective memory-node set is empty";
            return false;
        }
        CgroupFileReadResult memory_limit =
            file_system_.ReadFile(options_.root / "memory.max");
        if (!memory_limit.success) {
            *error = std::move(memory_limit.error);
            return false;
        }
        const std::string_view trimmed_memory_limit = Trim(memory_limit.contents);
        if (trimmed_memory_limit != "max" &&
            (!ParseUint64(trimmed_memory_limit, &delegated_memory_bytes_) ||
             delegated_memory_bytes_ == 0)) {
            *error = "cgroup root memory.max must be 'max' or a positive byte count";
            return false;
        }
        return CleanupStaleGroups(error) && Probe(error);
    }

    TaskIsolationPrepareResult Prepare(const TaskIsolationRequest &request) {
        if (request.cpu_utilization_percent > 100 ||
            (request.cpu_utilization_percent > 0 && request.cpu_utilization_percent < 100 && !cpu_controller_enabled_)) {
            return TaskIsolationPrepareResult::Failure(
                "fractional CPU utilization requires a delegated cpu controller and a percentage from 1 through 100");
        }
        if (request.allocation_id.empty() ||
            request.allocation_id.size() > kMaximumAllocationIdBytes) {
            return TaskIsolationPrepareResult::Failure(
                "allocation ID must contain between 1 and 120 bytes for cgroup isolation");
        }
        if (request.cpu_core_ids.empty()) {
            return TaskIsolationPrepareResult::Failure(
                "CPU execution requires at least one allocated CPU core");
        }
        if (request.memory_bytes == 0) {
            return TaskIsolationPrepareResult::Failure(
                "CPU execution requires a positive memory allocation");
        }
        if (delegated_memory_bytes_ != 0 &&
            request.memory_bytes > delegated_memory_bytes_) {
            return TaskIsolationPrepareResult::Failure(
                "allocated memory exceeds the delegated cgroup memory limit");
        }
        const std::set<std::uint32_t> available(available_cpu_ids_.begin(),
                                                available_cpu_ids_.end());
        const std::set<std::uint32_t> requested(request.cpu_core_ids.begin(),
                                                request.cpu_core_ids.end());
        if (requested.size() != request.cpu_core_ids.size()) {
            return TaskIsolationPrepareResult::Failure(
                "allocated CPU core IDs must be unique");
        }
        if (std::any_of(request.cpu_core_ids.begin(), request.cpu_core_ids.end(),
                        [&available](std::uint32_t cpu) {
                            return available.find(cpu) == available.end();
                        })) {
            return TaskIsolationPrepareResult::Failure(
                "allocated CPU core is outside the delegated cgroup CPU set");
        }

        const std::filesystem::path path =
            options_.root / EncodeAllocationId(request.allocation_id);
        std::lock_guard<std::mutex> lock(mutex_);
        std::string error;
        if (!file_system_.CreateCgroup(path, &error)) {
            return TaskIsolationPrepareResult::Failure(std::move(error));
        }
        if (!ConfigureGroup(path, FormatCpuSet(request.cpu_core_ids),
                            effective_memory_nodes_, request.memory_bytes,
                            options_.pids_limit, file_system_, &error) ||
            !ConfigureCpuBudget(path, request.cpu_utilization_percent,
                                request.cpu_core_ids.size(), cpu_controller_enabled_, file_system_, &error)) {
            CgroupTaskIsolation incomplete(path, file_system_, -1);
            std::string cleanup_error;
            (void)CleanupGroupSynchronously(&incomplete, &cleanup_error);
            return TaskIsolationPrepareResult::Failure(std::move(error));
        }
        const int attach_file =
            file_system_.OpenProcessFile(path / "cgroup.procs", &error);
        if (attach_file < 0) {
            CgroupTaskIsolation incomplete(path, file_system_, -1);
            std::string cleanup_error;
            (void)CleanupGroupSynchronously(&incomplete, &cleanup_error);
            return TaskIsolationPrepareResult::Failure(std::move(error));
        }
        return TaskIsolationPrepareResult::Success(
            std::make_unique<CgroupTaskIsolation>(path, file_system_, attach_file));
    }

    const std::vector<std::uint32_t> &available_cpu_ids() const {
        return available_cpu_ids_;
    }

    const std::filesystem::path &root() const { return options_.root; }

    std::uint64_t delegated_memory_bytes() const {
        return delegated_memory_bytes_;
    }

    bool supports_cpu_utilization() const { return cpu_controller_enabled_; }

  private:
    bool CleanupStaleGroups(std::string *error) {
        std::vector<std::filesystem::path> children;
        if (!file_system_.ListChildCgroups(options_.root, &children, error)) {
            return false;
        }
        for (const auto &child : children) {
            const std::string name = child.filename().string();
            if (name.rfind(kTaskPrefix, 0) != 0 &&
                name.rfind(kProbePrefix, 0) != 0) {
                *error = "delegated cgroup root contains an unrelated child: " +
                         name;
                return false;
            }
            CgroupTaskIsolation stale(child, file_system_, -1);
            if (!CleanupGroupSynchronously(&stale, error)) {
                return false;
            }
        }
        return true;
    }

    bool Probe(std::string *error) {
        const std::filesystem::path path =
            options_.root /
            (std::string(kProbePrefix) +
             std::to_string(static_cast<long long>(getpid())));
        if (!file_system_.CreateCgroup(path, error)) {
            return false;
        }
        CgroupTaskIsolation probe(path, file_system_, -1);
        if (!ConfigureGroup(path, effective_cpu_set_, effective_memory_nodes_,
                            1'048'576, 1, file_system_, error) ||
            !ConfigureCpuBudget(path, 0, available_cpu_ids_.size(), cpu_controller_enabled_, file_system_, error)) {
            std::string cleanup_error;
            (void)CleanupGroupSynchronously(&probe, &cleanup_error);
            return false;
        }
        const int attach_file =
            file_system_.OpenProcessFile(path / "cgroup.procs", error);
        if (attach_file < 0) {
            std::string cleanup_error;
            (void)CleanupGroupSynchronously(&probe, &cleanup_error);
            return false;
        }
        const bool attached = ProbeAttachFile(attach_file, error);
        (void)close(attach_file);
        if (!attached) {
            std::string cleanup_error;
            (void)CleanupGroupSynchronously(&probe, &cleanup_error);
            return false;
        }
        return CleanupGroupSynchronously(&probe, error);
    }

    CgroupV2TaskIsolatorOptions options_;
    CgroupV2FileSystem &file_system_;
    std::vector<std::uint32_t> available_cpu_ids_;
    std::string effective_cpu_set_;
    std::string effective_memory_nodes_;
    std::uint64_t delegated_memory_bytes_{0};
    bool cpu_controller_enabled_{false};
    std::mutex mutex_;
};

CgroupV2TaskIsolatorCreateResult CgroupV2TaskIsolator::Create(
    CgroupV2TaskIsolatorOptions options) {
    auto impl = std::make_unique<Impl>(std::move(options));
    std::string error;
    if (!impl->Initialize(&error)) {
        return {nullptr, std::move(error)};
    }
    return {std::unique_ptr<CgroupV2TaskIsolator>(
                new CgroupV2TaskIsolator(std::move(impl))),
            {}};
}

CgroupV2TaskIsolator::CgroupV2TaskIsolator(std::unique_ptr<Impl> impl)
    : impl_(std::move(impl)) {}

CgroupV2TaskIsolator::~CgroupV2TaskIsolator() = default;

TaskIsolationPrepareResult CgroupV2TaskIsolator::Prepare(
    const TaskIsolationRequest &request) {
    return impl_->Prepare(request);
}

const std::vector<std::uint32_t> &CgroupV2TaskIsolator::available_cpu_ids() const {
    return impl_->available_cpu_ids();
}

std::uint64_t CgroupV2TaskIsolator::delegated_memory_bytes() const {
    return impl_->delegated_memory_bytes();
}

const std::filesystem::path &CgroupV2TaskIsolator::root() const {
    return impl_->root();
}

bool CgroupV2TaskIsolator::supports_cpu_utilization() const {
    return impl_->supports_cpu_utilization();
}

bool CgroupV2TaskIsolatorCreateResult::ok() const {
    return isolator != nullptr && error.empty();
}

} // namespace drex::agent
