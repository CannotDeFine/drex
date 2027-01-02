#pragma once

#include "compute/target.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace drex::compute {

class NoCapacity final : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

// Synchronous transfers, one asynchronous operation in flight per device.
// A session is single-client and is not thread safe.
class Device {
  public:
    struct Buffer {
        std::string session;
        std::uint32_t id;
    };
    struct Event {
        std::string session;
        std::uint64_t id;
    };
    struct Metrics {
        std::uint64_t compute_ns;
        std::uint32_t slices;
        std::string timer; // Empty if the Agent does not report timings.
    };
    struct Match {
        std::uint32_t index;
        float score;
    };
    struct SearchResult {
        std::vector<Match> matches;
        Metrics products;
    };
    struct Transform {
        Buffer input;
        Buffer weights;
        Buffer output;
        Shape shape;
    };
    struct Product {
        std::vector<float> values;
        Metrics metrics;
    };
    struct OperatorResult {
        std::string output;
        Metrics metrics;
    };

    explicit Device(Kind kind, const std::string &controller = "127.0.0.1:8070",
                    std::uint32_t weight = 100);
    explicit Device(Target target, const std::string &controller = "127.0.0.1:8070",
                    std::uint32_t weight = 100);
    // Called synchronously after submission, even when still queued. The
    // caller may copy the task ID, but the Device is not yet ready for use.
    // Automatic selection only announces the assigned session, never a
    // pending attempt withdrawn without a placement.
    using OnSubmitted = std::function<void(const std::string &)>;
    Device(Target target, const std::string &controller, std::uint32_t weight, const OnSubmitted &on_submitted);
    ~Device();
    Device(const Device &) = delete;
    Device &operator=(const Device &) = delete;

    const std::string &TaskId() const;
    const std::string &NodeId() const;
    const std::string &DeviceName() const;
    const std::string &Model() const;
    // "direct" or "relay". Fixed before the first data is sent.
    [[nodiscard]] std::string_view DataPathName() const;

    [[nodiscard]] Buffer Allocate(std::uint32_t elements);
    void Upload(const Buffer &buffer, const std::vector<float> &values);
    [[nodiscard]] Event Matmul(const Buffer &a, const Buffer &b, const Buffer &out,
                               Shape shape);
    void Wait(const Event &event);
    [[nodiscard]] Metrics WaitWithMetrics(const Event &event);
    [[nodiscard]] std::vector<float> Download(const Buffer &buffer);
    [[nodiscard]] Product Apply(const Transform &plan, const std::vector<float> &input);
    // For multiple steps, the weights must be square. Both non-weight
    // buffers are scratch; the returned values are the final state.
    [[nodiscard]] Product Apply(const Transform &plan, const std::vector<float> &input, std::uint32_t steps);
    // For a Target with needs set, which then offers none of the matrix
    // calls. Open once, then run any number of inputs in order. The device
    // keeps whatever the configuration prepared, such as a model.
    void OpenOperator(const std::string &config);
    [[nodiscard]] OperatorResult RunOperator(const std::string &input);
    [[nodiscard]] bool SupportsFusedApply() const;
    // Latest successful Wait/Apply advice: "drain", "priority" or empty.
    [[nodiscard]] std::string_view LastYieldHint() const;
    [[nodiscard]] std::vector<Match> TopK(const std::vector<Buffer> &scores, std::uint32_t parts,
                                          std::uint32_t count);
    void Release();

  private:
    friend class VectorIndex;
    bool SupportsSearch() const;
    struct SearchPlan {
        const std::vector<Buffer> &bank;
        const std::vector<Buffer> &queries;
        const std::vector<Buffer> &scores;
        std::uint32_t query_count;
    };
    SearchResult Search(SearchPlan plan, const std::vector<float> &values, std::uint32_t count);
    struct Session;
    std::unique_ptr<Session> session_;
};

} // namespace drex::compute
