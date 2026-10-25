#include <chrono>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace {

std::int64_t Now(clockid_t clock = CLOCK_MONOTONIC) {
    timespec value{};
    if (clock_gettime(clock, &value) != 0) {
        throw std::runtime_error("clock read failed");
    }
    return static_cast<std::int64_t>(value.tv_sec) * 1'000'000'000 + value.tv_nsec;
}

// Keep one dependent integer chain live so CPU time, rather than I/O, limits work.
void Iterate(std::uint64_t &value) {
    for (int index = 0; index < 65'536; ++index) {
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
    }
}

int Run(int argc, char **argv) {
    if (argc != 5) {
        throw std::runtime_error("usage: cpu-end-to-end-workload NAME DURATION WINDOW START_FILE");
    }
    const std::string name = argv[1];
    const int duration = std::stoi(argv[2]);
    const int window = std::stoi(argv[3]);
    if (duration <= 0 || duration > 3600 || window <= 0 || duration % window != 0) {
        throw std::runtime_error("invalid measurement duration or window");
    }
    std::uint64_t value = 0x123456789abcdefULL;
    for (int index = 0; index < 10; ++index) {
        Iterate(value);
    }
    std::ofstream samples(name + ".csv");
    samples << "window,start_ns,end_ns,iterations,cpu_ns\n";
    samples.flush();
    // The device runner uses the namespace-local PID only for cgroup readback.
    std::ofstream ready(name + ".ready");
    ready << getpid() << '\n';
    ready.close();
    if (!samples || !ready) {
        throw std::runtime_error("cannot create measurement evidence");
    }
    const auto deadline = Now() + 60'000'000'000;
    std::int64_t start = 0;
    while (Now() < deadline) {
        std::ifstream marker(argv[4]);
        if (marker >> start) {
            if (start <= Now()) {
                throw std::runtime_error("measurement barrier was missed");
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (start == 0) {
        throw std::runtime_error("measurement barrier timed out");
    }
    while (Now() < start) {
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    for (int index = 1; index <= duration / window; ++index) {
        const auto end = start + static_cast<std::int64_t>(index) * window * 1'000'000'000;
        const auto begin = Now();
        const auto cpu_begin = Now(CLOCK_PROCESS_CPUTIME_ID);
        std::int64_t iterations = 0;
        do {
            Iterate(value);
            ++iterations;
        } while (Now() < end);
        const auto cpu_end = Now(CLOCK_PROCESS_CPUTIME_ID);
        samples << index << ',' << begin << ',' << Now() << ',' << iterations << ','
                << cpu_end - cpu_begin << '\n';
        samples.flush();
        if (!samples) {
            throw std::runtime_error("cannot write measurement evidence");
        }
    }
    std::cout << "checksum=" << value << '\n';
    return 0;
}

} // namespace

int main(int argc, char **argv) {
    try {
        return Run(argc, argv);
    } catch (const std::exception &error) {
        std::cerr << "CPU workload: " << error.what() << '\n';
        return 1;
    }
}
