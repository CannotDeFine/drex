#include "compute/backend.h"

#include "common/control_limits.h"
#include "compute/provider_v1.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <array>
#include <stdexcept>
#include <utility>

namespace drex::compute {
namespace {

void Check(std::int32_t code, const char *operation) {
    if (code != 0) {
        throw std::runtime_error(std::string("compute provider ") + operation + " failed: " + std::to_string(code));
    }
}

std::string ReadText(const char *value, std::size_t limit) {
    if (value == nullptr || *value == '\0' || strnlen(value, limit + 1) > limit) {
        throw std::runtime_error("missing or too long provider identity");
    }
    const std::string result(value);
    if (std::any_of(result.begin(), result.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
        throw std::runtime_error("invalid provider identity");
    }
    return result;
}

struct Unload {
    void operator()(void *handle) const { (void)dlclose(handle); }
};

struct Driver {
    std::unique_ptr<void, Unload> module;
    const DrexComputeProviderV1 *api{nullptr};
    std::unique_ptr<void, void (*)(void *)> context{nullptr, nullptr};
};

class Provider final : public Backend {
  public:
    Provider(Target target, const std::string &path, std::uint32_t ordinal)
        : driver_(std::make_shared<Driver>()) {
        if (target.kind == Kind::kCpu || target.kind == Kind::kGpu || target.kind == Kind::kCustom) {
            throw std::invalid_argument("a provider must target FPGA, NPU, DPU or ASIC");
        }
        if (!std::filesystem::path(path).is_absolute() || !std::filesystem::is_regular_file(path)) {
            throw std::invalid_argument("provider must be an absolute path to a local library");
        }
        driver_->module.reset(dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL));
        if (!driver_->module) {
            throw std::runtime_error("cannot load compute provider");
        }
        const auto entry = reinterpret_cast<decltype(&drex_compute_provider_v1)>(
            dlsym(driver_->module.get(), "drex_compute_provider_v1"));
        const auto *api = entry == nullptr ? nullptr : entry();
        if (!api || api->abi_version != DREX_COMPUTE_PROVIDER_ABI_V1 ||
            api->struct_bytes < sizeof(DrexComputeProviderV1) ||
            !api->open || !api->close || !api->allocate || !api->release ||
            !api->upload || !api->download || !api->matmul) {
            throw std::runtime_error("invalid compute provider v1 interface");
        }
        driver_->api = api;
        const auto name = Target{target.kind}.Name();
        DrexDeviceInfoV1 info{};
        void *context = nullptr;
        Check(api->open(name.c_str(), ordinal, &context, &info), "open");
        driver_->context = {context, api->close};
        if (context == nullptr || ReadText(info.kind, 16) != name ||
            info.hardware_backed != (target.simulated ? 0U : 1U) || info.device_timer > 1 ||
            info.usable_bytes < kSessionBytes) {
            throw std::runtime_error("compute provider returned incompatible device, mode or capacity");
        }
        model_ = ReadText(info.model, control_limits::kMaximumModelBytes);
        board_ = BoardInfo{std::move(target), ReadText(info.vendor, control_limits::kMaximumVendorBytes),
                           ReadText(info.uid, 192), info.usable_bytes};
        timed_ = info.device_timer == 1;
    }

    std::string Model() const override { return model_; }
    std::optional<BoardInfo> Board() const override { return board_; }
    std::string TimingSource() const override { return timed_ ? "device-event" : "host"; }

    Memory Allocate(std::size_t count) override {
        Memory memory(nullptr, [owner = driver_](void *ptr) {
            owner->api->release(owner->context.get(), ptr);
        });
        void *buffer = nullptr;
        Check(driver_->api->allocate(driver_->context.get(), count, &buffer), "allocate");
        if (!buffer) {
            throw std::runtime_error("compute provider returned a null buffer");
        }
        memory.reset(buffer);
        return memory;
    }

    void Upload(void *destination, const float *source, std::size_t count) override {
        Check(driver_->api->upload(driver_->context.get(), destination, source, count), "upload");
    }

    void Download(float *destination, const void *source, std::size_t count) override {
        Check(driver_->api->download(driver_->context.get(), destination, source, count), "download");
    }

    void Matmul(const Slice &slice) override { (void)Run(slice); }

    std::chrono::nanoseconds TimedMatmul(const Slice &slice) override {
        if (!timed_) {
            return Backend::TimedMatmul(slice);
        }
        const auto ns = Run(slice);
        if (ns == 0 || ns > 60'000'000'000ULL) {
            throw std::runtime_error("compute provider returned invalid device time");
        }
        return std::chrono::nanoseconds(ns);
    }

    void Prepare() override {
        // Non-square inputs and a nonzero first row catch transposed data
        // and implementations that ignore the slice offset.
        auto a = Allocate(6);
        auto b = Allocate(6);
        auto c = Allocate(4);
        const float left[] = {1, 2, 3, 4, 5, 6};
        const float right[] = {7, 8, 9, 10, 11, 12};
        Upload(a.get(), left, 6);
        Upload(b.get(), right, 6);
        const std::array<float, 4> zeros{};
        Upload(c.get(), zeros.data(), zeros.size());
        for (const auto row : {1U, 0U}) {
            TimedMatmul({a.get(), b.get(), c.get(), {1, 3, 2}, row});
        }
        std::array<float, 4> result{};
        Download(result.data(), c.get(), result.size());
        if (result != std::array<float, 4>{58, 64, 139, 154}) {
            throw std::runtime_error("compute provider startup check failed");
        }
    }

  private:
    std::uint64_t Run(const Slice &slice) {
        std::uint64_t elapsed = 0;
        const auto &shape = slice.shape;
        Check(driver_->api->matmul(driver_->context.get(), slice.left, slice.right, slice.output,
                                   slice.first_row, shape.rows, shape.inner, shape.columns, &elapsed),
              "matmul");
        return elapsed;
    }

    std::shared_ptr<Driver> driver_;
    std::string model_;
    std::optional<BoardInfo> board_;
    bool timed_{false};
};

} // namespace

std::unique_ptr<Backend> LoadProvider(Target target, const std::string &path, std::uint32_t ordinal) {
    return std::make_unique<Provider>(std::move(target), path, ordinal);
}

} // namespace drex::compute
