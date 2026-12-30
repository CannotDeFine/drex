#include "compute/backend.h"

#include <algorithm>
#include <stdexcept>

#if !defined(DREX_PORTABLE_CPU) && defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#define DREX_HAS_AVX2_KERNEL 1
#include <cstring>
#include <immintrin.h>
#endif

#ifdef DREX_COMPUTE_CUDA
#include <dlfcn.h>
#include <filesystem>
#endif

namespace drex::compute {

namespace {

#ifdef DREX_HAS_AVX2_KERNEL
// One vector per row for narrow products and a pair of 8-lane
// vectors on wide products. Keep each result in a register and accumulate
// in the portable loop's k order. The rest of the Agent needs no AVX2.
template <int lanes, bool pair = false>
__attribute__((target("avx2"))) int RunTiles(const Slice &slice) {
    const auto rows = static_cast<int>(slice.shape.rows);
    const auto columns = static_cast<int>(slice.shape.columns);
    const auto inner = static_cast<int>(slice.shape.inner);
    const auto first = static_cast<std::size_t>(slice.first_row);
    const auto *a = static_cast<const float *>(slice.left) + first * slice.shape.inner;
    const auto *b = static_cast<const float *>(slice.right);
    auto *c = static_cast<float *>(slice.output) + first * slice.shape.columns;
    constexpr int height = 4;
    // Use a typedef: GCC can ignore a dependent vector_size on a using
    // alias. Row starts need not be aligned, including on partial tails.
    typedef float Vector __attribute__((vector_size(lanes * sizeof(float))));
    static_assert(sizeof(Vector) == lanes * sizeof(float));
    constexpr int width = pair ? 2 * lanes : lanes;
    int i = 0;
    for (; i + height <= rows; i += height) {
        for (int offset = 0; offset < columns; offset += width) {
            // For a short tail, recompute part of the preceding tile. The
            // output never aliases either input, and no padding is required.
            const int j = std::min(offset, columns - width);
            Vector low[height]{};
            Vector high[height]{};
            for (int k = 0; k < inner; ++k) {
                const auto *weights = b + static_cast<std::ptrdiff_t>(k) * columns + j;
                Vector left;
                Vector right;
                if constexpr (pair) {
                    left = _mm256_loadu_ps(weights);
                    right = _mm256_loadu_ps(weights + lanes);
                } else {
                    std::memcpy(&left, weights, sizeof(Vector));
                }
                for (int x = 0; x < height; ++x) {
                    const auto value = a[(i + x) * inner + k];
                    low[x] += value * left;
                    if constexpr (pair) {
                        high[x] += value * right;
                    }
                }
            }
            for (int x = 0; x < height; ++x) {
                auto *result = c + static_cast<std::ptrdiff_t>(i + x) * columns + j;
                std::memcpy(result, &low[x], sizeof(Vector));
                if constexpr (pair) {
                    std::memcpy(result + lanes, &high[x], sizeof(Vector));
                }
            }
        }
    }
    return i;
}
#endif

class Cpu final : public Backend {
  public:
    std::string Model() const override { return "CPU"; }

    Memory Allocate(std::size_t count) override {
        return {new float[count], [](void *data) { delete[] static_cast<float *>(data); }};
    }

    void Upload(void *destination, const float *source, std::size_t count) override {
        std::copy_n(source, count, static_cast<float *>(destination));
    }

    void Download(float *destination, const void *source, std::size_t count) override {
        std::copy_n(static_cast<const float *>(source), count, destination);
    }

    void Matmul(const Slice &slice) override {
        const auto shape = slice.shape;
        const auto first = static_cast<std::size_t>(slice.first_row);
        const auto *a = static_cast<const float *>(slice.left) + first * shape.inner;
        const auto *b = static_cast<const float *>(slice.right);
        auto *c = static_cast<float *>(slice.output) + first * shape.columns;
        const auto rows = static_cast<int>(shape.rows);
        const auto columns = static_cast<int>(shape.columns);
        const auto inner = static_cast<int>(shape.inner);
        if (columns == 1) {
            for (int i = 0; i < rows; ++i) {
                float dot = 0;
                for (int k = 0; k < inner; ++k) {
                    dot += a[i * inner + k] * b[k];
                }
                c[i] = dot;
            }
            return;
        }
        int start = 0;
#ifdef DREX_HAS_AVX2_KERNEL
        if (rows >= 4 && inner >= 8 && __builtin_cpu_supports("avx2")) {
            if (columns >= 16) {
                start = RunTiles<8, true>(slice);
            } else if (columns >= 8) {
                start = RunTiles<8>(slice);
            } else if (columns >= 4) {
                start = RunTiles<4>(slice);
            } else {
                start = RunTiles<2>(slice);
            }
        }
#endif
        std::fill_n(c + static_cast<std::ptrdiff_t>(start) * columns, (rows - start) * columns, 0.0F);
        for (int i = start; i < rows; ++i) {
            for (int k = 0; k < inner; ++k) {
                for (int j = 0; j < columns; ++j) {
                    c[i * columns + j] += a[i * inner + k] * b[k * columns + j];
                }
            }
        }
    }
};

#ifdef DREX_COMPUTE_CUDA
std::unique_ptr<Backend> LoadCuda(std::uint32_t ordinal) {
    // Load only the private module next to this executable. In particular,
    // never search the job's working directory or use an Agent-supplied path.
    const auto image = std::filesystem::canonical("/proc/self/exe").parent_path() / "drex-compute-cuda.so";
    // Buffer deleters can outlive the Backend, so pin the mapping even after
    // closing the loader handle. This is the built-in backend, not a provider.
    const auto unload = [](void *handle) { (void)dlclose(handle); };
    const std::unique_ptr<void, decltype(unload)> module(
        dlopen(image.c_str(), RTLD_NOW | RTLD_LOCAL | RTLD_NODELETE), unload);
    if (!module) {
        const char *detail = dlerror();
        throw std::runtime_error(std::string("cannot load DReX CUDA backend: ") +
                                 (detail == nullptr ? "missing module or CUDA libraries" : detail));
    }
    using Create = void (*)(std::uint32_t, std::unique_ptr<Backend> &);
    const auto create = reinterpret_cast<Create>(dlsym(module.get(), "drex_compute_cuda_backend_v1"));
    if (!create) {
        throw std::runtime_error("incompatible DReX CUDA backend");
    }
    std::unique_ptr<Backend> result;
    create(ordinal, result);
    if (!result) {
        throw std::runtime_error("DReX CUDA backend returned no device");
    }
    return result;
}
#endif

} // namespace

std::unique_ptr<Backend> MakeBackend(const std::string &device) {
    return MakeBackend(device, 0);
}

std::unique_ptr<Backend> MakeBackend(const std::string &device, std::uint32_t ordinal) {
    if (device == "cpu") {
        if (ordinal != 0) {
            throw std::invalid_argument("nonzero ordinal requires CUDA or a provider");
        }
        return std::make_unique<Cpu>();
    }
    if (device == "gpu") {
#ifdef DREX_COMPUTE_CUDA
        return LoadCuda(ordinal);
#else
        throw std::runtime_error("GPU backend unavailable: rebuild with CUDA and cuBLAS");
#endif
    }
    throw std::invalid_argument("device must be cpu or gpu");
}

} // namespace drex::compute
