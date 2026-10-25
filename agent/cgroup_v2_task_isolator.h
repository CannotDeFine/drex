#pragma once

#include "agent/task_isolator.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace drex::agent {

struct CgroupFileReadResult {
    bool success{false};
    std::string contents;
    std::string error;
};

class CgroupV2FileSystem {
  public:
    virtual ~CgroupV2FileSystem() = default;

    [[nodiscard]] virtual bool IsCgroupV2(const std::filesystem::path &root,
                                          std::string *error) const = 0;
    [[nodiscard]] virtual CgroupFileReadResult ReadFile(
        const std::filesystem::path &path) const = 0;
    [[nodiscard]] virtual bool WriteFile(const std::filesystem::path &path,
                                         std::string_view contents,
                                         std::string *error) const = 0;
    [[nodiscard]] virtual bool CreateCgroup(const std::filesystem::path &path,
                                            std::string *error) const = 0;
    [[nodiscard]] virtual bool RemoveCgroup(const std::filesystem::path &path,
                                            std::string *error) const = 0;
    [[nodiscard]] virtual bool ListChildCgroups(
        const std::filesystem::path &root,
        std::vector<std::filesystem::path> *children,
        std::string *error) const = 0;
    [[nodiscard]] virtual int OpenProcessFile(
        const std::filesystem::path &path, std::string *error) const = 0;
};

struct CgroupV2TaskIsolatorOptions {
    std::filesystem::path root;
    std::uint32_t pids_limit{256};
    CgroupV2FileSystem *file_system{nullptr};
};

struct CgroupV2TaskIsolatorCreateResult;

class CgroupV2TaskIsolator final : public TaskIsolator {
  public:
    // Probe an exclusively delegated cgroup v2 subtree and clean stale task
    // groups before admission. This mutates only the supplied subtree and fails
    // closed when delegation, control-file access, or attachment is unavailable.
    static CgroupV2TaskIsolatorCreateResult Create(
        CgroupV2TaskIsolatorOptions options);

    ~CgroupV2TaskIsolator() override;

    CgroupV2TaskIsolator(const CgroupV2TaskIsolator &) = delete;
    CgroupV2TaskIsolator &operator=(const CgroupV2TaskIsolator &) = delete;

    [[nodiscard]] TaskIsolationPrepareResult Prepare(
        const TaskIsolationRequest &request) override;
    [[nodiscard]] const std::vector<std::uint32_t> &available_cpu_ids() const;
    [[nodiscard]] std::uint64_t delegated_memory_bytes() const;
    [[nodiscard]] const std::filesystem::path &root() const;
    // CPU-time caps additionally require the optional delegated cpu controller.
    [[nodiscard]] bool supports_cpu_utilization() const;

  private:
    class Impl;
    explicit CgroupV2TaskIsolator(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl_;
};

struct CgroupV2TaskIsolatorCreateResult {
    std::unique_ptr<CgroupV2TaskIsolator> isolator;
    std::string error;

    [[nodiscard]] bool ok() const;
};

} // namespace drex::agent
