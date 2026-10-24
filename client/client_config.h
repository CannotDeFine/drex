#pragma once

#include <filesystem>
#include <string>

namespace drex::client {

struct ClientConfigOptions {
    std::string explicit_address;
    std::string environment_address;
    std::filesystem::path config_home;
    std::filesystem::path home;
};

struct ClientConfigResult {
    std::string address;
    std::string error;

    [[nodiscard]] bool ok() const { return error.empty(); }
};

// Explicit flag > DREX_CONTROLLER_ADDRESS > user config > loopback default.
[[nodiscard]] ClientConfigResult ResolveClientController(
    const ClientConfigOptions &options);
// This local operation validates syntax without contacting the Controller.
[[nodiscard]] ClientConfigResult SaveClientController(
    const ClientConfigOptions &options, const std::string &address);

} // namespace drex::client
