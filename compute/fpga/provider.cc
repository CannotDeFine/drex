#include "compute/provider_v1.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

#ifdef DREX_FPGA_CSIM
#include <vector>

extern "C" void drex_matmul(const float *, const float *, float *, unsigned, unsigned, unsigned, unsigned);
#else
#include "board.h"
#include <limits>
#include <xrt.h>
#include <xrt/xrt_bo.h>
#include <xrt/xrt_kernel.h>
#endif

namespace {

constexpr std::uint64_t kCapacity = 32ULL << 20; // Eight 4 MiB sessions, not reported HBM size.
constexpr unsigned kLimit = 512;

#ifndef DREX_FPGA_CSIM
// A shared virtual CU locks this UUID without taking the real CU. Keep it
// until the exclusive kernel context has taken over the driver's image lock.
class ImagePin {
    static constexpr unsigned kVirtualCu = std::numeric_limits<unsigned>::max();
    xclDeviceHandle device_;
    xrt::uuid id_;

  public:
    ImagePin(const xrt::device &device, const xrt::uuid &id)
        : device_(static_cast<xclDeviceHandle>(device)), id_(id) {
        drex::u55c::Require(xclOpenContext(device_, id_.get(), kVirtualCu, true) == 0,
                            "cannot lock active U55C image");
    }
    ImagePin(const ImagePin &) = delete;
    ImagePin &operator=(const ImagePin &) = delete;
    ~ImagePin() {
        (void)xclCloseContext(device_, id_.get(), kVirtualCu);
    }
};
#endif

struct Context {
#ifdef DREX_FPGA_CSIM
    static constexpr unsigned kHardware = 0;
    const std::string model{"DReX HLS C simulation"};
    const std::string uid{"drex-matmul-csim-0"};

    explicit Context(unsigned ordinal) {
        if (ordinal != 0) {
            throw std::invalid_argument("only C simulation ordinal 0 is defined");
        }
    }
#else
    static constexpr unsigned kHardware = 1;
    drex::u55c::Board board;
    const std::string model;
    const std::string uid;
    xrt::kernel kernel;
    int bank{};

    explicit Context(unsigned ordinal)
        : board(ordinal), model(board.model), uid(board.serial) {
        using drex::u55c::Require;
        const char *path = std::getenv("DREX_U55C_XCLBIN");
        Require(path != nullptr, "set DREX_U55C_XCLBIN to the installed DReX image");
        const auto image = drex::u55c::Image(path);
        const auto id = image.get_uuid();
        Require(board.device.get_xclbin_uuid() == id, "the active image does not match; refusing to reprogram");
        // Alveo XRT 2.14 does not implement register_xclbin. With the
        // matching image pinned, xocl skips the download; it rejects any
        // actual reprogramming (including force mode) while the pin is held.
        const ImagePin pin(board.device, id);
        Require(board.device.get_xclbin_uuid() == id && board.device.load_xclbin(image) == id,
                "cannot attach to pinned U55C image");
        kernel = xrt::kernel(board.device, id, "drex_matmul", xrt::kernel::cu_access_mode::exclusive);
        bank = kernel.group_id(0);
        Require(bank >= 0 && bank == kernel.group_id(1) && bank == kernel.group_id(2),
                "kernel arguments must share one memory bank");
    }
#endif
    std::uint64_t reserved{};
};

struct Buffer {
    Context &owner;
    const std::uint64_t elements;
#ifdef DREX_FPGA_CSIM
    std::vector<float> data;
    Buffer(Context &ctx, std::uint64_t size)
        : owner(ctx), elements(size), data(size) {}
#else
    xrt::bo data;
    Buffer(Context &ctx, std::uint64_t size)
        : owner(ctx), elements(size), data(ctx.board.device, size * sizeof(float), ctx.bank) {}
#endif
};

template <class Func>
int32_t Checked(Func fn) noexcept {
    try {
        fn();
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "drex_matmul: %s\n", error.what());
    } catch (...) {
        std::fputs("drex_matmul: unexpected backend failure\n", stderr);
    }
    return -1;
}

int32_t Open(const char *kind, uint32_t ordinal, void **out, DrexDeviceInfoV1 *info) {
    if (!kind || std::strcmp(kind, "fpga") != 0 || !out || !info) {
        return -1;
    }
    return Checked([&] {
        auto device = std::make_unique<Context>(ordinal);
        *info = {"fpga", Context::kHardware ? "Xilinx" : "DReX", device->model.c_str(), device->uid.c_str(),
                 kCapacity, Context::kHardware, 0};
        *out = device.release();
    });
}

void Close(void *context) {
    delete static_cast<Context *>(context);
}

int32_t Allocate(void *context, uint64_t count, void **out) {
    auto *device = static_cast<Context *>(context);
    if (!device || !count || !out || count > (kCapacity - device->reserved) / sizeof(float)) {
        return -1;
    }
    return Checked([&] {
        auto buffer = std::make_unique<Buffer>(*device, count);
        device->reserved += count * sizeof(float);
        *out = buffer.release();
    });
}

void Release(void *, void *buffer) {
    std::unique_ptr<Buffer> object(static_cast<Buffer *>(buffer));
    if (object) {
        object->owner.reserved -= object->elements * sizeof(float);
    }
}

bool Fits(void *context, const Buffer *buffer, uint64_t count) {
    return buffer && &buffer->owner == context && count && count <= buffer->elements;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): v1 defines the order of opaque handles.
int32_t Upload(void *context, void *buffer, const float *host, uint64_t count) {
    auto *to = static_cast<Buffer *>(buffer);
    if (!host || !Fits(context, to, count)) {
        return -1;
    }
    return Checked([&] {
        const auto bytes = count * sizeof(float);
#ifdef DREX_FPGA_CSIM
        std::memcpy(to->data.data(), host, bytes);
#else
        to->data.write(host, bytes, 0);
        to->data.sync(XCL_BO_SYNC_BO_TO_DEVICE, bytes, 0);
#endif
    });
}

int32_t Download(void *context, float *host, const void *buffer, uint64_t count) {
    const auto *from = static_cast<const Buffer *>(buffer);
    if (!host || !Fits(context, from, count)) {
        return -1;
    }
    return Checked([&] {
        const auto bytes = count * sizeof(float);
#ifdef DREX_FPGA_CSIM
        std::memcpy(host, from->data.data(), bytes);
#else
        auto data = from->data;
        data.sync(XCL_BO_SYNC_BO_FROM_DEVICE, bytes, 0);
        data.read(host, bytes, 0);
#endif
    });
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fixed provider_v1.h callback signature.
int32_t Multiply(void *context, const void *left, const void *right, void *output,
                 uint32_t first, uint32_t rows, uint32_t inner, uint32_t columns, uint64_t *elapsed) {
    const auto *a = static_cast<const Buffer *>(left);
    const auto *b = static_cast<const Buffer *>(right);
    auto *c = static_cast<Buffer *>(output);
    const auto end = uint64_t{first} + rows;
    if (end > kLimit || !rows || inner > kLimit || columns > kLimit ||
        c == a || c == b || !elapsed || !Fits(context, a, end * inner) ||
        !Fits(context, b, uint64_t{inner} * columns) || !Fits(context, c, end * columns)) {
        return -1;
    }
    *elapsed = 0; // DReX measures synchronous wall time, not enqueue time.
    return Checked([&] {
#ifdef DREX_FPGA_CSIM
        drex_matmul(a->data.data(), b->data.data(), c->data.data(), first, rows, inner, columns);
#else
        auto run = c->owner.kernel(a->data, b->data, c->data, first, rows, inner, columns);
        drex::u55c::Require(run.wait() == ERT_CMD_STATE_COMPLETED, "kernel did not complete successfully");
#endif
    });
}

} // namespace

extern "C" const DrexComputeProviderV1 *drex_compute_provider_v1() {
    static const DrexComputeProviderV1 api{DREX_COMPUTE_PROVIDER_ABI_V1, sizeof(DrexComputeProviderV1),
                                           Open, Close, Allocate, Release, Upload, Download, Multiply};
    return &api;
}
