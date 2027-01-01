#pragma once

#include "compute/backend.h"
#include "compute/operator_v1.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace drex::compute {

// One open operator of one session. Not thread safe: the Agent serializes
// every use of its device.
class OperatorInstance {
  public:
    virtual ~OperatorInstance() = default;
    // Start a call. The input is copied and a previous call is dropped.
    virtual void Begin(std::string_view input) = 0;
    // Run one bounded step. Returns true once the output is complete.
    virtual bool Step() = 0;
    virtual std::string TakeOutput() = 0;
};

struct OperatorInfo {
    std::string name;
    std::uint32_t version;
    bool native;
    // Fastest checked run of the built-in sample on this device.
    std::chrono::nanoseconds sample_time;
};

// The operators of one Agent device. The set is fixed before registration.
class OperatorRegistry {
  public:
    // A device without matrix primitives, described by its operator library.
    static std::unique_ptr<Backend> MakeDevice(Target target, const std::string &path, std::uint32_t ordinal);

    // Attach libraries to an existing device.
    OperatorRegistry(Backend &backend, const std::string &kind, std::uint32_t ordinal);
    ~OperatorRegistry();
    OperatorRegistry(const OperatorRegistry &) = delete;
    OperatorRegistry &operator=(const OperatorRegistry &) = delete;

    // Open a library and verify every operator against its own sample.
    // An operator already offered by an earlier library is an error.
    void Load(const std::string &path);
    [[nodiscard]] const std::vector<OperatorInfo> &List() const { return info_; }
    [[nodiscard]] std::unique_ptr<OperatorInstance> Open(const std::string &name, std::uint32_t version,
                                                         std::string_view config) const;

  private:
    struct Library;
    struct Entry {
        std::shared_ptr<Library> library;
        const DrexOperatorV1 *api;
    };
    std::unique_ptr<OperatorInstance> Create(const Entry &entry, std::string_view config) const;
    std::chrono::nanoseconds Verify(const Entry &entry) const;

    Backend &backend_;
    std::string kind_;
    std::uint32_t ordinal_;
    std::vector<Entry> entries_;
    std::vector<OperatorInfo> info_;
};

} // namespace drex::compute
