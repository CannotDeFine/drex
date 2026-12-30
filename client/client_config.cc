#include "client/client_config.h"

#include <array>
#include <charconv>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <string_view>
#include <system_error>
#include <vector>

#include <arpa/inet.h>
#include <unistd.h>

namespace drex::client {
namespace {

constexpr std::size_t kMaximumAddressBytes = 1'024;

std::filesystem::path ConfigPath(const ClientConfigOptions &options) {
    if (options.config_home.is_absolute()) {
        return options.config_home / "drex" / "controller";
    }
    if (options.home.is_absolute()) {
        return options.home / ".config" / "drex" / "controller";
    }
    return {};
}

bool ValidAddress(std::string_view address) {
    if (address.empty() || address.size() > kMaximumAddressBytes) {
        return false;
    }
    for (const unsigned char ch : address) {
        if (ch <= 0x20 || ch >= 0x7f || ch == '"' || ch == '\\') {
            return false;
        }
    }
    const auto separator = address.rfind(':');
    if (separator == std::string_view::npos || separator == 0) {
        return false;
    }
    const auto host = address.substr(0, separator);
    if (host.front() == '[' && host.back() == ']') {
        in6_addr ipv6{};
        const std::string literal(host.substr(1, host.size() - 2));
        if (inet_pton(AF_INET6, literal.c_str(), &ipv6) != 1) {
            return false;
        }
    } else {
        for (const char ch : host) {
            const bool valid = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                               (ch >= '0' && ch <= '9') || ch == '.' || ch == '-' ||
                               ch == '_';
            if (!valid) {
                return false;
            }
        }
    }
    const auto port = address.substr(separator + 1);
    unsigned int number = 0;
    const auto result = std::from_chars(port.data(), port.data() + port.size(), number);
    return result.ec == std::errc{} && result.ptr == port.data() + port.size() &&
           number > 0 && number <= 65'535;
}

ClientConfigResult AddressResult(const std::string &address) {
    if (!ValidAddress(address)) {
        return {{}, "Controller address must be HOST:PORT or [IPv6]:PORT (port 1..65535)"};
    }
    return {address, {}};
}

// Owns only the unique temporary file created for this write. Failed writes
// cannot truncate the previous configuration or leave a partial replacement.
class TemporaryConfig {
  public:
    explicit TemporaryConfig(const std::filesystem::path &path) {
        const std::string pattern = path.string() + ".tmp.XXXXXX";
        std::vector<char> name(pattern.begin(), pattern.end());
        name.push_back('\0');
        descriptor_ = mkstemp(name.data());
        if (descriptor_ >= 0) {
            path_ = name.data();
        }
    }
    ~TemporaryConfig() {
        if (descriptor_ >= 0) {
            close(descriptor_);
        }
        if (!path_.empty()) {
            std::error_code ignored;
            std::filesystem::remove(path_, ignored);
        }
    }
    TemporaryConfig(const TemporaryConfig &) = delete;
    TemporaryConfig &operator=(const TemporaryConfig &) = delete;

    bool Save(const std::filesystem::path &destination, const std::string &content) {
        if (descriptor_ < 0) {
            return false;
        }
        std::size_t offset = 0;
        while (offset < content.size()) {
            const auto written = write(descriptor_, content.data() + offset,
                                       content.size() - offset);
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written <= 0) {
                return false;
            }
            offset += static_cast<std::size_t>(written);
        }
        if (fsync(descriptor_) != 0) {
            return false;
        }
        std::error_code error;
        std::filesystem::rename(path_, destination, error);
        if (!error) {
            path_.clear();
        }
        return !error;
    }

  private:
    int descriptor_{-1};
    std::filesystem::path path_;
};

} // namespace

ClientConfigResult ResolveClientController(const ClientConfigOptions &options) {
    if (!options.explicit_address.empty()) {
        return AddressResult(options.explicit_address);
    }
    if (!options.environment_address.empty()) {
        return AddressResult(options.environment_address);
    }
    const auto path = ConfigPath(options);
    if (path.empty()) {
        return {"127.0.0.1:8070", {}};
    }
    std::error_code error;
    const bool exists = std::filesystem::exists(path, error);
    if (error) {
        return {{}, "cannot inspect Controller config: " + error.message()};
    }
    if (!exists) {
        return {"127.0.0.1:8070", {}};
    }
    if (!std::filesystem::is_regular_file(path, error) || error) {
        return {{}, "Controller config is not a readable regular file"};
    }
    std::ifstream input(path, std::ios::binary);
    std::array<char, kMaximumAddressBytes + 2> buffer{};
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    if (input.bad() || !input.eof()) {
        return {{}, "cannot read Controller config or it exceeds 1025 bytes"};
    }
    std::string address(buffer.data(), static_cast<std::size_t>(input.gcount()));
    if (!address.empty() && address.back() == '\n') {
        address.pop_back();
    }
    return AddressResult(address);
}

ClientConfigResult SaveClientController(const ClientConfigOptions &options,
                                        const std::string &address) {
    auto result = AddressResult(address);
    if (!result.ok()) {
        return result;
    }
    const auto path = ConfigPath(options);
    if (path.empty()) {
        return {{}, "set an absolute XDG_CONFIG_HOME or HOME to save Controller config"};
    }
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    if (error) {
        return {{}, "cannot create Controller config directory: " + error.message()};
    }
    TemporaryConfig temporary(path);
    if (!temporary.Save(path, address + '\n')) {
        return {{}, "cannot save Controller config"};
    }
    return result;
}

} // namespace drex::client
