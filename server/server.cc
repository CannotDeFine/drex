#include <absl/flags/flag.h>
#include <absl/flags/parse.h>
#include <absl/log/initialize.h>
#include <absl/strings/str_format.h>

#include <brpc/server.h>

#include <iostream>
#include <string>

#include "remote_service_implement.h"
#include "server_config.h"
#include "server_logging.h"

ABSL_FLAG(std::string, config, "", "Required server config file. Format: key=value lines.");

bool RunServer(const ServerConfig &config) {
    const std::string server_address = absl::StrFormat("%s:%d", config.address, config.port);
    InitializeServerLogging(config.workspace_root);
    LogServerInfo(FormatServerConfig(config));

    brpc::Server server;
    RemoteServiceImplement service;
    if (server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) != 0) {
        LogServerError("failed to add remote task service");
        return false;
    }

    brpc::ServerOptions options;
    if (server.Start(server_address.c_str(), &options) != 0) {
        LogServerError("failed to start remote_server on " + server_address);
        return false;
    }

    LogServerInfo("remote_server listening on " + server_address + " using bRPC");
    server.RunUntilAskedToQuit();
    return true;
}

int main(int argc, char **argv) {
    absl::ParseCommandLine(argc, argv);
    absl::InitializeLog();

    ServerConfig config;
    std::string error;
    if (!LoadServerConfig(absl::GetFlag(FLAGS_config), &config, &error)) {
        std::cerr << "failed to load server config: " << error << std::endl;
        return 1;
    }
    SetServerConfig(config);
    return RunServer(config) ? 0 : 1;
}
