#include "agent/scheduling/scheduling_backend_factory.h"

#include <brpc/channel.h>
#include <brpc/controller.h>

#include <google/protobuf/struct.pb.h>
#include <google/protobuf/util/json_util.h>

#include <charconv>
#include <cmath>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace drex::agent {
namespace {

constexpr std::int32_t kMaximumProbeTimeoutMilliseconds = 30'000;
constexpr double kMinimumSupportedXschedPolicy = 1;
constexpr double kMaximumSupportedXschedPolicy = 11;

std::string ValidateLoopbackServerAddress(std::string_view server_address) {
    const std::size_t separator = server_address.rfind(':');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 == server_address.size()) {
        return "server address must be a loopback host and port";
    }
    const std::string_view host = server_address.substr(0, separator);
    if (host != "127.0.0.1" && host != "localhost" && host != "[::1]") {
        return "server address must use a loopback host because XSched GLB uses node-local IPC";
    }
    const std::string_view port_text = server_address.substr(separator + 1);
    std::uint32_t port = 0;
    const auto parsed = std::from_chars(
        port_text.data(), port_text.data() + port_text.size(), port);
    if (parsed.ec != std::errc{} ||
        parsed.ptr != port_text.data() + port_text.size() || port == 0 ||
        port > 65'535) {
        return "server address port must be between 1 and 65535";
    }
    return {};
}

bool HasUsablePolicy(const std::string &response) {
    google::protobuf::Struct document;
    const auto parse_status =
        google::protobuf::util::JsonStringToMessage(response, &document);
    if (!parse_status.ok()) {
        return false;
    }
    const auto policy = document.fields().find("policy");
    if (policy == document.fields().end() ||
        policy->second.kind_case() != google::protobuf::Value::kNumberValue) {
        return false;
    }
    const double value = policy->second.number_value();
    return std::isfinite(value) && std::floor(value) == value &&
           value >= kMinimumSupportedXschedPolicy &&
           value <= kMaximumSupportedXschedPolicy;
}

class BrpcXschedNodeServerProbe final : public XschedNodeServerProbe {
  public:
    BrpcXschedNodeServerProbe(const std::string &server_address,
                              std::int32_t timeout_ms)
        : policy_url_("http://" + server_address + "/policy") {
        initialization_error_ = ValidateLoopbackServerAddress(server_address);
        if (!initialization_error_.empty()) {
            return;
        }
        if (timeout_ms <= 0 ||
            timeout_ms > kMaximumProbeTimeoutMilliseconds) {
            initialization_error_ =
                "probe timeout must be between 1 and 30000 ms";
            return;
        }
        brpc::ChannelOptions options;
        options.protocol = brpc::PROTOCOL_HTTP;
        options.timeout_ms = timeout_ms;
        options.max_retry = 0;
        if (channel_.Init(server_address.c_str(), "", &options) != 0) {
            initialization_error_ = "invalid server address";
        }
    }

    [[nodiscard]] std::string ReadinessError() const override {
        if (!initialization_error_.empty()) {
            return initialization_error_;
        }
        brpc::Controller rpc;
        rpc.http_request().uri() = policy_url_;
        channel_.CallMethod(nullptr, &rpc, nullptr, nullptr, nullptr);
        if (rpc.Failed()) {
            return rpc.ErrorText();
        }
        if (rpc.http_response().status_code() != 200) {
            return "GET /policy returned HTTP " +
                   std::to_string(rpc.http_response().status_code());
        }
        const std::string response = rpc.response_attachment().to_string();
        if (!HasUsablePolicy(response)) {
            return "GET /policy returned an unexpected response";
        }
        return {};
    }

    [[nodiscard]] const std::string &InitializationError() const {
        return initialization_error_;
    }

  private:
    mutable brpc::Channel channel_;
    std::string policy_url_;
    std::string initialization_error_;
};

SchedulingBackendComposition Failure(std::string error) {
    SchedulingBackendComposition result;
    result.error = std::move(error);
    return result;
}

} // namespace

bool SchedulingBackendComposition::ok() const { return error.empty(); }

SchedulingBackendComposition BuildSchedulingBackend(
    const SchedulingBackendConfiguration &configuration) {
    if (configuration.backend == "none") {
        return {};
    }
    if (configuration.backend != "xsched-cuda") {
        return Failure("unsupported scheduling backend '" +
                       configuration.backend + "'");
    }

    XschedCudaBackendOptions options;
    options.library_directory = configuration.xsched_library_directory;
    if (configuration.xsched_probe_timeout_ms <= 0 ||
        configuration.xsched_probe_timeout_ms >
            kMaximumProbeTimeoutMilliseconds) {
        return Failure("XSched probe timeout must be between 1 and 30000 ms");
    }
    options.node_server_probe = configuration.xsched_node_server_probe;
    if (options.node_server_probe == nullptr) {
        const std::string address_error =
            ValidateLoopbackServerAddress(configuration.xsched_server_address);
        if (!address_error.empty()) {
            return Failure("invalid XSched server address: " + address_error);
        }
        auto probe = std::make_shared<BrpcXschedNodeServerProbe>(
            configuration.xsched_server_address,
            configuration.xsched_probe_timeout_ms);
        if (!probe->InitializationError().empty()) {
            return Failure("failed to initialize XSched readiness probe: " +
                           probe->InitializationError());
        }
        options.node_server_probe = std::move(probe);
    }

    auto backend = std::make_unique<XschedCudaBackend>(std::move(options));
    const std::string configuration_error = backend->ConfigurationError();
    if (!configuration_error.empty()) {
        return Failure("invalid XSched CUDA backend configuration: " +
                       configuration_error);
    }

    SchedulingBackendComposition result;
    result.backend = std::move(backend);
    result.enables_gpu_execution = true;
    return result;
}

} // namespace drex::agent
