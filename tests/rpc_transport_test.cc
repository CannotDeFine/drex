#include "common/rpc_transport.h"
#include "agent/controller_client.h"
#include "client/controller_client.h"

#include <iostream>
#include <string>

namespace {

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool TestTransportOptions() {
    bool ok = true;
    brpc::ChannelOptions channel;
    brpc::ServerOptions server;
    int probes = 0;
    const auto unavailable = [&probes]() {
        ++probes;
        return std::string("fixture RDMA environment unavailable");
    };
    ok &= Expect(drex::rpc::ConfigureChannelTransport("tcp", &channel, unavailable).empty(), "TCP channel must work without an RDMA probe");
    ok &= Expect(drex::rpc::ConfigureServerTransport("tcp", &server, unavailable).empty(), "TCP listener must work without an RDMA probe");
    ok &= Expect(probes == 0, "TCP must never access RDMA hardware");
    for (const auto *invalid : {"", "auto", "RDMA", "udp"}) {
        ok &= Expect(!drex::rpc::ConfigureChannelTransport(invalid, &channel, unavailable).empty(), "unknown channel transport must fail");
        ok &= Expect(!drex::rpc::ConfigureServerTransport(invalid, &server, unavailable).empty(), "unknown listener transport must fail");
    }
    ok &= Expect(!drex::rpc::ConfigureChannelTransport("tcp", nullptr).empty(), "null channel options must fail");
    ok &= Expect(!drex::rpc::ConfigureServerTransport("tcp", nullptr).empty(), "null server options must fail");
    ok &= Expect(!drex::rpc::ConfigureChannelTransport("rdma", &channel, unavailable).empty(), "unavailable RDMA channel must fail explicitly");
    ok &= Expect(!drex::rpc::ConfigureServerTransport("rdma", &server, unavailable).empty(), "unavailable RDMA listener must fail explicitly");
    const auto ready = []() { return std::string{}; };
    const auto channel_error = drex::rpc::ConfigureChannelTransport("rdma", &channel, ready);
    const auto server_error = drex::rpc::ConfigureServerTransport("rdma", &server, ready);
    ok &= Expect(channel_error.empty() == drex::rpc::RdmaCompiled(), "RDMA requires compile-time support even with a successful probe");
    ok &= Expect(server_error.empty() == drex::rpc::RdmaCompiled(), "server RDMA requires compile-time support");
#if DREX_TEST_HAS_RDMA
    ok &= Expect(channel.socket_mode == brpc::SOCKET_MODE_RDMA && server.socket_mode == brpc::SOCKET_MODE_RDMA, "ready RDMA selects the pinned bRPC transport API");
    ok &= Expect(drex::rpc::ConfigureChannelTransport("tcp", &channel, unavailable).empty(), "TCP can replace a previous RDMA request");
    ok &= Expect(drex::rpc::ConfigureServerTransport("tcp", &server, unavailable).empty(), "TCP can replace a previous RDMA listener request");
    ok &= Expect(channel.socket_mode == brpc::SOCKET_MODE_TCP && server.socket_mode == brpc::SOCKET_MODE_TCP, "TCP explicitly resets RDMA options");
#endif
    return ok;
}

bool TestClientValidation() {
    drex::agent::BrpcControllerClientOptions agent_options;
    agent_options.controller_address = "127.0.0.1:1";
    agent_options.rpc_transport = "invalid";
    drex::agent::BrpcControllerClient agent(agent_options);
    drex::client::BrpcControllerClientOptions client_options;
    client_options.controller_address = "127.0.0.1:1";
    client_options.rpc_transport = "invalid";
    drex::client::BrpcControllerClient client(client_options);
    return Expect(!agent.ready() && agent.initialization_error().find("tcp or rdma") != std::string::npos,
                  "Agent must reject unknown transport before making RPCs") &&
           Expect(!client.ready() && client.initialization_error().find("tcp or rdma") != std::string::npos,
                  "Client must reject unknown transport before making RPCs");
}

} // namespace

int main() {
    const bool options = TestTransportOptions();
    const bool clients = TestClientValidation();
    return options && clients ? 0 : 1;
}
