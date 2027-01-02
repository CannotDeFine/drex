#include "client/operator_command.h"

#include "client/compute_interrupt.h"
#include "client/compute_output.h"
#include "client/controller_client.h"
#include "client/output_style.h"
#include "common/diagnostic_text.h"
#include "compute/device.h"
#include "compute/shape.h"

#include <google/protobuf/struct.pb.h>
#include <google/protobuf/util/json_util.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <utility>

namespace drex::client {
namespace {
namespace api = control::v1;

template <class T>
T ParseNumber(std::string_view text, const char *error) {
    T value{};
    const auto *end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value);
    if (parsed.ec != std::errc{} || parsed.ptr != end || value == 0) {
        throw std::invalid_argument(error);
    }
    return value;
}

compute::Target::Operator ParseOperator(std::string_view text) {
    const auto at = text.find('@');
    std::uint32_t version = 1;
    if (at != std::string_view::npos) {
        version = ParseNumber<std::uint32_t>(text.substr(at + 1), "expected an operator as NAME or NAME@VERSION");
    }
    std::string name(text.substr(0, at));
    if (name.empty() || name.size() > compute::kMaxOperatorName) {
        throw std::invalid_argument("expected an operator as NAME or NAME@VERSION");
    }
    return {std::move(name), version};
}

// Fails on oversized data rather than silently truncating it.
std::string ReadAll(std::istream &input, const std::string &what) {
    std::string data;
    char block[65536];
    while (input.read(block, sizeof(block)) || input.gcount() != 0) {
        data.append(block, static_cast<std::size_t>(input.gcount()));
        if (data.size() > compute::kMaxDirectBytes) {
            throw std::invalid_argument(what + " exceeds 8 MiB");
        }
    }
    if (input.bad()) {
        throw std::runtime_error("cannot read " + what);
    }
    return data;
}

// Returns false at a clean end of input.
bool ReadFrame(std::istream &input, std::string &frame) {
    input.read(frame.data(), static_cast<std::streamsize>(frame.size()));
    if (input.gcount() == 0 && input.eof()) {
        return false;
    }
    if (static_cast<std::size_t>(input.gcount()) != frame.size()) {
        throw std::invalid_argument("the last input is shorter than --frame");
    }
    return true;
}

} // namespace

int RunOperatorCall(const std::string &controller, const std::vector<char *> &args, const ComputeOptions &options,
                    const OperatorOptions &operators) {
    if (args.size() != 4) {
        std::cerr << "Usage: drex call DEVICE|auto NAME[@VERSION] [--config=FILE] [--frame=BYTES] [--weight=N] [--timings] < input > output\n";
        return 2;
    }
    try {
        auto target = ParseTarget(args[2], options);
        target.needs = ParseOperator(args[3]);
        if (operators.frame_bytes > compute::kMaxDirectBytes) {
            throw std::invalid_argument("--frame must not exceed 8388608 bytes");
        }
        std::string config;
        if (!operators.config_path.empty()) {
            std::ifstream file(operators.config_path, std::ios::binary);
            if (!file) {
                throw std::invalid_argument("cannot open --config file");
            }
            config = ReadAll(file, "operator configuration");
        }
        // Do not hold a device while waiting for the first input.
        ComputeInterrupt interrupt(controller);
        std::string input(operators.frame_bytes, '\0');
        bool more = true;
        if (operators.frame_bytes == 0) {
            input = ReadAll(std::cin, "operator input");
        } else {
            more = ReadFrame(std::cin, input);
        }
        if (!more) {
            throw std::invalid_argument("expected at least one input frame");
        }
        compute::Device remote(target, controller, options.weight, SubmissionNotice(interrupt, options));
        if (options.timings) {
            std::cerr << "task=" << remote.TaskId() << " node=" << diagnostics::FormatValue(remote.NodeId(), 1024)
                      << " device=" << remote.DeviceName() << " weight=" << options.weight
                      << " data=" << remote.DataPathName() << '\n';
        }
        remote.OpenOperator(config);
        for (std::uint64_t call = 1; more; ++call) {
            const auto [output, metrics] = remote.RunOperator(input);
            if (options.timings) {
                std::cerr << "call=" << call << " timer=" << diagnostics::FormatValue(metrics.timer, 1024)
                          << " steps=" << metrics.slices << " compute_ns=" << metrics.compute_ns << '\n';
            }
            if (!std::cout.write(output.data(), static_cast<std::streamsize>(output.size())).flush()) {
                throw std::runtime_error("cannot write operator output");
            }
            more = operators.frame_bytes != 0 && ReadFrame(std::cin, input);
        }
        remote.Release();
        return 0;
    } catch (const compute::NoCapacity &error) {
        std::cerr << "call: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 6;
    } catch (const std::invalid_argument &error) {
        std::cerr << "call: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 2;
    } catch (const std::exception &error) {
        std::cerr << "call: " << diagnostics::FormatValue(error.what(), 1024) << '\n';
        return 1;
    }
}

int RunOperatorList(const std::string &controller, const std::vector<char *> &args, const std::string &format,
                    bool rich_output) {
    if (args.size() != 2 || (format != "table" && format != "json")) {
        std::cerr << "Usage: drex operators [--output=table|json]\n";
        return 2;
    }
    BrpcControllerClient client({controller});
    if (!client.ready()) {
        std::cerr << client.initialization_error() << '\n';
        return 1;
    }
    const std::string_view prefix = compute::kOperatorLabel;
    std::vector<OperatorRow> rows;
    api::ListNodesRequest query;
    do {
        const auto page = client.ListNodes(query);
        if (!page.call.ok()) {
            std::cerr << "operators: " << diagnostics::FormatValue(page.call.message, 1024) << '\n';
            return 1;
        }
        for (const auto &record : page.response.nodes()) {
            for (const auto &device : record.node().compute_resources()) {
                const auto simulated = device.labels().find("simulated");
                const bool reference = simulated != device.labels().end() && simulated->second == "true";
                for (const auto &[key, value] : device.labels()) {
                    if (!record.node().compute_sessions_only() || key.rfind(prefix, 0) != 0) {
                        continue;
                    }
                    OperatorRow row;
                    row.name = key.substr(prefix.size());
                    row.version = value;
                    row.node = record.node().node_id();
                    row.target = TargetLabel(device.kind(), device.custom_kind(), reference);
                    row.model = device.model();
                    row.ready = record.health() == api::NODE_HEALTH_HEALTHY && record.node().accepts_tasks();
                    const auto info = device.labels().find(compute::kOperatorInfoLabel + row.name);
                    if (info != device.labels().end()) {
                        const auto space = info->second.find(' ');
                        row.implementation = info->second.substr(0, space);
                        const auto digits = std::string_view(info->second).substr(space + 1);
                        (void)std::from_chars(digits.data(), digits.data() + digits.size(), row.sample_ns);
                    }
                    rows.push_back(std::move(row));
                }
            }
        }
        query.set_page_token(page.response.next_page_token());
    } while (!query.page_token().empty());
    std::sort(rows.begin(), rows.end(), [](const auto &left, const auto &right) {
        return std::tie(left.name, left.version, left.node) < std::tie(right.name, right.version, right.node);
    });
    if (format == "table") {
        std::string error;
        if (!PrintOperatorsTable(rows, rich_output, std::cout, &error)) {
            std::cerr << error << '\n';
            return 1;
        }
        return 0;
    }
    google::protobuf::ListValue list;
    for (const auto &row : rows) {
        auto &fields = *list.add_values()->mutable_struct_value()->mutable_fields();
        fields["operator"].set_string_value(row.name);
        fields["version"].set_string_value(row.version);
        fields["node"].set_string_value(row.node);
        fields["device"].set_string_value(row.target);
        fields["model"].set_string_value(row.model);
        fields["implementation"].set_string_value(row.implementation);
        fields["check_ns"].set_number_value(static_cast<double>(row.sample_ns));
        fields["ready"].set_bool_value(row.ready);
    }
    std::string json;
    if (!google::protobuf::util::MessageToJsonString(list, &json).ok() || !(std::cout << json << '\n')) {
        std::cerr << "operators: cannot write JSON output\n";
        return 1;
    }
    return 0;
}

} // namespace drex::client
