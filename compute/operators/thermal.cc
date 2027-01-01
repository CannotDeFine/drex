// thermal.hotspot v1: the hottest 16x16 blocks of a thermal image.
//
// config: four little-endian uint32: width, height, threshold, count.
//         Sides are multiples of 16 up to 4096, at most 524288 pixels.
// input:  width * height little-endian uint16 samples, row by row.
// output: uint32 n, then n records of uint32 column, row (in blocks) and
//         mean. Hottest first, and only blocks with mean >= threshold.
//
// The portable version computes block sums as P x image x Q on the device,
// where P and Q add up groups of 16 rows and columns. A block sum is below
// 2^24, so FP32 products are exact and every device returns the same bytes.
#include "compute/operator_v1.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string_view>
#include <vector>

namespace {

constexpr std::uint32_t kBlock = 16;
constexpr std::uint32_t kMaxSide = 4096;
constexpr std::uint32_t kMaxPixels = 524288;
constexpr std::uint32_t kMaxCount = 256;
constexpr std::int32_t kInvalid = -1;
constexpr std::int32_t kDeviceFailure = -2;

struct Config {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t threshold;
    std::uint32_t count;
};

struct Record {
    std::uint32_t column;
    std::uint32_t row;
    std::uint32_t mean;
};

class Hotspot {
  public:
    explicit Hotspot(const Config &config)
        : config_(config), columns_(config.width / kBlock), rows_(config.height / kBlock),
          sums_(std::size_t{columns_} * rows_) {}
    virtual ~Hotspot() = default;
    Hotspot(const Hotspot &) = delete;
    Hotspot &operator=(const Hotspot &) = delete;

    std::int32_t Step(DrexOperatorCallV1 &call) {
        if (call.input_bytes != std::uint64_t{config_.width} * config_.height * sizeof(std::uint16_t)) {
            return kInvalid;
        }
        const auto result = Sum(static_cast<const unsigned char *>(call.input), call.step);
        if (result == DREX_OPERATOR_DONE) {
            Report(call);
        }
        return result;
    }

  protected:
    // Add up one part of the image. DREX_OPERATOR_DONE after the last part.
    virtual std::int32_t Sum(const unsigned char *image, std::uint32_t part) = 0;

    [[nodiscard]] std::uint16_t Pixel(const unsigned char *image, std::uint32_t x, std::uint32_t y) const {
        std::uint16_t value = 0;
        std::memcpy(&value, image + (std::size_t{y} * config_.width + x) * sizeof(value), sizeof(value));
        return value;
    }

    const Config config_;
    const std::uint32_t columns_;
    const std::uint32_t rows_;
    std::vector<std::uint32_t> sums_;

  private:
    void Report(DrexOperatorCallV1 &call) const {
        std::vector<std::uint32_t> order;
        for (std::uint32_t i = 0; i < sums_.size(); ++i) {
            if (sums_[i] / (kBlock * kBlock) >= config_.threshold) {
                order.push_back(i);
            }
        }
        const auto count = std::min<std::size_t>(order.size(), config_.count);
        std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(count), order.end(),
                          [this](auto a, auto b) { return sums_[a] == sums_[b] ? a < b : sums_[a] > sums_[b]; });
        auto *out = static_cast<unsigned char *>(call.output);
        const auto header = static_cast<std::uint32_t>(count);
        std::memcpy(out, &header, sizeof(header));
        for (std::size_t i = 0; i < count; ++i) {
            const Record record{order[i] % columns_, order[i] / columns_, sums_[order[i]] / (kBlock * kBlock)};
            std::memcpy(out + sizeof(header) + i * sizeof(record), &record, sizeof(record));
        }
        call.output_bytes = sizeof(header) + count * sizeof(Record);
    }
};

// Plain loops. Faster than three matrix transfers when the host is the device.
class HostHotspot final : public Hotspot {
  public:
    using Hotspot::Hotspot;

  private:
    std::int32_t Sum(const unsigned char *image, std::uint32_t part) override {
        constexpr std::uint32_t kRowsPerStep = 8;
        const auto first = part * kRowsPerStep;
        const auto last = std::min(rows_, first + kRowsPerStep);
        for (std::uint32_t row = first; row < last; ++row) {
            auto *sums = &sums_[std::size_t{row} * columns_];
            std::fill_n(sums, columns_, 0U);
            for (std::uint32_t y = row * kBlock; y < (row + 1) * kBlock; ++y) {
                for (std::uint32_t x = 0; x < config_.width; ++x) {
                    sums[x / kBlock] += Pixel(image, x, y);
                }
            }
        }
        return last == rows_ ? DREX_OPERATOR_DONE : DREX_OPERATOR_MORE;
    }
};

// Uses only the primitives every matrix device offers.
class DeviceHotspot final : public Hotspot {
  public:
    DeviceHotspot(const Config &config, const DrexPrimitivesV1 &api)
        : Hotspot(config), api_(api), height_(std::min(config.height, kTile)), width_(std::min(config.width, kTile)),
          image_(api), across_(api), down_(api), partial_(api), result_(api) {}

    [[nodiscard]] bool Prepare() {
        const auto across = width_ / kBlock;
        const auto down = height_ / kBlock;
        host_.assign(std::size_t{width_} * across, 0.0F);
        for (std::uint32_t x = 0; x < width_; ++x) {
            host_[std::size_t{x} * across + x / kBlock] = 1.0F;
        }
        if (!across_.Allocate(host_.size()) || api_.upload(api_.device, across_.Get(), host_.data(), host_.size()) != 0) {
            return false;
        }
        host_.assign(std::size_t{down} * height_, 0.0F);
        for (std::uint32_t y = 0; y < height_; ++y) {
            host_[std::size_t{y / kBlock} * height_ + y] = 1.0F;
        }
        return down_.Allocate(host_.size()) &&
               api_.upload(api_.device, down_.Get(), host_.data(), host_.size()) == 0 &&
               image_.Allocate(std::size_t{height_} * width_) && partial_.Allocate(std::size_t{height_} * across) &&
               result_.Allocate(std::size_t{down} * across);
    }

  private:
    static constexpr std::uint32_t kTile = 512;

    class Buffer {
      public:
        explicit Buffer(const DrexPrimitivesV1 &api) : api_(api) {}
        ~Buffer() {
            if (data_ != nullptr) {
                api_.release(api_.device, data_);
            }
        }
        Buffer(const Buffer &) = delete;
        Buffer &operator=(const Buffer &) = delete;
        [[nodiscard]] bool Allocate(std::size_t elements) { return api_.allocate(api_.device, elements, &data_) == 0; }
        [[nodiscard]] void *Get() const { return data_; }

      private:
        const DrexPrimitivesV1 &api_;
        void *data_{nullptr};
    };

    std::int32_t Sum(const unsigned char *image, std::uint32_t part) override {
        const auto tiles_across = (config_.width + width_ - 1) / width_;
        const auto tiles_down = (config_.height + height_ - 1) / height_;
        const auto left = part % tiles_across * width_;
        const auto top = part / tiles_across * height_;
        const auto across = width_ / kBlock;
        const auto down = height_ / kBlock;
        // The last tile of a side is padded with zeros and trimmed below.
        host_.assign(std::size_t{height_} * width_, 0.0F);
        const auto right = std::min(width_, config_.width - left);
        const auto bottom = std::min(height_, config_.height - top);
        for (std::uint32_t y = 0; y < bottom; ++y) {
            for (std::uint32_t x = 0; x < right; ++x) {
                host_[std::size_t{y} * width_ + x] = Pixel(image, left + x, top + y);
            }
        }
        if (api_.upload(api_.device, image_.Get(), host_.data(), host_.size()) != 0 ||
            api_.matmul(api_.device, image_.Get(), across_.Get(), partial_.Get(), height_, width_, across) != 0 ||
            api_.matmul(api_.device, down_.Get(), partial_.Get(), result_.Get(), down, height_, across) != 0 ||
            api_.download(api_.device, host_.data(), result_.Get(), std::size_t{down} * across) != 0) {
            return kDeviceFailure;
        }
        for (std::uint32_t row = 0; row < bottom / kBlock; ++row) {
            for (std::uint32_t column = 0; column < right / kBlock; ++column) {
                sums_[std::size_t{top / kBlock + row} * columns_ + left / kBlock + column] =
                    static_cast<std::uint32_t>(host_[std::size_t{row} * across + column]);
            }
        }
        return part + 1 == tiles_across * tiles_down ? DREX_OPERATOR_DONE : DREX_OPERATOR_MORE;
    }

    const DrexPrimitivesV1 &api_;
    const std::uint32_t height_;
    const std::uint32_t width_;
    Buffer image_;
    Buffer across_;
    Buffer down_;
    Buffer partial_;
    Buffer result_;
    std::vector<float> host_;
};

bool Parse(const void *data, std::uint64_t bytes, Config &config) {
    if (data == nullptr || bytes != sizeof(config)) {
        return false;
    }
    std::memcpy(&config, data, sizeof(config));
    const auto side = [](std::uint32_t value) { return value != 0 && value <= kMaxSide && value % kBlock == 0; };
    return side(config.width) && side(config.height) && config.width * config.height <= kMaxPixels &&
           config.count != 0 && config.count <= kMaxCount;
}

std::int32_t CreateHost(void *, const DrexPrimitivesV1 *, const void *data, std::uint64_t bytes, void **out) {
    Config config{};
    if (!Parse(data, bytes, config)) {
        return kInvalid;
    }
    try {
        std::unique_ptr<Hotspot> state = std::make_unique<HostHotspot>(config);
        *out = state.release();
        return 0;
    } catch (...) {
        return kDeviceFailure;
    }
}

std::int32_t CreateDevice(void *, const DrexPrimitivesV1 *primitives, const void *data, std::uint64_t bytes, void **out) {
    Config config{};
    if (primitives == nullptr || !Parse(data, bytes, config)) {
        return kInvalid;
    }
    try {
        auto state = std::make_unique<DeviceHotspot>(config, *primitives);
        if (!state->Prepare()) {
            return kDeviceFailure;
        }
        std::unique_ptr<Hotspot> base = std::move(state);
        *out = base.release();
        return 0;
    } catch (...) {
        return kDeviceFailure;
    }
}

void Destroy(void *state) { delete static_cast<Hotspot *>(state); }

std::int32_t Step(void *state, DrexOperatorCallV1 *call) {
    try {
        return static_cast<Hotspot *>(state)->Step(*call);
    } catch (...) {
        return kDeviceFailure;
    }
}

// One camera frame, because the time of this sample also ranks devices. One
// block is uniformly hot and one has a single saturated pixel.
struct Sample {
    Config config{640, 512, 200, 4};
    std::vector<std::uint16_t> image;
    std::array<std::uint32_t, 7> output{2, 2, 1, 900, 0, 0, 355};

    Sample() : image(std::size_t{config.width} * config.height, 100) {
        image[0] = 65535;
        for (std::size_t y = 16; y < 32; ++y) {
            std::fill_n(&image[y * config.width + 32], 16, std::uint16_t{900});
        }
    }
};

std::int32_t Open(const char *kind, std::uint32_t, const char *uid, void **context, DrexDeviceInfoV1 *) {
    static std::array<bool, 2> modes{false, true};
    if (uid == nullptr) {
        return kInvalid; // Needs a device that someone else drives.
    }
    *context = &modes[std::string_view(kind) == "cpu" ? 1 : 0];
    return 0;
}

const DrexOperatorV1 *Describe(void *context, std::uint32_t index) {
    static const Sample sample;
    const auto make = [](bool host) {
        return DrexOperatorV1{"thermal.hotspot", 1, host ? 1U : 0U, std::uint64_t{kMaxPixels} * sizeof(std::uint16_t), sizeof(std::uint32_t) + kMaxCount * sizeof(Record), host ? CreateHost : CreateDevice, Destroy, Step, {&sample.config, sizeof(sample.config)}, {sample.image.data(), sample.image.size() * sizeof(std::uint16_t)}, {sample.output.data(), sizeof(sample.output)}};
    };
    static const std::array<DrexOperatorV1, 2> operators{make(false), make(true)};
    return index == 0 ? &operators[*static_cast<const bool *>(context) ? 1 : 0] : nullptr;
}

} // namespace

extern "C" const DrexOperatorLibraryV1 *drex_operator_library_v1() {
    static const DrexOperatorLibraryV1 library{DREX_OPERATOR_ABI_V1, sizeof(DrexOperatorLibraryV1), Open,
                                               [](void *) {}, Describe};
    return &library;
}
