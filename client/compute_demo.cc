#include "client/compute_demo.h"
#include "client/compute_interrupt.h"
#include "client/compute_stream.h"

#include "common/diagnostic_text.h"
#include "compute/device.h"
#include "compute/vector_index.h"

#include <charconv>
#include <chrono>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

namespace drex::client {
compute::Device::OnSubmitted SubmissionNotice(ComputeInterrupt &interrupt, const ComputeOptions &options) {
    return [track = interrupt.OnSubmit(), print = options.print_task_id](const std::string &id) {
        track(id);
        if (print) {
            std::cerr << "submitted=" << id << '\n' << std::flush;
        }
    };
}

compute::Target ParseTarget(std::string_view device, const ComputeOptions &options) {
    auto target = device == "auto" ? compute::Target::AnyNative() : compute::Target::Parse(device);
    target.renewal_window = std::chrono::seconds(options.renew_seconds);
    target.priority = options.priority;
    target.try_now = options.try_now || target.any_native;
    target.idle_only = options.idle_only;
    target.node_id = options.node_id;
    target.queue_seconds = options.queue_seconds;
    target.yield_hints = options.yield_hints;
    target.data_path = compute::ParseDataPath(options.data_path);
    if (!options.minimum_tier.empty()) {
        target.minimum_tier = compute::ParseTier(options.minimum_tier);
    }
    return target;
}

namespace {
std::uint32_t Dimension(std::string_view input, std::size_t limit = compute::kMaxDimension) {
    std::uint32_t value = 0;
    const auto *end = input.data() + input.size();
    const auto parsed = std::from_chars(input.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0 || value > limit) {
        throw std::invalid_argument("expected an integer from 1 through " + std::to_string(limit));
    }
    return value;
}

} // namespace

int RunMatmul(const std::string &controller, const std::vector<char *> &args, const ComputeOptions &options) {
    const bool stream = args.size() >= 2 && std::string_view(args[1]) == "apply";
    const auto *command = stream ? "apply" : "matmul";
    if (args.size() != 6) {
        std::cerr << "Usage: drex " << command << " DEVICE M K N" << (stream ? " [--steps=N] [--prepare]" : "")
                  << " [--weight=N] [--priority=N] [--timings] < matrices.txt\n";
        return 2;
    }
    try {
        auto target = ParseTarget(args[2], options);
        const auto m = Dimension(args[3]);
        const auto k = Dimension(args[4]);
        const auto n = Dimension(args[5]);
        if (options.steps == 0 || options.steps > compute::kMaxSteps || (options.steps > 1 && k != n)) {
            throw std::invalid_argument("--steps must be 1..128; multiple steps require K=N");
        }
        target.require_iteration = options.steps > 1;
        std::vector<float> left(static_cast<std::size_t>(m) * k);
        std::vector<float> right(static_cast<std::size_t>(k) * n);
        // Do not hold a lease while waiting for the initial inputs.
        ComputeInterrupt interrupt(controller);
        ComputeStream io(std::cin, std::cout, options.binary_f32);
        io.Read(stream ? right : left);
        if (!options.prepare) {
            io.Read(stream ? left : right);
        }
        if (!stream && io.More()) {
            throw std::invalid_argument("extra data after the two matrices");
        }
        compute::Device remote(target, controller, options.weight, SubmissionNotice(interrupt, options));
        if (target.simulated) {
            std::cerr << "simulation: " << diagnostics::FormatValue(remote.Model(), 1024) << '\n';
        }
        if (options.timings) {
            std::cerr << "task=" << remote.TaskId() << " node=" << diagnostics::FormatValue(remote.NodeId(), 1024) << " weight=" << options.weight
                      << (target.any_native ? " device=" + remote.DeviceName() : "") << " steps=" << options.steps
                      << " data=" << remote.DataPathName()
                      << " calls_per_batch=" << (target.require_iteration || remote.SupportsFusedApply() ? 1 : 4) << '\n';
        }
        const auto a = remote.Allocate(m * k);
        const auto b = remote.Allocate(k * n);
        const auto c = remote.Allocate(m * n);
        remote.Upload(b, right);
        if (options.prepare) {
            // Explicit preparation lets a running pool verify a new worker
            // before assigning it a batch. It must not count as real work.
            std::cerr << "ready=" << remote.TaskId() << '\n' << std::flush;
            if (!io.More()) {
                remote.Release();
                return 0;
            }
            io.Read(left);
        }
        const compute::Device::Transform transform{a, b, c, {m, k, n}};
        std::uint64_t batch = 0;
        for (;;) {
            const auto [result, metrics] = remote.Apply(transform, left, options.steps);
            if (options.timings) {
                std::cerr << "batch=" << ++batch;
                if (metrics.timer.empty()) {
                    std::cerr << " timer=unavailable";
                } else {
                    std::cerr << " timer=" << diagnostics::FormatValue(metrics.timer, 1024) << " slices=" << metrics.slices
                              << " compute_ns=" << metrics.compute_ns;
                }
                if (const auto hint = remote.LastYieldHint(); !hint.empty()) {
                    std::cerr << " yield_hint=" << hint;
                }
                std::cerr << '\n';
            }
            if (!stream) {
                remote.Release();
                io.Write(result, m, n);
                return 0;
            }
            io.Write(result, m, n);
            if (!io.More()) {
                break;
            }
            io.Read(left);
        }
        remote.Release();
        return 0;
    } catch (const compute::NoCapacity &error) {
        std::cerr << command << ": " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 6;
    } catch (const std::invalid_argument &error) {
        std::cerr << command << ": " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 2;
    } catch (const std::exception &error) {
        std::cerr << command << ": " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 1;
    }
}

int RunComputeDemo(const std::string &controller, const std::string &device, const ComputeOptions &options) {
    try {
        ComputeInterrupt interrupt(controller);
        compute::Device remote(ParseTarget(device, options), controller, options.weight, SubmissionNotice(interrupt, options));
        std::cout << remote.TaskId() << "  " << diagnostics::FormatValue(remote.NodeId(), 1024) << "  " << diagnostics::FormatValue(remote.Model(), 1024) << '\n';
        const auto a = remote.Allocate(6);
        const auto b = remote.Allocate(6);
        const auto c = remote.Allocate(4);
        remote.Upload(a, {1, 2, 3, 4, 5, 6});
        remote.Upload(b, {7, 8, 9, 10, 11, 12});
        remote.Wait(remote.Matmul(a, b, c, {2, 3, 2}));
        remote.Wait(remote.Matmul(c, a, b, {2, 2, 3}));
        const auto output = remote.Download(b);
        if (output != std::vector<float>{314, 436, 558, 755, 1048, 1341}) {
            throw std::runtime_error("incorrect remote matrix result");
        }
        remote.Release();
        std::cout << "(A x B) x A = [[" << output[0] << ", " << output[1] << ", " << output[2]
                  << "], [" << output[3] << ", " << output[4] << ", " << output[5] << "]]\n"
                  << "verified  |  48 B sent  |  24 B received (matrix data)  |  released\n";
        return 0;
    } catch (const compute::NoCapacity &error) {
        std::cerr << "compute: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 6;
    } catch (const std::invalid_argument &error) {
        std::cerr << "compute: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 2;
    } catch (const std::exception &error) {
        std::cerr << "compute: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 1;
    }
}

int RunSearch(const std::string &controller, const std::vector<char *> &args, const ComputeOptions &options) {
    if (args.size() != 6) {
        std::cerr << "Usage: drex search DEVICE ROWS DIM TOP_K [--metric=cosine|dot] [--weight=N] [--priority=N] [--query_batch=N] [--prepare] [--timings] < vectors.txt\n";
        return 2;
    }
    try {
        const auto target = ParseTarget(args[2], options);
        const auto rows = Dimension(args[3], compute::kMaxDimension * compute::kMaxScoreBuffers);
        const auto dim = Dimension(args[4], compute::kMaxDimension * compute::kMaxParts);
        const auto count = Dimension(args[5], compute::kMaxRanked);
        using Metric = compute::VectorIndex::Metric;
        const compute::VectorIndex::Layout layout{rows, dim, options.query_batch,
                                                  options.metric == "dot" ? Metric::kDot : Metric::kCosine};
        compute::VectorIndex::CheckLayout(layout, count);
        std::vector<float> bank(static_cast<std::size_t>(rows) * dim);
        std::vector<float> query(static_cast<std::size_t>(dim) * options.query_batch);
        ComputeInterrupt interrupt(controller);
        ComputeStream io(std::cin, std::cout, options.binary_f32);
        io.Read(bank);
        if (!options.prepare) {
            io.Read(query);
        }
        compute::VectorIndex index(target, controller, options.weight, layout, std::move(bank),
                                   SubmissionNotice(interrupt, options));
        if (target.simulated) {
            std::cerr << "simulation: CPU reference for " << target.Name() << '\n';
        }
        if (options.timings) {
            std::cerr << "task=" << index.TaskId() << " node=" << diagnostics::FormatValue(index.NodeId(), 1024)
                      << (target.any_native ? " device=" + index.DeviceName() : "")
                      << " data=" << index.DataPathName()
                      << " bank_bytes=" << static_cast<std::size_t>(rows) * dim * sizeof(float)
                      << " calls_per_query=" << index.CallsPerQuery() << '\n';
        }
        if (options.prepare) {
            std::cerr << "ready=" << index.TaskId() << '\n' << std::flush;
            if (!io.More()) {
                index.Release();
                return 0;
            }
            io.Read(query);
        }
        std::uint64_t number = 0;
        for (;;) {
            const auto start = std::chrono::steady_clock::now();
            const auto result = index.Search(query, count);
            const auto elapsed = std::chrono::steady_clock::now() - start;
            if (options.timings) {
                std::cerr << "query=" << ++number << " timer=" << diagnostics::FormatValue(result.products.timer, 1024)
                          << " compute_ns=" << result.products.compute_ns
                          << " query_us=" << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
                          << " query_bytes=" << query.size() * sizeof(float) << " matches=" << result.matches.size();
                if (options.query_batch > 1) {
                    std::cerr << " queries=" << options.query_batch;
                }
                std::cerr << '\n';
            }
            std::cout << std::setprecision(std::numeric_limits<float>::max_digits10);
            const bool batched = options.query_batch > 1;
            if (batched) {
                std::cout << '[';
            }
            for (std::size_t group = 0; group < options.query_batch; ++group) {
                std::cout << (group == 0 ? "[" : ",[");
                for (std::size_t i = 0; i < count; ++i) {
                    const auto &match = result.matches[group * count + i];
                    std::cout << (i == 0 ? "" : ",") << "{\"index\":" << match.index
                              << ",\"score\":" << match.score << '}';
                }
                std::cout << ']';
            }
            std::cout << (batched ? "]\n" : "\n");
            if (!std::cout.flush()) {
                throw std::runtime_error("cannot write search results");
            }
            if (!io.More()) {
                break;
            }
            io.Read(query);
        }
        index.Release();
        return 0;
    } catch (const compute::NoCapacity &error) {
        std::cerr << "search: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 6;
    } catch (const std::invalid_argument &error) {
        std::cerr << "search: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 2;
    } catch (const std::exception &error) {
        std::cerr << "search: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 1;
    }
}

} // namespace drex::client
