#include "compute/service.h"

#include "agent/providers/linux_cpu_provider.h"
#include "common/compute_wire.h"
#include "common/control_limits.h"
#include "compute/capability.h"
#include "compute/target.h"

#include <openssl/crypto.h>
#include <sched.h>

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

namespace drex::compute {
using Result = agent::CommandExecutionResult;
namespace api = control::v1;

namespace {
std::vector<std::uint32_t> HostCpus(std::uint32_t limit) {
    if (limit == 0 || limit > kMaxSessions) {
        throw std::invalid_argument("max_sessions must be 1..8");
    }
    // A container, taskset or a delegated CPU set can expose sparse IDs.
    // Use the Linux mask, not the host's online hardware thread count.
    constexpr auto count = control_limits::kMaximumCpuCoreIds;
    const auto release = [](cpu_set_t *set) { CPU_FREE(set); };
    std::unique_ptr<cpu_set_t, decltype(release)> allowed(CPU_ALLOC(count), release);
    const auto bytes = CPU_ALLOC_SIZE(count);
    if (!allowed || sched_getaffinity(0, bytes, allowed.get()) != 0) {
        throw std::runtime_error("cannot read compute Agent CPU affinity");
    }
    std::vector<std::uint32_t> ids;
    for (std::uint32_t cpu = 0; cpu < count && ids.size() < limit; ++cpu) {
        if (CPU_ISSET_S(cpu, bytes, allowed.get())) {
            ids.push_back(cpu);
        }
    }
    if (ids.size() != limit) {
        throw std::invalid_argument("max_sessions exceeds the compute Agent CPU affinity");
    }
    return ids;
}

std::size_t HostSlot(const resource::NodeDescriptor &node, std::uint32_t cpu) {
    const auto &ids = node.cpu_core_ids;
    if (ids.empty()) {
        return cpu;
    }
    const auto it = std::find(ids.begin(), ids.end(), cpu);
    return it == ids.end() ? node.cpu_core_count : static_cast<std::size_t>(it - ids.begin());
}

void DescribeHostCpu(resource::ComputeResourceDescriptor &slot) {
    // Keep execution capacity in session units. The process Agent's CPU
    // provider supplies only descriptive identity, not another reservation.
    const auto host = agent::LinuxCpuProvider().Discover();
    if (!host.ok() || host.inventory.compute_resources.size() != 1) {
        return;
    }
    const auto &cpu = host.inventory.compute_resources.front();
    if (!cpu.model.empty() && cpu.model != "unknown") {
        slot.model = cpu.model;
    }
    slot.vendor = cpu.vendor;
    if (const auto arch = cpu.labels.find("architecture"); arch != cpu.labels.end()) {
        slot.labels["architecture"] = arch->second;
    }
}
} // namespace

resource::NodeDescriptor Inventory(const AgentOptions &options, const Backend &backend,
                                   const OperatorRegistry *operators) {
    const auto &[id, endpoint, device, limit, tier, direct_address] = options;
    resource::NodeDescriptor node;
    node.cpu_core_ids = HostCpus(limit);
    node.node_id = id;
    node.endpoint = endpoint;
    node.accepts_tasks = true;
    node.compute_sessions_only = true;
    node.cpu_core_count = limit;
    node.memory_bytes = limit * kHostBytes;
    auto &slot = node.compute_resources.emplace_back();
    const auto target = Target::Parse(device);
    slot.kind = target.kind;
    slot.custom_kind = target.custom_kind;
    slot.tier = tier;
    if (const auto board = backend.Board()) {
        if (board->target.Name() != target.Name() ||
            board->usable_bytes < limit * kSessionBytes) {
            throw std::invalid_argument("provider identity or capacity does not match requested sessions");
        }
        slot.vendor = board->vendor;
        slot.resource_id = target.Name() + ":" + board->uid;
        slot.labels["drex.provider"] = backend.HasPrimitives() ? "native-v1" : "operators-v1";
        slot.labels["drex.device.uid"] = board->uid;
    } else if (slot.kind == resource::ComputeKind::kGpu) {
        const auto uuid = backend.GpuUuid();
        if (uuid.empty()) {
            throw std::invalid_argument("GPU compute slots require a device UUID");
        }
        slot.resource_id = "gpu:" + uuid;
        slot.labels["uuid"] = uuid;
    } else if (target.simulated) {
        slot.resource_id = target.Name() + "-0";
    } else if (target.kind == Kind::kCpu) {
        slot.resource_id = "cpu-0";
    } else {
        throw std::invalid_argument("no hardware backend for " + device);
    }
    const bool primitives = backend.HasPrimitives();
    slot.model = target.simulated && primitives ? "CPU reference: " + device + " (" + backend.Model() + ")" : backend.Model();
    if (target.kind == Kind::kCpu) {
        DescribeHostCpu(slot);
    } else if (target.kind == Kind::kGpu) {
        slot.vendor = "NVIDIA";
    }
    if (primitives) {
        slot.profile = target.Profile();
    } else {
        slot.profile = target.simulated ? kOperatorReferenceProfile : kOperatorProfile;
    }
    slot.labels["simulated"] = target.simulated ? "true" : "false";
    slot.labels["hardware_backed"] = target.simulated ? "false" : "true";
    slot.capacity = {limit * kSessionBytes, limit, 100};
    slot.labels["drex.runtime"] = "compute-v1";
    slot.labels[kNodeLabel] = id;
    if (primitives) {
        slot.labels[kRankingLabel] = kRankingMode;
        slot.labels[kSearchLabel] = kSearchMode;
        slot.labels[kQueryBatchLabel] = kQueryBatchMode;
        slot.labels[kApplyLabel] = kApplyMode;
        slot.labels[kIterateLabel] = kIterateMode;
    }
    if (operators != nullptr) {
        for (const auto &item : operators->List()) {
            slot.labels[kOperatorLabel + item.name] = std::to_string(item.version);
            slot.labels[kOperatorInfoLabel + item.name] =
                std::string(item.native ? "native" : "portable") + " " + std::to_string(item.sample_time.count());
        }
    }
    slot.labels[kLeaseLabel] = kLeaseMode;
    if (!direct_address.empty()) {
        slot.labels[kDirectLabel] = direct_address;
    }
    if (limit > 1) {
        slot.labels[kSharingLabel] = kSharingMode;
        slot.labels["drex.control.backend"] = "drex-native";
        slot.labels["drex.control.policy"] = "weighted-service";
        slot.labels["drex.control.share"] = "relative";
        slot.labels["drex.control.timer"] = backend.TimingSource();
        slot.labels["drex.control.granularity"] = primitives ? "matmul-rows" : "operator-steps";
        slot.labels["drex.isolation.compute"] = "false";
        slot.labels["drex.isolation.memory"] = "false";
    }
    return node;
}

Service::Service(Backend &backend, const resource::NodeDescriptor &node, Reporter report,
                 const OperatorRegistry *operators)
    : backend_(backend), operators_(operators), report_(std::move(report)), node_(node), generations_(node.cpu_core_count),
      worker_(&Service::Dispatch, this) {}

Service::~Service() {
    {
        auto lock = Enter();
        stopping_ = true;
        changed_.notify_all();
    }
    worker_.join();
}

std::size_t Service::ActiveCount() {
    auto lock = Enter();
    ExpireLocked();
    return sessions_.size();
}

std::uint32_t Service::ReservedLocked() const {
    std::uint32_t total = 0;
    for (const auto &entry : sessions_) {
        total += entry.second.weight;
    }
    return total;
}

Service::Sessions::iterator Service::RemoveLocked(Sessions::iterator session) {
    dispatcher_.Remove(session->first);
    changed_.notify_all();
    return sessions_.erase(session);
}

void Service::ExpireLocked() {
    const auto now = Clock::now();
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (now >= it->second.deadline) {
            it = RemoveLocked(it);
        } else {
            ++it;
        }
    }
}

void Service::ForgetRegistration() {
    auto lock = Enter();
    sessions_.clear();
    generations_.assign(node_.cpu_core_count, 0);
    dispatcher_ = {};
    changed_.notify_all();
}

std::unique_lock<std::mutex> Service::Enter() {
    // Announce control or data requests before blocking on a running slice.
    // A mutex alone does not guarantee that a queued cancellation gets a turn.
    ++incoming_;
    std::unique_lock<std::mutex> lock(mutex_);
    if (--incoming_ == 0) {
        changed_.notify_all();
    }
    return lock;
}

void Service::Dispatch() {
    constexpr auto kFullRows = static_cast<std::uint32_t>(kMaxDimension);
    const bool gpu = node_.compute_resources.front().kind == Kind::kGpu;
    const bool fpga = node_.compute_resources.front().kind == Kind::kFpga;
    std::unique_lock<std::mutex> lock(mutex_);
    while (!stopping_) {
        if (incoming_ != 0) {
            changed_.wait(lock);
            continue;
        }
        ExpireLocked();
        const auto id = dispatcher_.Next();
        if (!id) {
            const auto earliest = std::min_element(sessions_.begin(), sessions_.end(), [](const auto &a, const auto &b) {
                return a.second.deadline < b.second.deadline;
            });
            if (earliest == sessions_.end()) {
                changed_.wait(lock);
            } else {
                const auto expiry = earliest->second.deadline;
                changed_.wait_until(lock, expiry);
            }
            continue;
        }
        // Keep the buffers and device handle stable until this bounded slice
        // completes. A cancelled session never leaves raw pointers in a queue.
        auto &session = sessions_.at(*id);
        auto &ops = session.operations;
        // A weight of 100 excludes other allocations on this device. Avoid
        // synchronizing a CUDA event per 32 rows in that case, but still
        // reconsider cancellation and weight changes after every product.
        const bool exclusive = node_.cpu_core_count == 1 || (gpu && session.weight == 100);
        const auto size = exclusive ? kFullRows : ops.SharedSliceRows(gpu);
        const auto elapsed = ops.RunSlice(size, dispatcher_.Contended());
        dispatcher_.Charge(*id, static_cast<std::uint64_t>(elapsed.count()));
        if (!ops.HasWork()) {
            if (fpga && !exclusive && ops.HasLocalWaiter() && !ops.IsSearch()) {
                // Preserve service across a synchronous matrix round trip.
                // Bound the window to one 512-row product and 128 ms even
                // if the provider stalled. Charge() costs are nanoseconds.
                constexpr auto kMaxSlice = std::chrono::milliseconds(8);
                const auto slice = std::min(elapsed, std::chrono::nanoseconds{kMaxSlice});
                const auto window = slice * 16;
                session.refill_until = Clock::now() + window;
                dispatcher_.PauseForRefill(*id, static_cast<std::uint64_t>(window.count()));
            } else {
                dispatcher_.SetReady(*id, false);
            }
            changed_.notify_all();
            if (ops.HasLocalWaiter() && dispatcher_.Next()) {
                // A fused RPC is already waiting under this lock. Give it
                // a chance to collect the result before another long chain
                // wins the mutex again. Never wait for a future remote Wait.
                changed_.wait_for(lock, std::chrono::milliseconds(1), [&] {
                    const auto owner = sessions_.find(*id);
                    return stopping_ || owner == sessions_.end() || !owner->second.operations.HasLocalWaiter();
                });
            }
        }
        lock.unlock();
        std::this_thread::yield();
        lock.lock();
    }
}

Result Service::Launch(const api::LaunchTaskCommand &launch) {
    const auto &a = launch.allocation();
    const auto &process = launch.process();
    const auto &slot = node_.compute_resources.front();
    const auto kind = wire::ToProto(slot.kind);
    const auto remaining = a.lease().remaining_duration_ms();
    const auto host = a.cpu_core_ids_size() == 1 ? HostSlot(node_, a.cpu_core_ids(0)) : node_.cpu_core_count;
    if (a.node_id() != node_.node_id || a.task_id().empty() || a.allocation_id().empty() ||
        a.lease().generation() == 0 || remaining == 0 || remaining > 60'000 ||
        !process.argv().empty() || !process.environment().empty() || !process.working_directory().empty() ||
        process.compute_session_digest().size() != 32 ||
        a.compute_resources_size() != 1 || a.compute_resources(0).resource_id() != slot.resource_id ||
        a.compute_resources(0).kind() != kind || a.compute_resources(0).custom_kind() != slot.custom_kind ||
        a.compute_resources(0).profile() != slot.profile ||
        a.compute_resources(0).tier() != wire::ToProto(slot.tier) ||
        a.compute_resources(0).compute_units() != 1 ||
        host >= node_.cpu_core_count ||
        a.compute_resources(0).utilization_percent() == 0 || a.compute_resources(0).utilization_percent() > 100 ||
        (node_.cpu_core_count == 1 && a.compute_resources(0).utilization_percent() != 100) ||
        a.compute_resources(0).memory_bytes() != kSessionBytes || a.memory_bytes() != kHostBytes) {
        return Result::Rejected("unsupported compute session allocation");
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(remaining);
    auto lock = Enter();
    ExpireLocked();
    const auto &id = a.allocation_id();
    const auto found = sessions_.find(id);
    if (found != sessions_.end()) {
        const auto &session = found->second;
        const auto &original = session.allocation;
        if (original.task_id() == a.task_id() && original.lease().generation() == a.lease().generation() &&
            original.cpu_core_ids(0) == a.cpu_core_ids(0) &&
            original.compute_resources(0).utilization_percent() == a.compute_resources(0).utilization_percent() &&
            session.digest == process.compute_session_digest()) {
            return Result::Applied("session already launched");
        }
        return Result::Rejected("allocation identity conflict");
    }
    auto &generation = generations_.at(host);
    if (a.lease().generation() <= generation || deadline <= Clock::now()) {
        return Result::Rejected("stale or expired compute launch");
    }
    const auto weight = a.compute_resources(0).utilization_percent();
    if (sessions_.size() >= node_.cpu_core_count || weight + ReservedLocked() > 100) {
        return Result::Retryable("compute capacity exhausted");
    }
    for (const auto &entry : sessions_) {
        if (entry.second.allocation.cpu_core_ids(0) == a.cpu_core_ids(0)) {
            return Result::Retryable("compute session slot occupied");
        }
    }
    if (!dispatcher_.Add(id, weight)) {
        return Result::Rejected("invalid compute queue");
    }
    dispatcher_.SetReady(id, false);
    sessions_.try_emplace(id, launch, deadline, backend_, operators_);
    generation = a.lease().generation();
    changed_.notify_all();
    return Result::Applied("compute session active");
}

Result Service::Cancel(const api::CancelTaskCommand &cancel) {
    auto lock = Enter();
    const auto it = sessions_.find(cancel.allocation_id());
    if (it == sessions_.end()) {
        return Result::Applied("session not present");
    }
    const auto &allocation = it->second.allocation;
    if (allocation.task_id() != cancel.task_id() || allocation.lease().generation() != cancel.lease_generation()) {
        return Result::Rejected("cancellation identity mismatch");
    }
    RemoveLocked(it);
    return Result::Applied("compute session closed");
}

Result Service::UpdateComputeShare(const api::UpdateTaskComputeShareCommand &update) {
    auto lock = Enter();
    ExpireLocked();
    const auto it = sessions_.find(update.allocation_id());
    if (node_.cpu_core_count < 2 || it == sessions_.end()) {
        return Result::Rejected("inactive or exclusive compute session");
    }
    auto &session = it->second;
    const auto &a = session.allocation;
    const auto weight = update.utilization_percent();
    if (a.task_id() != update.task_id() || a.lease().generation() != update.lease_generation() ||
        a.compute_resources(0).resource_id() != update.resource_id() ||
        update.revision() == 0 || update.revision() < session.revision ||
        (update.revision() == session.revision && weight != session.weight)) {
        return Result::Rejected("compute update identity or revision mismatch");
    }
    if (weight == 0 || weight > 100 || ReservedLocked() - session.weight + weight > 100 ||
        !dispatcher_.Reweight(it->first, weight)) {
        return Result::Rejected("invalid or overcommitted compute share");
    }
    session.revision = update.revision();
    session.weight = weight;
    return Result::Applied("compute share applied");
}

template <class Request>
Service::Sessions::iterator Service::FindLocked(const Request &request) {
    const auto it = sessions_.find(request.allocation_id());
    return it != sessions_.end() && request.task_id() == it->second.allocation.task_id() &&
                   request.lease_generation() == it->second.allocation.lease().generation()
               ? it
               : sessions_.end();
}

bool Service::Holds(const v1::AttachRequest &request) {
    auto lock = Enter();
    ExpireLocked();
    return FindLocked(request) != sessions_.end();
}

bool Service::Authorized(const v1::ComputeRequest &request) {
    const auto digest = Digest(request.capability());
    auto lock = Enter();
    ExpireLocked();
    const auto it = FindLocked(request);
    return it != sessions_.end() && it->second.digest.size() == digest.size() &&
           CRYPTO_memcmp(it->second.digest.data(), digest.data(), digest.size()) == 0;
}

// Marks a session busy for the length of one Execute call. The session can
// disappear during the call, so look it up again instead of keeping a pointer.
class Service::Turn {
  public:
    Turn(Service &service, const v1::ComputeRequest &request) : service_(service), id_(request.allocation_id()) {
        // More time can be granted while the session works.
        if (request.has_refresh()) {
            return;
        }
        const auto it = service_.FindLocked(request);
        if (it != service_.sessions_.end()) {
            if (it->second.busy) {
                throw std::runtime_error("compute session is busy with another operation");
            }
            it->second.busy = owner_ = true;
        }
    }
    Turn(const Turn &) = delete;
    Turn &operator=(const Turn &) = delete;
    ~Turn() { EndLocked(); }
    void EndLocked() {
        if (owner_) {
            const auto it = service_.sessions_.find(id_);
            if (it != service_.sessions_.end()) {
                it->second.busy = false;
            }
            owner_ = false;
        }
    }

  private:
    Service &service_;
    const std::string &id_;
    bool owner_{false};
};

void Service::Execute(const v1::ComputeRequest &request, v1::ComputeResponse &reply,
                      std::optional<Clock::time_point> refresh_deadline) {
    auto lock = Enter();
    ExpireLocked();
    Turn turn(*this, request);
    v1::ComputeRequest wait;
    for (;;) {
        const auto it = FindLocked(request);
        if (it == sessions_.end()) {
            throw std::runtime_error("inactive compute session");
        }
        if (request.has_refresh() || refresh_deadline) {
            const auto now = Clock::now();
            if (!request.has_refresh() || !refresh_deadline || *refresh_deadline <= now ||
                *refresh_deadline > now + kMaxSessionLease || it->second.deadline <= now) {
                throw std::invalid_argument("invalid compute lease grant");
            }
            it->second.deadline = std::max(it->second.deadline, *refresh_deadline);
            reply.set_refreshed(true);
            changed_.notify_all();
            return;
        }
        auto &ops = it->second.operations;
        const auto &operation = wait.has_wait() ? wait : request;
        if (operation.has_wait() && ops.WaitingFor(operation.wait().event())) {
            const auto deadline = it->second.deadline;
            changed_.wait_until(lock, deadline);
            // Cancellation, expiry and registration loss can remove the session.
            ExpireLocked();
            continue;
        }
        if (wait.has_wait()) {
            // The dispatcher can only reacquire after Execute has consumed
            // this event (including the backend-error path).
            changed_.notify_all();
        }
        if (const auto ranking = ops.Execute(operation, reply)) {
            // Host-only selection can overlap another session's work. This
            // snapshot has no references to the session or device buffers.
            turn.EndLocked();
            lock.unlock();
            ranking->WriteTo(reply);
            return;
        }
        const bool fused = operation.has_search() || operation.has_apply() || operation.has_iterate() ||
                           operation.has_run_operator();
        if (operation.has_matmul() || fused) {
            auto &until = it->second.refill_until;
            if (until != Clock::time_point{}) {
                if (Clock::now() >= until || operation.has_search() || operation.has_matmul()) {
                    dispatcher_.SetReady(it->first, false);
                }
                until = {};
            }
            dispatcher_.SetReady(it->first, true);
            changed_.notify_all();
            if (fused) {
                // Wait locally on the same event mechanism. The dispatcher
                // still arbitrates every slice with other runnable queues.
                wait.mutable_wait()->set_event(reply.event());
                reply.clear_event();
                continue;
            }
        } else if (operation.has_release()) {
            const agent::TaskStateReport report{request.task_id(), request.lease_generation(),
                                                api::TASK_STATE_SUCCEEDED, "compute session released"};
            turn.EndLocked();
            RemoveLocked(it);
            lock.unlock();
            const auto status = report_(report);
            if (!status.ok()) {
                throw std::runtime_error(status.message);
            }
        }
        return;
    }
}

} // namespace drex::compute
