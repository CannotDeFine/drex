#pragma once

#include "compute/target.h"

#include <chrono>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace drex::compute {

// Device handles need not be CPU-addressable pointers. Only the owning
// backend may interpret a handle or add an offset to an address.
using Memory = std::unique_ptr<void, std::function<void(void *)>>;

struct Slice {
    const void *left;
    const void *right;
    void *output;
    Shape shape;
    std::uint32_t first_row{0};
};

struct BoardInfo {
    Target target;
    std::string vendor;
    std::string uid;
    std::uint64_t usable_bytes;
};

class Backend {
  public:
    virtual ~Backend() = default;
    virtual std::string Model() const = 0;
    virtual std::string GpuUuid() const { return {}; }
    virtual std::optional<BoardInfo> Board() const { return std::nullopt; }
    // False for a device driven only by an operator library.
    virtual bool HasPrimitives() const { return true; }
    // Load device kernels before the Agent advertises readiness.
    virtual void Prepare() {}
    virtual Memory Allocate(std::size_t count) = 0;
    virtual void Upload(void *destination, const float *source, std::size_t count) = 0;
    virtual void Download(float *destination, const void *source, std::size_t count) = 0;
    // Returns only after the operation has completed on this device.
    virtual void Matmul(const Slice &slice) = 0;
    // Timed calls are serialized by the device dispatcher.
    virtual std::chrono::nanoseconds TimedMatmul(const Slice &slice) {
        const auto start = std::chrono::steady_clock::now();
        Matmul(slice);
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start);
    }
    virtual std::string TimingSource() const { return "host"; }
};

std::unique_ptr<Backend> MakeBackend(const std::string &device);
std::unique_ptr<Backend> MakeBackend(const std::string &device, std::uint32_t ordinal);
std::unique_ptr<Backend> LoadProvider(Target target, const std::string &path, std::uint32_t ordinal);

} // namespace drex::compute
