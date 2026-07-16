#ifndef SERVER_CONFIG_H
#define SERVER_CONFIG_H

#include <cstdint>
#include <filesystem>
#include <string>

struct ServerConfig {
    std::string address = "0.0.0.0";
    uint16_t port = 8063;
    std::filesystem::path workspace_root;
    std::filesystem::path xsched_xcli;
};

ServerConfig DefaultServerConfig();
const ServerConfig &GetServerConfig();
void SetServerConfig(const ServerConfig &config);
bool LoadServerConfig(const std::filesystem::path &config_path, ServerConfig *config, std::string *error);
std::string FormatServerConfig(const ServerConfig &config);

#endif
