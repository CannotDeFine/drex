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
#include <time.h>

namespace {

std::int64_t NowNs(clockid_t clock = CLOCK_MONOTONIC) {
    timespec value{};
    if (clock_gettime(clock, &value) != 0) {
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

class Workload {
  public:
    explicit Workload(int operations) : operations_(operations) {}
    void Iterate() {
        for (int index = 0; index < operations_; ++index) {
            value_ ^= value_ << 13;
            value_ ^= value_ >> 7;
            value_ ^= value_ << 17;
        }
    }
    void Validate() const {
        std::cout << "checksum=" << value_ << '\n';
    }

  private:
    int operations_;
    std::uint64_t value_{0x123456789abcdefULL};
};

std::int64_t WaitForStart(const std::string &start_file, const std::string &ready_file) {
    {
        std::ofstream ready(ready_file);
        ready << "ready\n";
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
    if (argc != 8) {
        throw std::runtime_error("usage: cpu-utilization-workload OUTPUT DURATION WINDOW OPERATIONS WARMUP START_FILE READY_FILE");
    }
    const int duration = PositiveInt(argv[2]);
    const int window = PositiveInt(argv[3]);
    const int operations = PositiveInt(argv[4]);
    const int warmup = PositiveInt(argv[5]);
    if (duration % window != 0) {
        throw std::runtime_error("duration must be a multiple of window size");
    }
    Workload workload(operations);
    for (int i = 0; i < warmup; ++i) {
        workload.Iterate();
    }
    std::ofstream output(argv[1]);
    if (!output) {
        throw std::runtime_error("cannot open output CSV");
    }
    output << "window,start_ns,end_ns,iterations,cpu_ns\n";
    output.flush();
    const auto start = WaitForStart(argv[6], argv[7]);
    for (int index = 1; index <= duration / window; ++index) {
        const auto boundary = start + static_cast<std::int64_t>(index) * window * 1'000'000'000;
        const auto begin = NowNs();
        const auto cpu_begin = NowNs(CLOCK_PROCESS_CPUTIME_ID);
        std::int64_t iterations = 0;
        do {
            workload.Iterate();
            ++iterations;
        } while (NowNs() < boundary);
        const auto cpu_end = NowNs(CLOCK_PROCESS_CPUTIME_ID);
        const auto end = NowNs();
        output << index << ',' << begin << ',' << end << ',' << iterations << ',' << (cpu_end - cpu_begin) << '\n';
        output.flush();
        if (!output) {
            throw std::runtime_error("failed to write output CSV");
        }
        std::cout << "window=" << index << " throughput=" << std::fixed << std::setprecision(3)
                  << static_cast<double>(iterations) * 1e9 / static_cast<double>(end - begin)
                  << " iterations/s\n";
    }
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
