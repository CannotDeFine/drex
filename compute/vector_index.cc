#include "compute/vector_index.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace drex::compute {
namespace {
constexpr auto kSide = static_cast<std::uint32_t>(kMaxDimension);

void Prepare(float *values, std::uint32_t size, VectorIndex::Metric metric) {
    if (metric == VectorIndex::Metric::kDot) {
        if (!std::all_of(values, values + size, [](float value) { return std::isfinite(value); })) {
            throw std::invalid_argument("dot product requires finite FP32 vectors");
        }
        return;
    }
    double squared = 0;
    for (std::uint32_t i = 0; i < size; ++i) {
        squared += static_cast<double>(values[i]) * values[i];
    }
    if (!(squared > 0) || !std::isfinite(squared)) {
        throw std::invalid_argument("cosine vectors must be finite with nonzero norm");
    }
    const auto scale = 1.0 / std::sqrt(squared);
    for (std::uint32_t i = 0; i < size; ++i) {
        values[i] = static_cast<float>(values[i] * scale);
    }
}

std::uint32_t Width(std::uint32_t total, std::uint32_t offset) {
    return std::min(kSide, total - offset);
}
} // namespace

void VectorIndex::CheckLayout(std::uint32_t rows, std::uint32_t dimensions, std::uint32_t count) {
    CheckLayout({rows, dimensions}, count);
}

void VectorIndex::CheckLayout(Layout layout, std::uint32_t count) {
    const auto [rows, dimensions, query_batch, metric] = layout;
    if (metric != Metric::kCosine && metric != Metric::kDot) {
        throw std::invalid_argument("invalid ranking metric");
    }
    if (query_batch == 0 || query_batch > kMaxQueryBatch) {
        throw std::invalid_argument("query batch must be 1..32");
    }
    if (rows == 0 || dimensions == 0 || rows > kSide * kMaxScoreBuffers ||
        dimensions > kSide * kMaxParts || count == 0 || count > rows || count > kMaxRanked) {
        throw std::invalid_argument("invalid search layout (dimensions 1..4096, top-k 1..min(64,rows))");
    }
    const auto parts = (dimensions + kSide - 1) / kSide;
    const auto tiles = ((rows + kSide - 1) / kSide) * parts;
    const std::size_t elements = rows * dimensions + query_batch * (dimensions + rows * parts);
    if (tiles > kMaxScoreBuffers || 2 * tiles + parts > kMaxBuffers ||
        elements > kSessionBytes / sizeof(float)) {
        throw std::invalid_argument("candidate bank exceeds one compute session; reduce rows, dimensions or query batch");
    }
}

VectorIndex::VectorIndex(Target target, const std::string &controller, std::uint32_t weight,
                         Layout layout, std::vector<float> candidates)
    : VectorIndex(std::move(target), controller, weight, layout, std::move(candidates), {}) {}

VectorIndex::VectorIndex(Target target, const std::string &controller, std::uint32_t weight,
                         Layout layout, std::vector<float> candidates, const Device::OnSubmitted &on_submitted)
    : rows_(layout.rows), dimensions_(layout.dimensions), query_batch_(layout.query_batch), metric_(layout.metric) {
    const auto [rows, dimensions, query_batch, metric] = layout;
    CheckLayout(layout, 1);
    if (candidates.size() != static_cast<std::size_t>(rows) * dimensions) {
        throw std::invalid_argument("candidate bank length mismatch");
    }
    for (std::uint32_t i = 0; i < rows; ++i) {
        Prepare(candidates.data() + static_cast<std::size_t>(i) * dimensions, dimensions, metric);
    }
    target.require_ranking = true;
    target.require_query_batch = query_batch > 1;
    device_ = std::make_unique<Device>(std::move(target), controller, weight, on_submitted);
    for (std::uint32_t start = 0; start < dimensions; start += kSide) {
        queries_.push_back(device_->Allocate(Width(dimensions, start) * query_batch));
    }
    for (std::uint32_t row = 0; row < rows; row += kSide) {
        const auto height = Width(rows, row);
        for (std::uint32_t start = 0; start < dimensions; start += kSide) {
            const auto width = Width(dimensions, start);
            std::vector<float> block(static_cast<std::size_t>(height) * width);
            for (std::uint32_t i = 0; i < height; ++i) {
                std::copy_n(candidates.data() + static_cast<std::size_t>(row + i) * dimensions + start, width,
                            block.data() + static_cast<std::size_t>(i) * width);
            }
            auto data = device_->Allocate(height * width);
            device_->Upload(data, block);
            bank_.push_back(std::move(data));
            tiles_.push_back({start / kSide, {height, width, query_batch}});
            scores_.push_back(device_->Allocate(height * query_batch));
        }
    }
}

VectorIndex::Result VectorIndex::Search(std::vector<float> query, std::uint32_t count) {
    CheckLayout({rows_, dimensions_, query_batch_, metric_}, count);
    if (query.size() != static_cast<std::size_t>(dimensions_) * query_batch_) {
        throw std::invalid_argument("query dimension mismatch");
    }
    for (std::size_t row = 0; row < query_batch_; ++row) {
        Prepare(query.data() + row * dimensions_, dimensions_, metric_);
    }
    if (query_batch_ > 1) {
        // The right operand is dimensions x queries. Each run of 512
        // dimensions is contiguous for the corresponding candidate tile.
        std::vector<float> transposed(query.size());
        for (std::size_t i = 0; i < dimensions_; ++i) {
            for (std::size_t j = 0; j < query_batch_; ++j) {
                transposed[i * query_batch_ + j] = query[j * dimensions_ + i];
            }
        }
        query.swap(transposed);
    }
    auto result = device_->SupportsSearch() ? device_->Search({bank_, queries_, scores_, query_batch_}, query, count)
                                            : SearchByTile(query, count);
    for (const auto &match : result.matches) {
        if (match.index >= rows_) {
            throw std::runtime_error("invalid candidate index in search result");
        }
    }
    return result;
}

VectorIndex::Result VectorIndex::SearchByTile(const std::vector<float> &query, std::uint32_t count) {
    for (std::uint32_t start = 0; start < dimensions_; start += kSide) {
        const auto begin = query.begin() + start;
        device_->Upload(queries_[start / kSide], {begin, begin + Width(dimensions_, start)});
    }
    Result result{};
    for (std::size_t i = 0; i < tiles_.size(); ++i) {
        const auto &tile = tiles_[i];
        const auto event = device_->Matmul(bank_[i], queries_[tile.part], scores_[i], tile.shape);
        const auto metrics = device_->WaitWithMetrics(event);
        result.products.compute_ns += metrics.compute_ns;
        result.products.slices += metrics.slices;
        result.products.timer = metrics.timer;
    }
    result.matches = device_->TopK(scores_, static_cast<std::uint32_t>(queries_.size()), count);
    return result;
}

} // namespace drex::compute
