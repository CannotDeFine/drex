#include "server_config.h"

#include <algorithm>
#include <cctype>
#include <exception>
#include <fstream>
#include <sstream>
#include <string>

namespace fs = std::filesystem;

namespace {

const fs::path kServerSourceDir = fs::path(__FILE__).parent_path();
const fs::path kProjectRoot = kServerSourceDir.parent_path();
ServerConfig g_config = DefaultServerConfig();

std::string Trim(const std::string &input) {
    auto begin = std::find_if_not(input.begin(), input.end(), [](unsigned char c) { return std::isspace(c) != 0; });
    auto end = std::find_if_not(input.rbegin(), input.rend(), [](unsigned char c) { return std::isspace(c) != 0; }).base();
    if (begin >= end) {
        return "";
    }
    return std::string(begin, end);
}

bool ParsePort(const std::string &value, uint16_t *port, std::string *error) {
    if (port == nullptr) {
        return false;
    }
    try {
        const int parsed = std::stoi(value);
        if (parsed <= 0 || parsed > 65535) {
            if (error != nullptr) {
                *error = "port must be in [1, 65535]";
            }
            return false;
        }
        *port = static_cast<uint16_t>(parsed);
        return true;
    } catch (const std::exception &ex) {
        if (error != nullptr) {
            *error = "invalid port: " + std::string(ex.what());
        }
        return false;
    }
}

void ApplyKeyValue(ServerConfig *config, const std::string &key, const std::string &value, std::string *error, bool *ok) {
    if (config == nullptr || ok == nullptr || !*ok) {
        return;
    }
    if (key == "address") {
        config->address = value;
        return;
    }
    if (key == "port") {
        *ok = ParsePort(value, &config->port, error);
        return;
    }
    if (key == "workspace_root") {
        config->workspace_root = value;
        return;
    }
    if (key == "xsched_xcli") {
        config->xsched_xcli = value;
        return;
    }
    *ok = false;
    if (error != nullptr) {
        *error = "unknown config key: " + key;
    }
}

bool ApplyConfigFile(const fs::path &config_path, ServerConfig *config, std::string *error) {
    if (config_path.empty()) {
        return true;
    }

    std::ifstream file(config_path);
    if (!file.is_open()) {
        if (error != nullptr) {
            *error = "failed to open config file: " + config_path.string();
        }
        return false;
    }

    std::string line;
    int line_no = 0;
    bool ok = true;
    while (std::getline(file, line)) {
        ++line_no;
        const size_t comment = line.find('#');
        if (comment != std::string::npos) {
            line = line.substr(0, comment);
        }
        line = Trim(line);
        if (line.empty()) {
            continue;
        }

        const size_t equals = line.find('=');
        if (equals == std::string::npos) {
            if (error != nullptr) {
                *error = "invalid config line " + std::to_string(line_no) + ": missing '='";
            }
            return false;
        }

        const std::string key = Trim(line.substr(0, equals));
        const std::string value = Trim(line.substr(equals + 1));
        ApplyKeyValue(config, key, value, error, &ok);
        if (!ok) {
            if (error != nullptr) {
                *error = "invalid config line " + std::to_string(line_no) + ": " + *error;
            }
            return false;
        }
    }
    return true;
}

} // namespace

ServerConfig DefaultServerConfig() {
    ServerConfig config;
    config.address = "0.0.0.0";
    config.port = 8063;
    config.workspace_root = kProjectRoot / "workspace";
    config.xsched_xcli = "/home/cdf/xsched/output/bin/xcli";
    return config;
}

const ServerConfig &GetServerConfig() {
    return g_config;
}

void SetServerConfig(const ServerConfig &config) {
    g_config = config;
}

bool LoadServerConfig(const fs::path &config_path, ServerConfig *config, std::string *error) {
    if (config == nullptr) {
        if (error != nullptr) {
            *error = "ServerConfig pointer must not be null";
        }
        return false;
    }
    if (config_path.empty()) {
        if (error != nullptr) {
            *error = "server config file is required; use --config=<path>";
        }
        return false;
    }

    ServerConfig loaded = DefaultServerConfig();
    if (!ApplyConfigFile(config_path, &loaded, error)) {
        return false;
    }

    *config = loaded;
    return true;
}

std::string FormatServerConfig(const ServerConfig &config) {
    std::ostringstream oss;
    oss << "server config: address=" << config.address << " port=" << config.port << " workspace_root=" << config.workspace_root.string()
        << " xsched_xcli=" << config.xsched_xcli.string();
    return oss.str();
}
