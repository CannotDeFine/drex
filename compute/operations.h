#pragma once

#include "compute/backend.h"
#include "compute/operator_registry.h"
#include "drex/compute/v1/compute.pb.h"

#include <cstdint>
#include <exception>
#include <optional>
#include <vector>

namespace drex::compute {

// One live lease, serialized by the owning Agent. At most one in-flight event.
class Operations {
  public:
    explicit Operations(Backend &backend, const OperatorRegistry *operators = nullptr)
        : backend_(backend), operators_(operators) {}
    // A snapshot owns every score it needs. It may outlive both the
    // session and the device lock; finish the reply after unlocking.
    struct Ranking {
        std::vector<float> scores;
        std::uint32_t queries;
        std::uint32_t count;
        void WriteTo(v1::ComputeResponse &reply) const;
    };
    [[nodiscard]] std::optional<Ranking> Execute(const v1::ComputeRequest &request, v1::ComputeResponse &reply);
    [[nodiscard]] bool HasWork() const;
    [[nodiscard]] bool IsSearch() const { return pending_ && pending_->rank.count() != 0; }
    [[nodiscard]] bool HasLocalWaiter() const {
        return pending_ && (pending_->return_product || pending_->operator_call || IsSearch());
    }
    [[nodiscard]] std::uint32_t SharedSliceRows(bool cuda) const;
    [[nodiscard]] bool WaitingFor(std::uint64_t event) const;
    // Work is advanced by a single device dispatcher, never by an RPC waiter.
    [[nodiscard]] std::chrono::nanoseconds RunSlice(std::uint32_t max_rows, bool contended = false);

  private:
    struct Buffer {
        Memory data;
        std::size_t size;
        bool initialized{false};
    };

    Buffer &Lookup(std::uint32_t id);
    void Submit(const v1::Matmul &op, const google::protobuf::RepeatedField<float> *left = nullptr,
                std::uint32_t steps = 1);
    void Download(std::uint32_t id, v1::ComputeResponse &reply);
    void Submit(const v1::Search &search);
    Ranking CollectScores(const v1::TopK &op, std::uint32_t queries = 1);

    Backend &backend_;
    const OperatorRegistry *operators_;
    std::unique_ptr<OperatorInstance> operator_;
    std::vector<Buffer> buffers_;
    std::size_t bytes_{0};
    std::uint64_t event_{0};
    struct Pending {
        std::vector<v1::Matmul> products;
        v1::TopK rank;
        std::size_t next{0};
        std::uint32_t row{0};
        std::exception_ptr error{};
        std::chrono::nanoseconds elapsed{};
        std::chrono::nanoseconds contended{};
        std::uint32_t slices{0};
        bool return_product{false};
        bool operator_call{false};
        bool operator_done{false};
    };
    std::optional<Pending> pending_;
};

} // namespace drex::compute
