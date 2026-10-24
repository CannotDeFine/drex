#include "common/rpc_transport.h"

#include <memory>
#include <type_traits>
#include <utility>

#if DREX_HAS_RDMA
#include <infiniband/verbs.h>
#endif

namespace drex::rpc {
namespace {

template <typename Options, typename = void>
struct HasSocketMode : std::false_type {};

template <typename Options>
struct HasSocketMode<Options, std::void_t<decltype(std::declval<Options>().socket_mode)>> : std::true_type {};

template <typename Options>
void SelectTcp(Options *options) {
    if constexpr (HasSocketMode<Options>::value) {
        // bRPC SocketMode's default/zero value is TCP. This also supports
        // existing TCP-only prefixes with the older use_rdma option.
        options->socket_mode = decltype(options->socket_mode){};
    } else {
        options->use_rdma = false;
    }
}

std::string Validate(std::string_view transport, const RdmaReadinessProbe &probe) {
    if (transport == "tcp") {
        return {};
    }
    if (transport != "rdma") {
        return "RPC transport must be tcp or rdma";
    }
    if (!RdmaCompiled()) {
        return "RDMA transport was not compiled; rebuild pinned dependencies with --with-rdma and DReX with -DDREX_ENABLE_RDMA=ON";
    }
    return probe ? probe() : ProbeRdmaEnvironment();
}

} // namespace

bool RdmaCompiled() {
#if DREX_HAS_RDMA
    return true;
#else
    return false;
#endif
}

std::string ProbeRdmaEnvironment() {
#if DREX_HAS_RDMA
    int count = 0;
    const std::unique_ptr<ibv_device *, decltype(&ibv_free_device_list)> devices(
        ibv_get_device_list(&count), ibv_free_device_list);
    if (devices) {
        for (int index = 0; index < count; ++index) {
            const std::unique_ptr<ibv_context, decltype(&ibv_close_device)> context(
                ibv_open_device(devices.get()[index]), ibv_close_device);
            if (!context) {
                continue;
            }
            ibv_port_attr port{};
            // The pinned backend defaults to port 1 and automatic device/GID
            // selection. DReX does not modify process-global bRPC flags.
            if (ibv_query_port(context.get(), 1, &port) == 0 && port.state == IBV_PORT_ACTIVE) {
                return {};
            }
        }
    }
    return "RDMA requested but no accessible active RDMA port 1 was found; check /dev/infiniband, device permissions, and the RDMA fabric";
#else
    return "RDMA transport was not compiled";
#endif
}

std::string ConfigureChannelTransport(std::string_view transport, brpc::ChannelOptions *options,
                                      const RdmaReadinessProbe &probe) {
    if (options == nullptr) {
        return "Channel options must not be null";
    }
    auto error = Validate(transport, probe);
    if (!error.empty()) {
        return error;
    }
#if DREX_HAS_RDMA
    options->socket_mode = transport == "rdma" ? brpc::SOCKET_MODE_RDMA : brpc::SOCKET_MODE_TCP;
#else
    SelectTcp(options);
#endif
    return {};
}

std::string ConfigureServerTransport(std::string_view transport, brpc::ServerOptions *options,
                                     const RdmaReadinessProbe &probe) {
    if (options == nullptr) {
        return "Server options must not be null";
    }
    auto error = Validate(transport, probe);
    if (!error.empty()) {
        return error;
    }
#if DREX_HAS_RDMA
    options->socket_mode = transport == "rdma" ? brpc::SOCKET_MODE_RDMA : brpc::SOCKET_MODE_TCP;
#else
    SelectTcp(options);
#endif
    return {};
}

} // namespace drex::rpc
