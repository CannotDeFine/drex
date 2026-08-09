#pragma once

#include "agent/task_isolator.h"

#include <fcntl.h>

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace drex::test {

class TestPreparedTaskIsolation final
    : public agent::PreparedTaskIsolation {
  public:
    explicit TestPreparedTaskIsolation(int attach_file)
        : attach_file_(attach_file) {}

    ~TestPreparedTaskIsolation() override { CloseAttachFile(); }

    [[nodiscard]] int attach_file_descriptor() const override {
        return attach_file_;
    }

    void CloseAttachFile() override {
        if (attach_file_ >= 0) {
            (void)close(attach_file_);
            attach_file_ = -1;
        }
    }

    [[nodiscard]] bool Kill(std::string *) override { return true; }

    [[nodiscard]] agent::TaskIsolationCleanupResult Cleanup() override {
        CloseAttachFile();
        return agent::TaskIsolationCleanupResult::Complete();
    }

  private:
    int attach_file_{-1};
};

class TestTaskIsolator final : public agent::TaskIsolator {
  public:
    [[nodiscard]] agent::TaskIsolationPrepareResult Prepare(
        const agent::TaskIsolationRequest &request) override {
        requests.push_back(request);
        const int attach_file = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (attach_file < 0) {
            return agent::TaskIsolationPrepareResult::Failure(
                "failed to open test task isolation sink");
        }
        return agent::TaskIsolationPrepareResult::Success(
            std::make_unique<TestPreparedTaskIsolation>(attach_file));
    }

    std::vector<agent::TaskIsolationRequest> requests;
};

} // namespace drex::test
