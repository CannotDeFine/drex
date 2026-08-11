#include "agent/scheduling/scheduling_backend_factory.h"

#include <brpc/channel.h>
#include <brpc/controller.h>

#include <butil/third_party/rapidjson/document.h>

#include <charconv>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace drex::agent {
namespace {

constexpr std::int32_t kMaximumProbeTimeoutMilliseconds = 30'000;
constexpr int kXschedUtilizationPartitionPolicy = 4;
constexpr int kXschedUtilizationHintType = 2;
constexpr std::size_t kJsonParserStackCapacityBytes = 1024;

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

std::optional<int> ParsePolicy(const std::string &response) {
    butil::rapidjson::CrtAllocator stack_allocator;
    butil::rapidjson::Document document(
        nullptr, kJsonParserStackCapacityBytes, &stack_allocator);
    document.Parse(response.c_str());
    if (document.HasParseError() || !document.IsObject() ||
        !document.HasMember("policy") ||
        !document["policy"].IsInt()) {
        return std::nullopt;
    }
    return document["policy"].GetInt();
}

XschedXQueueQueryResult ParseXQueues(const std::string &response) {
    butil::rapidjson::CrtAllocator stack_allocator;
    butil::rapidjson::Document document(
        nullptr, kJsonParserStackCapacityBytes, &stack_allocator);
    document.Parse(response.c_str());
    if (document.HasParseError() || !document.IsObject()) {
        return {{}, "GET /xqueues returned malformed JSON"};
    }
    if (!document.HasMember("xqueues") ||
        !document["xqueues"].IsArray()) {
        return {{}, "GET /xqueues response is missing its queue list"};
    }

    XschedXQueueQueryResult result;
    const auto &xqueues = document["xqueues"];
    result.queues.reserve(xqueues.Size());
    for (auto queue = xqueues.Begin(); queue != xqueues.End(); ++queue) {
        const auto &value = *queue;
        if (!value.IsObject()) {
            return {{}, "GET /xqueues contains a non-object queue"};
        }
        if (!value.HasMember("handle") || !value.HasMember("pid") ||
            !value["handle"].IsUint64() || !value["pid"].IsInt()) {
            return {{}, "GET /xqueues contains an incomplete queue identity"};
        }
        const std::uint64_t handle = value["handle"].GetUint64();
        const int process_id = value["pid"].GetInt();
        if (handle == 0 || process_id <= 0) {
            return {{}, "GET /xqueues contains an invalid queue identity"};
        }
        result.queues.push_back({handle, process_id});
    }
    return result;
}

class BrpcXschedNodeServerProbe final : public XschedNodeServerProbe {
  public:
    BrpcXschedNodeServerProbe(const std::string &server_address,
                              std::int32_t timeout_ms)
        : server_url_("http://" + server_address) {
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
        std::string response;
        std::string call_error = Get("/policy", &response);
        if (!call_error.empty()) {
            return call_error;
        }
        const std::optional<int> policy = ParsePolicy(response);
        if (!policy.has_value()) {
            return "GET /policy returned an unexpected response";
        }
        if (*policy != kXschedUtilizationPartitionPolicy) {
            return "XSched CUDA UP backend requires policy 4 (UP), observed policy " +
                   std::to_string(*policy);
        }
        return {};
    }

    [[nodiscard]] XschedXQueueQueryResult QueryXQueues() const override {
        if (!initialization_error_.empty()) {
            return {{}, initialization_error_};
        }
        std::string response;
        std::string call_error = Get("/xqueues", &response);
        if (!call_error.empty()) {
            return {{}, call_error};
        }
        return ParseXQueues(response);
    }

    [[nodiscard]] std::string SetXQueueUtilization(
        const XschedXQueueUtilizationHint &hint) const override {
        if (!initialization_error_.empty()) {
            return initialization_error_;
        }
        const std::string body =
            "{\"hint_type\":" +
            std::to_string(kXschedUtilizationHintType) +
            ",\"pid\":0,\"handle\":" + std::to_string(hint.handle) +
            ",\"utilization\":" +
            std::to_string(hint.utilization_percent) + "}";
        return Post("/hint", body);
    }

    [[nodiscard]] const std::string &InitializationError() const {
        return initialization_error_;
    }

  private:
    [[nodiscard]] std::string Get(std::string_view path,
                                  std::string *response) const {
        brpc::Controller rpc;
        rpc.http_request().uri() = server_url_ + std::string(path);
        channel_.CallMethod(nullptr, &rpc, nullptr, nullptr, nullptr);
        if (rpc.Failed()) {
            return rpc.ErrorText();
        }
        if (rpc.http_response().status_code() != 200) {
            return "GET " + std::string(path) + " returned HTTP " +
                   std::to_string(rpc.http_response().status_code());
        }
        *response = rpc.response_attachment().to_string();
        return {};
    }

    [[nodiscard]] std::string Post(std::string_view path,
                                   const std::string &body) const {
        brpc::Controller rpc;
        rpc.http_request().set_method(brpc::HTTP_METHOD_POST);
        rpc.http_request().set_content_type("application/json");
        rpc.http_request().uri() = server_url_ + std::string(path);
        rpc.request_attachment().append(body);
        channel_.CallMethod(nullptr, &rpc, nullptr, nullptr, nullptr);
        if (rpc.Failed()) {
            return rpc.ErrorText();
        }
        if (rpc.http_response().status_code() != 200) {
            return "POST " + std::string(path) + " returned HTTP " +
                   std::to_string(rpc.http_response().status_code());
        }
        return {};
    }

    mutable brpc::Channel channel_;
    std::string server_url_;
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
    if (configuration.backend != "xsched-cuda-up") {
        return Failure("unsupported scheduling backend '" +
                       configuration.backend + "'");
    }

    XschedCudaUpBackendOptions options;
    options.library_directory = configuration.xsched_library_directory;
    options.timeslice_us = configuration.xsched_up_timeslice_us;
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

    auto backend = std::make_unique<XschedCudaUpBackend>(std::move(options));
    const std::string configuration_error = backend->ConfigurationError();
    if (!configuration_error.empty()) {
        return Failure("invalid XSched CUDA UP backend configuration: " +
                       configuration_error);
    }

    SchedulingBackendComposition result;
    result.backend = std::move(backend);
    result.enables_gpu_execution = true;
    return result;
}

} // namespace drex::agent
