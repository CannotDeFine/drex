#include <cuda_runtime.h>
#include <unistd.h>

#include "completion_pipeline.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <chrono>
#include <vector>
#include <time.h>

namespace {

void CheckCuda(cudaError_t result) {
    if (result != cudaSuccess) {
        throw std::runtime_error(cudaGetErrorString(result));
    }
}

std::int64_t NowNs() {
    timespec value{};
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0) {
        throw std::runtime_error("cannot read CLOCK_MONOTONIC");
    }
    return static_cast<std::int64_t>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
}

int PositiveInt(const char *text) {
    errno = 0;
    char *end = nullptr;
    const long value = std::strtol(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' || value <= 0 || value > std::numeric_limits<int>::max()) {
        throw std::runtime_error("workload arguments must be positive integers");
    }
    return static_cast<int>(value);
}

class DeviceBuffer {
  public:
    explicit DeviceBuffer(std::size_t bytes) { CheckCuda(cudaMalloc(&data_, bytes)); }
    ~DeviceBuffer() { cudaFree(data_); }
    DeviceBuffer(const DeviceBuffer &) = delete;
    DeviceBuffer &operator=(const DeviceBuffer &) = delete;
    float *get() const { return static_cast<float *>(data_); }

  private:
    void *data_{nullptr};
};

class Stream {
  public:
    Stream() { CheckCuda(cudaStreamCreate(&stream_)); }
    ~Stream() { cudaStreamDestroy(stream_); }
    Stream(const Stream &) = delete;
    Stream &operator=(const Stream &) = delete;
    cudaStream_t get() const { return stream_; }

  private:
    cudaStream_t stream_{};
};

class CompletionEvent {
  public:
    CompletionEvent() { CheckCuda(cudaEventCreateWithFlags(&event_, cudaEventDisableTiming)); }
    ~CompletionEvent() { cudaEventDestroy(event_); }
    CompletionEvent(const CompletionEvent &) = delete;
    CompletionEvent &operator=(const CompletionEvent &) = delete;
    void Record(cudaStream_t stream) { CheckCuda(cudaEventRecord(event_, stream)); }
    void Wait() { CheckCuda(cudaEventSynchronize(event_)); }

  private:
    cudaEvent_t event_{};
};

__global__ void Add(const float *a, const float *b, float *c, int size) {
    const auto index = static_cast<unsigned int>(blockDim.x * blockIdx.x + threadIdx.x);
    if (index < static_cast<unsigned int>(size)) {
        c[index] = a[index] + b[index];
    }
}

class Workload {
  public:
    Workload(int size, int kernels)
        : size_(size), kernels_(kernels), bytes_(static_cast<std::size_t>(size) * sizeof(float)),
          a_(bytes_), b_(bytes_), c_(bytes_) {
        std::vector<float> a(size_);
        std::vector<float> b(size_);
        for (int i = 0; i < size_; ++i) {
            a[i] = static_cast<float>(i % 1024);
            b[i] = static_cast<float>((static_cast<std::int64_t>(i) * 3) % 1024);
        }
        CheckCuda(cudaMemcpy(a_.get(), a.data(), bytes_, cudaMemcpyHostToDevice));
        CheckCuda(cudaMemcpy(b_.get(), b.data(), bytes_, cudaMemcpyHostToDevice));
    }

    void Launch() {
        const auto blocks = (static_cast<unsigned int>(size_) + 255U) / 256U;
        for (int i = 0; i < kernels_; ++i) {
            Add<<<blocks, 256, 0, stream_.get()>>>(a_.get(), b_.get(), c_.get(), size_);
        }
        CheckCuda(cudaGetLastError());
    }

    void Iterate() {
        Launch();
        Finish();
    }

    void Submit(CompletionEvent &event) {
        Launch();
        event.Record(stream_.get());
    }

    void Finish() {
        CheckCuda(cudaStreamSynchronize(stream_.get()));
    }

    void Validate() const {
        std::vector<float> result(size_);
        CheckCuda(cudaMemcpy(result.data(), c_.get(), bytes_, cudaMemcpyDeviceToHost));
        for (int i = 0; i < size_; ++i) {
            const auto expected = static_cast<float>((i % 1024) + ((static_cast<std::int64_t>(i) * 3) % 1024));
            if (result[i] != expected) {
                throw std::runtime_error("vector-add correctness check failed");
            }
        }
    }

  private:
    int size_;
    int kernels_;
    std::size_t bytes_;
    DeviceBuffer a_;
    DeviceBuffer b_;
    DeviceBuffer c_;
    Stream stream_;
};

std::int64_t WaitForStart(const std::string &start_file, const std::string &ready_file) {
    {
        std::ofstream ready(ready_file);
        ready << getpid() << '\n';
        if (!ready) {
            throw std::runtime_error("cannot write workload readiness marker");
        }
    }
    const auto deadline = NowNs() + 60'000'000'000;
    while (NowNs() < deadline) {
        std::ifstream input(start_file);
        std::int64_t start = 0;
        if (input >> start) {
            if (start <= NowNs()) {
                throw std::runtime_error("measurement start barrier was missed");
            }
            while (NowNs() < start) {
                std::this_thread::sleep_for(std::chrono::microseconds(100));
            }
            return start;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    throw std::runtime_error("measurement start barrier timed out");
}

int Run(int argc, char **argv) {
    if (argc != 10) {
        throw std::runtime_error("usage: runtime-share-workload OUTPUT DURATION WINDOW VECTOR_SIZE KERNELS WARMUP START_FILE READY_FILE PIPELINE_DEPTH");
    }
    const int duration = PositiveInt(argv[2]);
    const int window = PositiveInt(argv[3]);
    const int size = PositiveInt(argv[4]);
    const int kernels = PositiveInt(argv[5]);
    const int warmup = PositiveInt(argv[6]);
    const int depth = PositiveInt(argv[9]);
    drex::experiment::CompletionPipeline pipeline(static_cast<std::size_t>(depth));
    if (duration % window != 0) {
        throw std::runtime_error("duration must be a multiple of window size");
    }
    Workload workload(size, kernels);
    std::vector<CompletionEvent> events(static_cast<std::size_t>(depth));
    for (int i = 0; i < warmup; ++i) {
        workload.Iterate();
    }
    std::ofstream output(argv[1]);
    if (!output) {
        throw std::runtime_error("cannot open output CSV");
    }
    output << "window,start_ns,end_ns,iterations\n";
    output.flush();
    const auto start = WaitForStart(argv[7], argv[8]);
    const auto submit = [&](std::size_t slot) { workload.Submit(events[slot]); };
    pipeline.Prime(submit);
    for (int index = 1; index <= duration / window; ++index) {
        const auto boundary = start + static_cast<std::int64_t>(index) * window * 1'000'000'000;
        const auto begin = NowNs();
        const auto completed_begin = pipeline.completed();
        do {
            pipeline.CompleteAndRefill([&](std::size_t slot) { events[slot].Wait(); }, submit);
        } while (NowNs() < boundary);
        const auto end = NowNs();
        const auto iterations = pipeline.completed() - completed_begin;
        output << index << ',' << begin << ',' << end << ',' << iterations << '\n';
        output.flush();
        if (!output) {
            throw std::runtime_error("failed to write output CSV");
        }
        std::cout << "window=" << index << " throughput=" << std::fixed << std::setprecision(3)
                  << static_cast<double>(iterations) * 1e9 / static_cast<double>(end - begin)
                  << " iterations/s\n";
    }
    // Drain outstanding batches outside measurement; never count submissions as completions.
    workload.Finish();
    std::cout << "pipeline_depth=" << depth << " submitted=" << pipeline.submitted()
              << " measured_completions=" << pipeline.completed()
              << " unmeasured_tail=" << (pipeline.submitted() - pipeline.completed()) << '\n';
    workload.Validate();
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    try {
        return Run(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << "workload: " << error.what() << '\n';
        return 1;
    }
}
