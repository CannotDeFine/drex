#pragma once

#include <brpc/channel.h>
#include <brpc/server.h>

#include <functional>
#include <string>
#include <string_view>

namespace drex::rpc {

// Empty diagnostic means ready. Probes do not establish a connection and
// cannot prove that a remote peer will negotiate RDMA rather than TCP.
using RdmaReadinessProbe = std::function<std::string()>;

[[nodiscard]] bool RdmaCompiled();
[[nodiscard]] std::string ProbeRdmaEnvironment();

// Returns an empty string on success, otherwise leaves options unchanged.
// tcp is the default; rdma requests bRPC negotiation, which may fall back.
[[nodiscard]] std::string ConfigureChannelTransport(
    std::string_view transport, brpc::ChannelOptions *options,
    const RdmaReadinessProbe &probe = {});
[[nodiscard]] std::string ConfigureServerTransport(
    std::string_view transport, brpc::ServerOptions *options,
    const RdmaReadinessProbe &probe = {});

} // namespace drex::rpc
