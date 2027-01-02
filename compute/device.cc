#include "compute/device.h"

#include "client/controller_client.h"
#include "common/compute_wire.h"
#include "common/control_limits.h"
#include "compute/shape.h"
#include "compute/capability.h"
#include "drex/compute/v1/compute.pb.h"

#include <brpc/controller.h>
#include <openssl/rand.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <limits>
#include <optional>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

namespace drex::compute {
namespace api = control::v1;
namespace data = ::drex::compute::v1;
namespace {

std::string RandomBytes() {
    std::string bytes(32, '\0');
    if (RAND_bytes(reinterpret_cast<unsigned char *>(bytes.data()), static_cast<int>(bytes.size())) != 1) {
        throw std::runtime_error("cannot create compute session identity");
    }
    return bytes;
}

std::string NewId() {
    constexpr char digits[] = "0123456789abcdef";
    std::string id = "compute-";
    for (const char value : RandomBytes().substr(0, 12)) {
        const auto byte = static_cast<unsigned char>(value);
        id += digits[byte >> 4U];
        id += digits[byte & 15U];
    }
    return id;
}

void Require(const client::ControllerCallStatus &status) {
    if (!status.ok()) {
        throw std::runtime_error(status.message);
    }
}

std::vector<Kind> NativeCandidates(client::ControllerClient &controller, const Target &target, std::uint32_t weight) {
    const auto pool = controller.GetComputePool();
    Require(pool.call);
    std::vector<const api::ComputePoolGroup *> groups;
    for (const auto &group : pool.response.groups()) {
        const auto minimum = target.minimum_tier.value_or(Tier::kLow);
        const bool ready = group.ready_high() || (minimum != Tier::kHigh && group.ready_medium()) ||
                           (minimum == Tier::kLow && group.ready_low());
        if (ready && !group.reference() && group.max_available_weight() >= (target.idle_only ? 100U : weight)) {
            groups.push_back(&group);
        }
    }
    // These are hints, not reservations. Retain the Controller's ordering
    // on ties. A compatible ready tier and the free weight can refer to
    // different devices, so the actual placement may still decline.
    std::stable_sort(groups.begin(), groups.end(), [](const auto *left, const auto *right) {
        if (left->max_available_weight() != right->max_available_weight()) {
            return left->max_available_weight() > right->max_available_weight();
        }
        return left->pending_sessions() < right->pending_sessions();
    });
    std::vector<Kind> kinds;
    for (const auto *group : groups) {
        Kind kind{};
        if (wire::ParseComputeKind(group->kind(), &kind) && kind != Kind::kCustom &&
            std::find(kinds.begin(), kinds.end(), kind) == kinds.end()) {
            kinds.push_back(kind);
        }
    }
    return kinds;
}

using Label = std::pair<std::string, std::string>;

Label OperatorLabel(const Target::Operator &needs) {
    return {kOperatorLabel + needs.name, std::to_string(needs.version)};
}

bool HasLabel(const api::ComputeResourceDescriptor &device, const Label &label) {
    const auto found = device.labels().find(label.first);
    return found != device.labels().end() && found->second == label.second;
}

// "portable 12345" or "native 12345": the last field is nanoseconds.
std::uint64_t SampleNanoseconds(const api::ComputeResourceDescriptor &device, const std::string &name) {
    std::uint64_t value = 0;
    const auto found = device.labels().find(kOperatorInfoLabel + name);
    if (found != device.labels().end()) {
        const auto &text = found->second;
        const auto *end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data() + text.find(' ') + 1, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) {
            value = 0;
        }
    }
    return value == 0 ? std::numeric_limits<std::uint64_t>::max() : value;
}

// Devices are chosen by what they offer, never by type. Fastest measured
// sample first, then the least reserved. Like any snapshot this is only a
// hint: the Controller still decides every admission.
std::vector<Target> OperatorCandidates(client::ControllerClient &controller, const Target &target, std::uint32_t weight) {
    struct Candidate {
        std::uint64_t sample_ns;
        std::uint64_t reserved;
        Target target;
    };
    const auto &needs = target.needs.value();
    std::vector<Candidate> found;
    api::ListNodesRequest query;
    do {
        const auto page = controller.ListNodes(query);
        Require(page.call);
        for (const auto &record : page.response.nodes()) {
            const auto &node = record.node();
            if (!node.compute_sessions_only() || record.health() != api::NODE_HEALTH_HEALTHY || !node.accepts_tasks() ||
                (target.node_id && *target.node_id != node.node_id())) {
                continue;
            }
            for (const auto &device : node.compute_resources()) {
                Target choice = target;
                if (!HasLabel(device, OperatorLabel(needs)) ||
                    !HasLabel(device, {kNodeLabel, node.node_id()}) || HasLabel(device, {"simulated", "true"}) ||
                    !wire::ParseComputeKind(device.kind(), &choice.kind)) {
                    continue;
                }
                std::uint64_t reserved = 0;
                for (const auto &usage : record.compute_reservations()) {
                    if (usage.resource_id() == device.resource_id()) {
                        reserved = usage.reserved().utilization_percent();
                    }
                }
                if (reserved + (target.idle_only ? 100U : weight) > device.capacity().utilization_percent()) {
                    continue;
                }
                choice.custom_kind = device.custom_kind();
                choice.node_id = node.node_id();
                found.push_back({SampleNanoseconds(device, needs.name), reserved, std::move(choice)});
            }
        }
        query.set_page_token(page.response.next_page_token());
    } while (!query.page_token().empty());
    std::stable_sort(found.begin(), found.end(), [](const auto &left, const auto &right) {
        return std::tie(left.sample_ns, left.reserved) < std::tie(right.sample_ns, right.reserved);
    });
    std::vector<Target> targets;
    targets.reserve(found.size());
    for (auto &item : found) {
        targets.push_back(std::move(item.target));
    }
    return targets;
}

api::NodeDescriptor Resolve(client::ControllerClient &controller, const std::string &id) {
    api::ListNodesRequest query;
    do {
        const auto page = controller.ListNodes(query);
        Require(page.call);
        for (const auto &record : page.response.nodes()) {
            if (record.node().node_id() == id && record.node().compute_sessions_only() &&
                record.health() == api::NODE_HEALTH_HEALTHY) {
                return record.node();
            }
        }
        query.set_page_token(page.response.next_page_token());
    } while (!query.page_token().empty());
    throw std::runtime_error("no active compute endpoint for " + id);
}

} // namespace

struct Device::Session {
    explicit Session(const std::string &address) : controller({address}) {
        if (!controller.ready()) {
            throw std::runtime_error(controller.initialization_error());
        }
    }

    ~Session() {
        if (submitted) {
            (void)controller.CancelTask(id);
        }
    }

    void Open(Target target, const std::string &address, std::uint32_t weight, const OnSubmitted &on_submitted);
    bool Admit(const Target &target, const std::string &address, std::uint32_t weight, const OnSubmitted &on_submitted);
    void ChooseDataPath(DataPath path, const std::string &direct_address);
    [[nodiscard]] std::string Attach(const std::string &address);
    void CheckPayload(std::size_t bytes, const std::string &what) const {
        if (bytes > max_payload) {
            throw std::invalid_argument(what + " exceeds " + std::to_string(max_payload) + " bytes, the limit of the " +
                                        (direct ? "direct" : "relayed") + " data path");
        }
    }
    void Check(const std::string &owner) const {
        if (owner != id) {
            throw std::invalid_argument("handle belongs to another compute session");
        }
    }

    data::ComputeResponse Call(data::ComputeRequest &request) {
        if (!submitted) {
            throw std::logic_error("compute session already released");
        }
        if (!request.has_release() && renewal_window.count() > 0 && Clock::now() >= refresh_at) {
            // No background keepalive: only an active client extends its lease.
            // Probe support before uploading anything on a new session.
            const auto start = Clock::now();
            data::ComputeRequest refresh;
            refresh.mutable_refresh();
            if (!Invoke(refresh).refreshed()) {
                throw std::runtime_error("compute lease refresh was not acknowledged");
            }
            refresh_at = start + renewal_window / 3;
        }
        return Invoke(request);
    }

    data::ComputeResponse Invoke(data::ComputeRequest &request) {
        const bool ask = yield_hints && (request.has_wait() || request.has_apply() || request.has_iterate() ||
                                         request.has_run_operator());
        request.set_request_yield_hint(ask);
        request.set_task_id(id);
        request.set_capability(capability);
        request.set_allocation_id(allocation.allocation_id());
        request.set_lease_generation(allocation.lease().generation());
        // A refresh asks the Controller for more time and is never direct.
        data::ComputeService_Stub stub(direct && !request.has_refresh() ? &*direct : &relay);
        brpc::Controller rpc;
        if ((request.has_iterate() && request.iterate().steps() > 1) || request.has_run_operator()) {
            constexpr auto timeout = kIterationTimeout + std::chrono::seconds(1);
            rpc.set_timeout_ms(std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count());
        }
        data::ComputeResponse response;
        stub.Invoke(&rpc, &request, &response, nullptr);
        if (rpc.Failed()) {
            throw std::runtime_error(rpc.ErrorText());
        }
        if (ask) {
            last_hint = response.yield_hint();
        }
        return response;
    }

    client::BrpcControllerClient controller;
    brpc::Channel relay;
    std::optional<brpc::Channel> direct;
    std::size_t max_payload{kMaxRelayedBytes};
    std::string id{NewId()};
    std::string capability{RandomBytes()};
    api::Allocation allocation;
    std::string device_name;
    std::string model;
    std::optional<Target::Operator> needs;
    bool submitted{false};
    bool supports_ranking{false};
    bool supports_search{false};
    bool supports_query_batch{false};
    bool supports_apply{false};
    bool supports_iteration{false};
    bool yield_hints{false};
    data::YieldHint last_hint{data::YIELD_HINT_NONE};
    using Clock = std::chrono::steady_clock;
    std::chrono::milliseconds renewal_window{0};
    Clock::time_point refresh_at{};
};

void Device::Session::Open(Target target, const std::string &address, std::uint32_t weight, const OnSubmitted &on_submitted) {
    if (target.any_native && (target.simulated || !target.try_now)) {
        throw std::invalid_argument("automatic selection requires immediate native admission");
    }
    yield_hints = target.yield_hints;
    needs = target.needs;
    if (target.node_id && !control_limits::IsStableIdentifier(*target.node_id)) {
        throw std::invalid_argument("--node must contain 1 to 255 bytes");
    }
    if (target.idle_only && !target.try_now) {
        throw std::invalid_argument("idle_only requires try_now");
    }
    if (target.queue_seconds > kMaxQueueSeconds || (target.try_now && target.queue_seconds != 0)) {
        throw std::invalid_argument("queue_seconds must be 0..300 and cannot be combined with try_now");
    }
    if (target.priority > kMaxAdmissionPriority) {
        throw std::invalid_argument("compute priority must be between 0 and 9");
    }
    if (weight == 0 || weight > 100) {
        throw std::invalid_argument("compute weight must be between 1 and 100");
    }
    const bool renewable = target.renewal_window != std::chrono::seconds::zero();
    if (renewable && (target.renewal_window < kMinRenewableLease || target.renewal_window > kMaxSessionLease)) {
        throw std::invalid_argument("renewable compute lease must be 3..60 seconds");
    }
    renewal_window = target.renewal_window;
    if (!target.any_native) {
        Admit(target, address, weight, on_submitted);
        return;
    }
    std::vector<Target> candidates;
    if (target.needs) {
        candidates = OperatorCandidates(controller, target, weight);
    } else {
        for (const auto kind : NativeCandidates(controller, target, weight)) {
            candidates.push_back(target);
            candidates.back().kind = kind;
        }
    }
    for (const auto &candidate : candidates) {
        if (Admit(candidate, address, weight, on_submitted)) {
            return;
        }
        id = NewId();
        capability = RandomBytes();
    }
    throw NoCapacity("no immediate native session meets the request; check drex capacity");
}

bool Device::Session::Admit(const Target &target, const std::string &address, std::uint32_t weight, const OnSubmitted &on_submitted) {
    auto named = target;
    named.any_native = false;
    const auto name = named.Name();
    const bool renewable = target.renewal_window != std::chrono::seconds::zero();
    api::SubmitTaskRequest request;
    const std::chrono::milliseconds duration = renewable ? target.renewal_window : kMaxSessionLease;
    request.set_lease_duration_ms(static_cast<std::uint64_t>(duration.count()));
    auto *task = request.mutable_task();
    task->set_task_id(id);
    task->set_compute_priority(target.priority);
    task->set_compute_queue_seconds(target.queue_seconds);
    task->set_compute_idle_only(target.idle_only);
    task->mutable_process()->set_compute_session_digest(Digest(capability));
    auto *resources = task->mutable_resources();
    resources->set_cpu_core_count(1);
    resources->set_memory_bytes(kHostBytes);
    auto *slot = resources->add_compute_resources();
    slot->set_kind(wire::ToProto(target.kind));
    slot->set_custom_kind(target.custom_kind);
    if (target.needs) {
        const auto label = OperatorLabel(*target.needs);
        (*slot->mutable_required_labels())[label.first] = label.second;
    } else {
        slot->set_profile(target.Profile());
    }
    if (target.node_id) {
        (*slot->mutable_required_labels())[kNodeLabel] = *target.node_id;
    }
    if (renewable) {
        (*slot->mutable_required_labels())[kLeaseLabel] = kLeaseMode;
    }
    if (target.require_ranking) {
        (*slot->mutable_required_labels())[kRankingLabel] = kRankingMode;
    }
    if (target.require_query_batch) {
        (*slot->mutable_required_labels())[kQueryBatchLabel] = kQueryBatchMode;
    }
    if (target.require_iteration) {
        (*slot->mutable_required_labels())[kIterateLabel] = kIterateMode;
    }
    if (target.minimum_tier) {
        slot->set_minimum_tier(wire::ToProto(*target.minimum_tier));
    }
    if (target.simulated) {
        (*slot->mutable_required_labels())["simulated"] = "true";
    }
    slot->set_count(1);
    slot->set_compute_units(1);
    slot->set_memory_bytes(kSessionBytes);
    slot->set_utilization_percent(weight);

    const auto wait = target.queue_seconds ? std::chrono::seconds(target.queue_seconds) : kAcquisitionTimeout;
    const auto deadline = std::chrono::steady_clock::now() + wait;
    auto result = controller.SubmitTask(request);
    Require(result.call);
    submitted = true;
    if (target.any_native && result.task.state() == api::TASK_STATE_PENDING) {
        // The only path to another kind. No data has been sent. A lost
        // response, failed launch or ambiguous cancellation is fatal.
        const auto canceled = controller.CancelTask(id);
        Require(canceled.call);
        if (canceled.task.spec().task_id() != id || canceled.task.state() != api::TASK_STATE_CANCELED ||
            canceled.task.has_allocation()) {
            throw std::runtime_error("could not confirm withdrawal of automatic compute request");
        }
        submitted = false;
        return false;
    }
    if (on_submitted) {
        on_submitted(id);
    }
    if (result.task.spec().compute_priority() != target.priority) {
        throw std::runtime_error("Controller did not acknowledge compute priority");
    }
    if (result.task.spec().compute_queue_seconds() != target.queue_seconds) {
        throw std::runtime_error("Controller did not acknowledge queue_seconds");
    }
    if (result.task.spec().compute_idle_only() != target.idle_only) {
        throw std::runtime_error("Controller did not acknowledge idle-only admission");
    }
    while (result.task.state() == api::TASK_STATE_ALLOCATED || result.task.state() == api::TASK_STATE_PENDING) {
        if (target.try_now && result.task.state() == api::TASK_STATE_PENDING) {
            const auto &reason = result.task.status_message();
            throw NoCapacity("no immediate " + name + " session: " +
                             (reason.empty() ? "check drex capacity" : reason));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            const auto &reason = result.task.status_message();
            throw std::runtime_error("no available " + name + " compute session after " +
                                     std::to_string(wait.count()) + "s: " +
                                     (reason.empty() ? "check drex nodes" : reason));
        }
        // Reuse the original task identity and deadline. GetTask remains a
        // read-only observation and cannot claim a slot for an absent client.
        const bool pending = result.task.state() == api::TASK_STATE_PENDING;
        std::this_thread::sleep_for(std::chrono::milliseconds(pending ? 100 : 20));
        result = pending ? controller.SubmitTask(request) : controller.GetTask(id);
        Require(result.call);
    }
    if (result.task.state() != api::TASK_STATE_RUNNING || !result.task.has_allocation()) {
        throw std::runtime_error("compute session failed: " + result.task.status_message());
    }
    allocation = result.task.allocation();
    if (target.node_id && allocation.node_id() != *target.node_id) {
        throw std::runtime_error("allocated node does not match requested compute Agent");
    }
    const auto node = Resolve(controller, allocation.node_id());
    std::string direct_address;
    for (const auto &resource : node.compute_resources()) {
        if (allocation.compute_resources_size() == 1 &&
            resource.resource_id() == allocation.compute_resources(0).resource_id() &&
            resource.kind() == slot->kind() && resource.custom_kind() == slot->custom_kind() &&
            (target.needs ? HasLabel(resource, OperatorLabel(*target.needs))
                          : resource.profile() == target.Profile())) {
            const auto simulated = resource.labels().find("simulated");
            if (target.simulated != (simulated != resource.labels().end() && simulated->second == "true")) {
                throw std::runtime_error("allocated compute mode does not match requested target");
            }
            const auto ranking = resource.labels().find(kRankingLabel);
            supports_ranking = ranking != resource.labels().end() && ranking->second == kRankingMode;
            const auto search = resource.labels().find(kSearchLabel);
            supports_search = search != resource.labels().end() && search->second == kSearchMode;
            const auto batch = resource.labels().find(kQueryBatchLabel);
            supports_query_batch = supports_search && batch != resource.labels().end() && batch->second == kQueryBatchMode;
            const auto apply = resource.labels().find(kApplyLabel);
            supports_apply = apply != resource.labels().end() && apply->second == kApplyMode;
            const auto iterate = resource.labels().find(kIterateLabel);
            supports_iteration = iterate != resource.labels().end() && iterate->second == kIterateMode;
            const auto endpoint = resource.labels().find(kDirectLabel);
            direct_address = endpoint == resource.labels().end() ? "" : endpoint->second;
            model = resource.model();
        }
    }
    if (model.empty() || (target.require_ranking && !supports_ranking) ||
        (target.require_query_batch && !supports_query_batch) ||
        (target.require_iteration && !supports_iteration)) {
        throw std::runtime_error("allocated device does not match compute request");
    }
    brpc::ChannelOptions options;
    options.max_retry = 0;
    options.timeout_ms = 5'000;
    if (relay.Init(address.c_str(), &options) != 0) {
        throw std::runtime_error("cannot connect to Controller compute service");
    }
    ChooseDataPath(target.data_path, direct_address);
    device_name = name;
    return true;
}

// Decides once for the whole session, before any data is sent. An
// operation that fails later is reported and never repeated on the other
// path: the Agent may already have run it.
void Device::Session::ChooseDataPath(DataPath path, const std::string &direct_address) {
    if (path == DataPath::kRelay) {
        return;
    }
    const auto error = direct_address.empty() ? "the Agent offers no direct address" : Attach(direct_address);
    if (!error.empty() && path == DataPath::kDirect) {
        throw std::runtime_error("no direct data path to " + allocation.node_id() + ": " + error);
    }
}

// Returns why the direct path cannot be used, or nothing on success.
std::string Device::Session::Attach(const std::string &address) {
    brpc::ChannelOptions options;
    options.max_retry = 0;
    options.timeout_ms = 5'000;
    options.connect_timeout_ms = 500;
    auto &channel = direct.emplace();
    std::string error = "invalid address " + address;
    if (channel.Init(address.c_str(), &options) == 0) {
        // Name the session but keep its capability back until an Agent that
        // holds the session has answered. An address can lead elsewhere.
        data::AttachRequest request;
        request.set_task_id(id);
        request.set_allocation_id(allocation.allocation_id());
        request.set_lease_generation(allocation.lease().generation());
        data::AttachResponse reply;
        brpc::Controller rpc;
        rpc.set_timeout_ms(1'000);
        data::ComputeService_Stub(&channel).Attach(&rpc, &request, &reply, nullptr);
        if (!rpc.Failed() && reply.node_id() == allocation.node_id()) {
            max_payload = std::min<std::uint64_t>(reply.max_payload_bytes(), kMaxDirectBytes);
            return {};
        }
        error = rpc.Failed() ? rpc.ErrorText() : address + " belongs to another Agent";
    }
    direct.reset();
    return error;
}

Device::Device(Kind kind, const std::string &controller, std::uint32_t weight)
    : Device(Target{kind}, controller, weight) {}

Device::Device(Target target, const std::string &controller, std::uint32_t weight)
    : Device(std::move(target), controller, weight, {}) {}

Device::Device(Target target, const std::string &controller, std::uint32_t weight, const OnSubmitted &on_submitted)
    : session_(std::make_unique<Session>(controller)) {
    session_->Open(std::move(target), controller, weight, on_submitted);
}

Device::~Device() = default;
const std::string &Device::TaskId() const { return session_->id; }
const std::string &Device::NodeId() const { return session_->allocation.node_id(); }
const std::string &Device::DeviceName() const { return session_->device_name; }
const std::string &Device::Model() const { return session_->model; }
std::string_view Device::DataPathName() const { return session_->direct ? "direct" : "relay"; }

Device::Buffer Device::Allocate(std::uint32_t elements) {
    data::ComputeRequest request;
    request.mutable_allocate()->set_elements(elements);
    return {TaskId(), session_->Call(request).buffer()};
}

void Device::Upload(const Buffer &buffer, const std::vector<float> &values) {
    session_->Check(buffer.session);
    if (values.size() > kMaxElements) {
        throw std::invalid_argument("upload exceeds compute buffer limit");
    }
    data::ComputeRequest request;
    auto *op = request.mutable_upload();
    op->set_buffer(buffer.id);
    op->mutable_values()->Assign(values.begin(), values.end());
    session_->Call(request);
}

Device::Event Device::Matmul(const Buffer &a, const Buffer &b, const Buffer &out,
                             Shape shape) {
    session_->Check(a.session);
    session_->Check(b.session);
    session_->Check(out.session);
    data::ComputeRequest request;
    auto *op = request.mutable_matmul();
    op->set_left(a.id);
    op->set_right(b.id);
    op->set_output(out.id);
    op->set_rows(shape.rows);
    op->set_inner(shape.inner);
    op->set_columns(shape.columns);
    return {TaskId(), session_->Call(request).event()};
}

void Device::Wait(const Event &event) {
    (void)WaitWithMetrics(event);
}

Device::Metrics Device::WaitWithMetrics(const Event &event) {
    session_->Check(event.session);
    data::ComputeRequest request;
    request.mutable_wait()->set_event(event.id);
    const auto reply = session_->Call(request);
    return {reply.metrics().compute_ns(), reply.metrics().slices(), reply.metrics().timer()};
}

std::vector<float> Device::Download(const Buffer &buffer) {
    session_->Check(buffer.session);
    data::ComputeRequest request;
    request.mutable_download()->set_buffer(buffer.id);
    const auto result = session_->Call(request);
    return {result.values().begin(), result.values().end()};
}

void Device::OpenOperator(const std::string &config) {
    const auto needs = session_->needs;
    if (!needs) {
        throw std::logic_error("this session was not admitted for an operator");
    }
    session_->CheckPayload(config.size(), "operator configuration");
    data::ComputeRequest request;
    auto &open = *request.mutable_open_operator();
    open.set_name(needs->name);
    open.set_version(needs->version);
    open.set_config(config);
    session_->Call(request);
}

Device::OperatorResult Device::RunOperator(const std::string &input) {
    session_->CheckPayload(input.size(), "operator input");
    data::ComputeRequest request;
    request.mutable_run_operator()->set_input(input);
    auto reply = session_->Call(request);
    const auto &metrics = reply.metrics();
    return {std::move(*reply.mutable_output()), {metrics.compute_ns(), metrics.slices(), metrics.timer()}};
}

bool Device::SupportsFusedApply() const { return session_->supports_apply; }

std::string_view Device::LastYieldHint() const {
    if (session_->last_hint == data::YIELD_HINT_DRAIN) {
        return "drain";
    }
    if (session_->last_hint == data::YIELD_HINT_PRIORITY) {
        return "priority";
    }
    return "";
}

Device::Product Device::Apply(const Transform &plan, const std::vector<float> &input) {
    return Apply(plan, input, 1);
}

Device::Product Device::Apply(const Transform &plan, const std::vector<float> &input, std::uint32_t steps) {
    const auto &[a, b, out, shape] = plan;
    session_->Check(a.session);
    session_->Check(b.session);
    session_->Check(out.session);
    const auto [m, k, n] = shape;
    if (a.id == b.id || b.id == out.id || a.id == out.id || m == 0 || k == 0 || n == 0 ||
        m > kMaxDimension || k > kMaxDimension || n > kMaxDimension ||
        input.size() != static_cast<std::size_t>(m) * k ||
        !std::all_of(input.begin(), input.end(), [](float value) { return std::isfinite(value); })) {
        throw std::invalid_argument("invalid transform handles, shape or input length");
    }
    if (steps == 0 || steps > kMaxSteps || (steps > 1 && k != n)) {
        throw std::invalid_argument("expected 1..128 steps and square weights for iteration");
    }
    if (steps > 1 && !session_->supports_iteration) {
        throw std::runtime_error("compute Agent does not support resident iteration");
    }
    if (steps == 1 && !SupportsFusedApply()) {
        Upload(a, input);
        const auto metrics = WaitWithMetrics(Matmul(a, b, out, shape));
        return {Download(out), metrics};
    }
    data::ComputeRequest request;
    if (steps > 1) {
        request.mutable_iterate()->set_steps(steps);
    }
    auto &apply = steps == 1 ? *request.mutable_apply() : *request.mutable_iterate()->mutable_initial();
    auto &op = *apply.mutable_product();
    op.set_left(a.id);
    op.set_right(b.id);
    op.set_output(out.id);
    op.set_rows(m);
    op.set_inner(k);
    op.set_columns(n);
    apply.mutable_values()->Assign(input.begin(), input.end());
    const auto reply = session_->Call(request);
    if (static_cast<std::size_t>(reply.values_size()) != static_cast<std::size_t>(m) * n) {
        throw std::runtime_error("unexpected transform result length");
    }
    const auto &metrics = reply.metrics();
    return {{reply.values().begin(), reply.values().end()},
            {metrics.compute_ns(), metrics.slices(), metrics.timer()}};
}

static std::vector<Device::Match> Matches(const data::ComputeResponse &reply, std::uint32_t count) {
    if (static_cast<std::uint32_t>(reply.matches_size()) != count) {
        throw std::runtime_error("unexpected result count");
    }
    std::vector<Device::Match> result;
    for (const auto &match : reply.matches()) {
        if (!std::isfinite(match.score())) {
            throw std::runtime_error("non-finite top-k result");
        }
        result.push_back({match.index(), match.score()});
    }
    return result;
}

std::vector<Device::Match> Device::TopK(const std::vector<Buffer> &scores, std::uint32_t parts,
                                        std::uint32_t count) {
    if (!session_->supports_ranking) {
        throw std::runtime_error("compute Agent does not support top-k");
    }
    if (scores.empty() || scores.size() > kMaxScoreBuffers || parts == 0 || parts > kMaxParts ||
        scores.size() % parts != 0 || count == 0 || count > kMaxRanked) {
        throw std::invalid_argument("invalid score buffer layout or result count");
    }
    data::ComputeRequest request;
    auto &op = *request.mutable_top_k();
    op.set_parts(parts);
    op.set_count(count);
    for (const auto &score : scores) {
        session_->Check(score.session);
        op.add_buffers(score.id);
    }
    return Matches(session_->Call(request), count);
}

bool Device::SupportsSearch() const { return session_->supports_search; }

Device::SearchResult Device::Search(SearchPlan plan, const std::vector<float> &values, std::uint32_t count) {
    const auto &[bank, queries, scores, query_count] = plan;
    data::ComputeRequest request;
    auto &search = *request.mutable_search();
    if (query_count > 1) {
        search.set_query_count(query_count);
    }
    auto &rank = *search.mutable_rank();
    rank.set_count(count);
    rank.set_parts(static_cast<std::uint32_t>(queries.size()));
    search.mutable_values()->Assign(values.begin(), values.end());
    for (const auto &buffer : bank) {
        session_->Check(buffer.session);
        search.add_candidates(buffer.id);
    }
    for (const auto &buffer : queries) {
        session_->Check(buffer.session);
        search.add_query_buffers(buffer.id);
    }
    for (const auto &buffer : scores) {
        session_->Check(buffer.session);
        rank.add_buffers(buffer.id);
    }
    const auto reply = session_->Call(request);
    const auto &metrics = reply.metrics();
    return {Matches(reply, count * query_count), {metrics.compute_ns(), metrics.slices(), metrics.timer()}};
}

void Device::Release() {
    if (!session_->submitted) {
        return;
    }
    data::ComputeRequest request;
    request.mutable_release();
    session_->Call(request);
    session_->submitted = false;
}

} // namespace drex::compute
