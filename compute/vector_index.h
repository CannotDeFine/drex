#pragma once

#include "compute/device.h"

namespace drex::compute {

// A bounded, exact cosine or inner-product scan over a resident FP32 bank.
// Single-client, with the same lease policy as Device.
class VectorIndex {
  public:
    using Result = Device::SearchResult;
    enum class Metric : std::uint8_t {
        kCosine,
        kDot,
    };

    static void CheckLayout(std::uint32_t rows, std::uint32_t dimensions, std::uint32_t count);
    struct Layout {
        std::uint32_t rows;
        std::uint32_t dimensions;
        std::uint32_t query_batch{1};
        Metric metric{Metric::kCosine};
    };
    static void CheckLayout(Layout layout, std::uint32_t count);
    VectorIndex(Target target, const std::string &controller, std::uint32_t weight,
                Layout layout, std::vector<float> candidates);
    VectorIndex(Target target, const std::string &controller, std::uint32_t weight,
                Layout layout, std::vector<float> candidates, const Device::OnSubmitted &on_submitted);
    // Pass query_batch contiguous row vectors. Matches are grouped in
    // input order with exactly count results per vector.
    [[nodiscard]] Result Search(std::vector<float> query, std::uint32_t count);
    const std::string &TaskId() const { return device_->TaskId(); }
    const std::string &NodeId() const { return device_->NodeId(); }
    [[nodiscard]] std::string_view DataPathName() const { return device_->DataPathName(); }
    const std::string &DeviceName() const { return device_->DeviceName(); }
    [[nodiscard]] std::size_t CallsPerQuery() const {
        return device_->SupportsSearch() ? 1 : queries_.size() + 2 * tiles_.size() + 1;
    }
    void Release() { device_->Release(); }

  private:
    struct Tile {
        std::uint32_t part;
        Shape shape;
    };
    std::uint32_t rows_;
    std::uint32_t dimensions_;
    std::uint32_t query_batch_;
    Metric metric_;
    std::unique_ptr<Device> device_;
    std::vector<Device::Buffer> queries_;
    std::vector<Tile> tiles_;
    std::vector<Device::Buffer> bank_;
    std::vector<Device::Buffer> scores_;
    Result SearchByTile(const std::vector<float> &query, std::uint32_t count);
};

} // namespace drex::compute
