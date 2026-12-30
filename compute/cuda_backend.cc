#include "compute/backend.h"

#include <cublas_v2.h>
#include <cuda_runtime_api.h>

#include <cmath>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <vector>

namespace drex::compute {
namespace {

std::string GpuIdentity(const cudaUUID_t &uuid) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result = "GPU-";
    bool present = false;
    for (std::size_t i = 0; i < sizeof(uuid.bytes); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) {
            result += '-';
        }
        const auto byte = static_cast<unsigned char>(uuid.bytes[i]);
        present = present || byte != 0;
        result += hex[byte >> 4U];
        result += hex[byte & 15U];
    }
    if (!present) {
        throw std::runtime_error("CUDA device did not supply a GPU UUID");
    }
    return result;
}

void Check(cudaError_t status) {
    if (status != cudaSuccess) {
        throw std::runtime_error(std::string("CUDA: ") + cudaGetErrorString(status));
    }
}

void Check(cublasStatus_t status) {
    if (status != CUBLAS_STATUS_SUCCESS) {
        throw std::runtime_error("cuBLAS status " + std::to_string(status));
    }
}

using Event = std::unique_ptr<std::remove_pointer_t<cudaEvent_t>, decltype(&cudaEventDestroy)>;

Event MakeEvent() {
    cudaEvent_t event{};
    Check(cudaEventCreate(&event));
    return {event, &cudaEventDestroy};
}

struct Timers {
    Event start{MakeEvent()};
    Event stop{MakeEvent()};
};

class Cuda final : public Backend {
  public:
    explicit Cuda(std::uint32_t ordinal) {
        int count = 0;
        Check(cudaGetDeviceCount(&count));
        if (count <= 0 || ordinal >= static_cast<std::uint32_t>(count)) {
            throw std::invalid_argument("CUDA ordinal is outside the visible device list");
        }
        ordinal_ = static_cast<int>(ordinal);
        Bind();
        cudaDeviceProp properties{};
        Check(cudaGetDeviceProperties(&properties, ordinal_));
        model_ = properties.name;
        uuid_ = GpuIdentity(properties.uuid);
        cublasHandle_t handle{};
        Check(cublasCreate(&handle));
        handle_.reset(handle);
    }

    ~Cuda() override { (void)cudaSetDevice(ordinal_); }

    std::string Model() const override { return model_; }
    std::string GpuUuid() const override { return uuid_; }
    std::string TimingSource() const override { return "cuda-event"; }

    void Prepare() override {
        // cuBLAS can load different kernels for a dot product and for GEMM.
        // Charge neither context initialization nor this startup probe to a client.
        constexpr std::uint32_t side = 128;
        const std::vector<float> ones(static_cast<std::size_t>(side) * side, 1.0F);
        auto input = Allocate(ones.size());
        auto output = Allocate(ones.size());
        Upload(input.get(), ones.data(), ones.size());
        for (const auto shape : {Shape{1, 2, 1}, Shape{32, side, side}, Shape{side, side, side}}) {
            TimedMatmul({input.get(), input.get(), output.get(), shape});
            float probe = 0;
            Download(&probe, output.get(), 1);
            if (probe != static_cast<float>(shape.inner)) {
                throw std::runtime_error("cuBLAS startup check failed");
            }
        }
    }

    Memory Allocate(std::size_t count) override {
        Bind();
        void *data = nullptr;
        Check(cudaMalloc(&data, count * sizeof(float)));
        return {data, [device = ordinal_](void *ptr) {
                    (void)cudaSetDevice(device);
                    (void)cudaFree(ptr);
                }};
    }

    void Upload(void *destination, const float *source, std::size_t count) override {
        Bind();
        Check(cudaMemcpy(destination, source, count * sizeof(float), cudaMemcpyHostToDevice));
    }

    void Download(float *destination, const void *source, std::size_t count) override {
        Bind();
        Check(cudaMemcpy(destination, source, count * sizeof(float), cudaMemcpyDeviceToHost));
    }

    void Matmul(const Slice &slice) override {
        Bind();
        EnqueueMatmul(slice);
        Check(cudaDeviceSynchronize());
    }

    std::chrono::nanoseconds TimedMatmul(const Slice &slice) override {
        Bind();
        if (!timers_) {
            timers_.emplace();
        }
        const auto &events = timers_.value();
        cudaStream_t stream{};
        Check(cublasGetStream(handle_.get(), &stream));
        Check(cudaEventRecord(events.start.get(), stream));
        EnqueueMatmul(slice);
        Check(cudaEventRecord(events.stop.get(), stream));
        Check(cudaEventSynchronize(events.stop.get()));
        float ms = 0;
        Check(cudaEventElapsedTime(&ms, events.start.get(), events.stop.get()));
        if (!std::isfinite(ms) || ms <= 0) {
            throw std::runtime_error("invalid CUDA event duration");
        }
        return std::chrono::round<std::chrono::nanoseconds>(std::chrono::duration<double, std::milli>(ms));
    }

  private:
    // CUDA's current device is per host thread. Transfers, dispatch and
    // buffer reclamation can all run on different Agent threads.
    void Bind() const { Check(cudaSetDevice(ordinal_)); }

    void EnqueueMatmul(const Slice &slice) {
        const auto shape = slice.shape;
        const auto first = static_cast<std::size_t>(slice.first_row);
        const auto *a = static_cast<const float *>(slice.left) + first * shape.inner;
        const auto *b = static_cast<const float *>(slice.right);
        auto *c = static_cast<float *>(slice.output) + first * shape.columns;
        const auto rows = static_cast<int>(shape.rows);
        const auto columns = static_cast<int>(shape.columns);
        const auto inner = static_cast<int>(shape.inner);
        const float alpha = 1.0F;
        const float beta = 0.0F;
        // cuBLAS is column-major. Row-major C = AB is stored as C^T = B^T A^T.
        Check(cublasSgemm(handle_.get(), CUBLAS_OP_N, CUBLAS_OP_N, columns, rows,
                          inner, &alpha, b, columns, a, inner, &beta, c, columns));
    }

    int ordinal_{0};
    std::string model_;
    std::string uuid_;
    std::unique_ptr<std::remove_pointer_t<cublasHandle_t>, decltype(&cublasDestroy)>
        handle_{nullptr, &cublasDestroy};
    std::optional<Timers> timers_;
};

} // namespace

// Private factory for the matching DReX build, not a vendor ABI. The host
// keeps this image resident for the lifetime of all device buffer deleters.
extern "C" void drex_compute_cuda_backend_v1(std::uint32_t ordinal, std::unique_ptr<Backend> &output) {
    output = std::make_unique<Cuda>(ordinal);
}

} // namespace drex::compute
