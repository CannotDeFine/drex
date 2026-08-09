#include "agent/providers/linux_cpu_provider.h"

#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <sys/utsname.h>
#include <utility>
#include <vector>

namespace drex::agent {
namespace {

std::string_view Trim(std::string_view value) {
    const std::size_t first = value.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const std::size_t last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool ParseUint32(std::string_view text, std::uint32_t *value) {
    if (value == nullptr || text.empty()) {
        return false;
    }
    std::uint32_t parsed = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) {
        return false;
    }
    *value = parsed;
    return true;
}

bool ParseOnlineCpuSet(std::string_view text,
                       std::vector<std::uint32_t> *output_cpu_ids,
                       std::string *error) {
    if (output_cpu_ids == nullptr) {
        return false;
    }

    std::set<std::uint32_t> parsed_cpu_ids;
    while (!text.empty()) {
        const std::size_t comma = text.find(',');
        const std::string_view token = Trim(text.substr(0, comma));
        if (token.empty()) {
            if (error != nullptr) {
                *error = "CPU online set contains an empty range";
            }
            return false;
        }

        const std::size_t dash = token.find('-');
        std::uint32_t first = 0;
        std::uint32_t last = 0;
        if (dash == std::string_view::npos) {
            if (!ParseUint32(token, &first)) {
                if (error != nullptr) {
                    *error = "invalid CPU ID: " + std::string(token);
                }
                return false;
            }
            last = first;
        } else {
            if (token.find('-', dash + 1) != std::string_view::npos ||
                !ParseUint32(Trim(token.substr(0, dash)), &first) ||
                !ParseUint32(Trim(token.substr(dash + 1)), &last) || first > last) {
                if (error != nullptr) {
                    *error = "invalid CPU range: " + std::string(token);
                }
                return false;
            }
        }

        constexpr std::uint64_t kMaximumLogicalCpuCount = 1'048'576;
        const std::uint64_t range_size = static_cast<std::uint64_t>(last) - first + 1;
        if (range_size > kMaximumLogicalCpuCount ||
            parsed_cpu_ids.size() + range_size > kMaximumLogicalCpuCount) {
            if (error != nullptr) {
                *error = "CPU online set is unreasonably large";
            }
            return false;
        }
        for (std::uint64_t cpu_id = first; cpu_id <= last; ++cpu_id) {
            parsed_cpu_ids.insert(static_cast<std::uint32_t>(cpu_id));
        }
        if (comma == std::string_view::npos) {
            break;
        }
        text.remove_prefix(comma + 1);
    }

    if (parsed_cpu_ids.empty()) {
        if (error != nullptr) {
            *error = "CPU online set contains no usable CPUs";
        }
        return false;
    }
    output_cpu_ids->assign(parsed_cpu_ids.begin(), parsed_cpu_ids.end());
    return true;
}

struct TextFileReadResult {
    std::string contents;
    std::string error;

    [[nodiscard]] bool ok() const { return error.empty(); }
};

TextFileReadResult ReadTextFile(const std::filesystem::path &path) {
    std::ifstream input(path);
    if (!input.is_open()) {
        return {{}, "failed to open " + path.string()};
    }
    std::ostringstream buffer;
    buffer << input.rdbuf();
    if (input.bad()) {
        return {{}, "failed to read " + path.string()};
    }
    return {buffer.str(), {}};
}

void ParseCpuIdentity(const std::string &cpu_info, std::string *vendor, std::string *model) {
    std::istringstream lines(cpu_info);
    std::string line;
    while (std::getline(lines, line)) {
        const std::size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        const std::string key(Trim(std::string_view(line).substr(0, colon)));
        const std::string value(Trim(std::string_view(line).substr(colon + 1)));
        if (vendor->empty() && (key == "vendor_id" || key == "CPU implementer")) {
            *vendor = value;
        }
        if (model->empty() && (key == "model name" || key == "Hardware" || key == "Processor")) {
            *model = value;
        }
        if (!vendor->empty() && !model->empty()) {
            return;
        }
    }
}

bool ParseMemoryBytes(const std::string &memory_info, std::uint64_t *memory_bytes, std::string *error) {
    std::istringstream lines(memory_info);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.rfind("MemTotal:", 0) != 0) {
            continue;
        }
        std::istringstream value_stream(line.substr(std::string("MemTotal:").size()));
        std::uint64_t kibibytes = 0;
        std::string unit;
        value_stream >> kibibytes >> unit;
        if (!value_stream || unit != "kB" || kibibytes == 0 ||
            kibibytes > std::numeric_limits<std::uint64_t>::max() / 1024) {
            if (error != nullptr) {
                *error = "invalid MemTotal entry";
            }
            return false;
        }
        *memory_bytes = kibibytes * 1024;
        return true;
    }
    if (error != nullptr) {
        *error = "MemTotal entry is missing";
    }
    return false;
}

std::string DetectArchitecture() {
    utsname system_info{};
    if (uname(&system_info) != 0) {
        return "unknown";
    }
    return system_info.machine;
}

bool IsValidTier(resource::ComputeTier tier) {
    switch (tier) {
    case resource::ComputeTier::kLow:
    case resource::ComputeTier::kMedium:
    case resource::ComputeTier::kHigh:
        return true;
    }
    return false;
}

} // namespace

LinuxCpuProvider::LinuxCpuProvider(LinuxCpuProviderOptions options) : options_(std::move(options)) {}

std::string_view LinuxCpuProvider::Name() const { return "linux-cpu"; }

ProviderResult LinuxCpuProvider::Discover() const {
    if (options_.profile.empty()) {
        return ProviderResult::Failure("CPU profile must not be empty");
    }
    if (!IsValidTier(options_.tier)) {
        return ProviderResult::Failure("CPU tier is invalid");
    }

    TextFileReadResult online_cpus =
        ReadTextFile(options_.cpu_online_path);
    std::string error;
    if (!online_cpus.ok()) {
        return ProviderResult::Failure(std::move(online_cpus.error));
    }
    std::vector<std::uint32_t> cpu_ids;
    if (!ParseOnlineCpuSet(Trim(online_cpus.contents), &cpu_ids, &error)) {
        return ProviderResult::Failure(std::move(error));
    }
    const auto cpu_count = static_cast<std::uint32_t>(cpu_ids.size());

    TextFileReadResult memory_info =
        ReadTextFile(options_.memory_info_path);
    if (!memory_info.ok()) {
        return ProviderResult::Failure(std::move(memory_info.error));
    }
    std::uint64_t memory_bytes = 0;
    if (!ParseMemoryBytes(memory_info.contents, &memory_bytes, &error)) {
        return ProviderResult::Failure(std::move(error));
    }

    TextFileReadResult cpu_info = ReadTextFile(options_.cpu_info_path);
    if (!cpu_info.ok()) {
        return ProviderResult::Failure(std::move(cpu_info.error));
    }
    std::string vendor;
    std::string model;
    ParseCpuIdentity(cpu_info.contents, &vendor, &model);
    if (vendor.empty()) {
        vendor = "unknown";
    }
    if (model.empty()) {
        model = "unknown";
    }

    resource::ComputeResourceDescriptor cpu;
    cpu.resource_id = "cpu:host";
    cpu.kind = resource::ComputeKind::kCpu;
    cpu.vendor = std::move(vendor);
    cpu.model = std::move(model);
    cpu.profile = options_.profile;
    cpu.tier = options_.tier;
    cpu.labels.emplace("architecture", DetectArchitecture());
    cpu.labels.emplace("hardware_backed", "true");
    cpu.labels.emplace("provider", "linux");
    cpu.capacity.compute_units = cpu_count;
    cpu.capacity.utilization_percent = 100;

    ProviderInventory inventory;
    inventory.cpu_core_count = cpu_count;
    inventory.cpu_core_ids = std::move(cpu_ids);
    inventory.memory_bytes = memory_bytes;
    inventory.compute_resources.push_back(std::move(cpu));
    return ProviderResult::Success(std::move(inventory));
}

} // namespace drex::agent
