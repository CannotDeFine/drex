#include "compute/capability.h"
#include "compute/direct_service.h"
#include "compute/progress_reporter.h"
#include "compute/service.h"

#include <brpc/controller.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <iostream>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
namespace api = drex::control::v1;
namespace compute = drex::compute;
namespace data = drex::compute::v1;
using namespace std::chrono_literals;

void Check(bool ok, const std::string &what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

// A CPU device that can take its time over every slice of a product.
class SlowCpu final : public compute::Backend {
  public:
    std::string Model() const override { return "test"; }
    compute::Memory Allocate(std::size_t n) override { return cpu_->Allocate(n); }
    void Upload(void *dst, const float *src, std::size_t n) override { cpu_->Upload(dst, src, n); }
    void Download(float *dst, const void *src, std::size_t n) override { cpu_->Download(dst, src, n); }
    void Matmul(const compute::Slice &slice) override {
        ++slices;
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
        cpu_->Matmul(slice);
    }
    std::atomic<int> slices{0};
    std::atomic<int> delay_ms{0};

  private:
    std::unique_ptr<Backend> cpu_{compute::MakeBackend("cpu")};
};

const std::string kCapability(32, 'c');

api::LaunchTaskCommand Launch(std::uint32_t ordinal) {
    api::LaunchTaskCommand command;
    command.mutable_process()->set_compute_session_digest(compute::Digest(kCapability));
    auto &a = *command.mutable_allocation();
    a.set_node_id("test");
    a.set_task_id("task-" + std::to_string(ordinal));
    a.set_allocation_id("allocation-" + std::to_string(ordinal));
    a.mutable_lease()->set_generation(ordinal + 1);
    a.mutable_lease()->set_remaining_duration_ms(60'000);
    a.add_cpu_core_ids(ordinal);
    a.set_memory_bytes(compute::kHostBytes);
    auto &slot = *a.add_compute_resources();
    slot.set_kind(api::COMPUTE_KIND_CPU);
    slot.set_resource_id("cpu-0");
    slot.set_profile(compute::kProfile);
    slot.set_tier(api::COMPUTE_TIER_MEDIUM);
    slot.set_compute_units(1);
    slot.set_utilization_percent(50);
    slot.set_memory_bytes(compute::kSessionBytes);
    return command;
}

template <typename Request>
Request For(std::uint32_t ordinal) {
    Request request;
    request.set_task_id("task-" + std::to_string(ordinal));
    request.set_allocation_id("allocation-" + std::to_string(ordinal));
    request.set_lease_generation(ordinal + 1);
    return request;
}

data::ComputeRequest Operation(std::uint32_t ordinal) {
    auto request = For<data::ComputeRequest>(ordinal);
    request.set_capability(kCapability);
    return request;
}

auto MakeNode(const SlowCpu &backend) {
    auto node = compute::Inventory({"test", "127.0.0.1:1234", "cpu"}, backend);
    node.cpu_core_count = 2;
    node.cpu_core_ids = {0, 1};
    node.memory_bytes *= 2;
    auto &slot = node.compute_resources.front();
    slot.capacity.compute_units = 2;
    slot.capacity.memory_bytes *= 2;
    slot.labels[compute::kSharingLabel] = compute::kSharingMode;
    return node;
}

data::PollRequest Identity() {
    data::PollRequest agent;
    agent.set_node_id("test");
    agent.set_agent_instance_id("instance");
    return agent;
}

// Completes a call made without a network. ThreadSanitizer cannot follow the
// scheduler of bRPC, so compute_direct_data_test covers the real transport.
class Done final : public google::protobuf::Closure {
  public:
    void Run() override {
        // Notify under the lock: the waiter destroys this object next.
        const std::lock_guard<std::mutex> lock(mutex_);
        done_ = true;
        changed_.notify_all();
    }
    void Wait() {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [this] { return done_; });
    }

  private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool done_{false};
};

// The parts of one Agent that take part in direct data.
class Agent {
  public:
    Agent()
        : service_(backend, MakeNode(backend), [this](const drex::agent::TaskStateReport &report) {
              const std::lock_guard<std::mutex> lock(mutex_);
              log_.push_back("released " + report.task_id);
              return drex::agent::ControllerCallResult::Success();
          }),
          progress_(Identity(), [this](const data::ProgressReport &report) {
              std::this_thread::sleep_for(20ms); // Let a premature release overtake it.
              const std::lock_guard<std::mutex> lock(mutex_);
              std::optional<data::ProgressAck> ack{std::in_place};
              for (const auto &item : report.operations()) {
                  log_.push_back("progress " + item.task_id());
                  reports_.push_back(item);
                  ack->add_yield_hints(item.request_yield_hint() ? data::YIELD_HINT_DRAIN : data::YIELD_HINT_NONE);
              }
              return ack;
          }),
          direct_(service_, progress_, "test", 2) {}
    Agent(const Agent &) = delete;
    Agent &operator=(const Agent &) = delete;

    // Returns the error text, empty on success.
    std::string Call(const data::ComputeRequest &request, data::ComputeResponse *reply = nullptr) {
        data::ComputeResponse response;
        brpc::Controller rpc;
        Done done;
        direct_.Invoke(&rpc, &request, &response, &done);
        done.Wait();
        if (reply != nullptr) {
            *reply = std::move(response);
        }
        return rpc.Failed() ? rpc.ErrorText() : "";
    }
    std::string Attach(const data::AttachRequest &request, data::AttachResponse *reply) {
        brpc::Controller rpc;
        Done done;
        direct_.Attach(&rpc, &request, reply, &done);
        done.Wait();
        return rpc.Failed() ? rpc.ErrorText() : "";
    }
    std::uint32_t Allocate(data::ComputeRequest request, std::uint32_t elements) {
        request.mutable_allocate()->set_elements(elements);
        data::ComputeResponse reply;
        Check(Call(request, &reply).empty(), "allocate a buffer");
        return reply.buffer();
    }
    struct Column {
        float value;
        float weight;
        std::uint32_t rows{1};
    };
    // A column of equal values times one weight, ready to run.
    data::ComputeRequest Product(std::uint32_t ordinal, Column column) {
        const auto [input, weight, rows] = column;
        const auto a = Allocate(Operation(ordinal), rows);
        const auto b = Allocate(Operation(ordinal), 1);
        const auto c = Allocate(Operation(ordinal), rows);
        auto upload = Operation(ordinal);
        upload.mutable_upload()->set_buffer(b);
        upload.mutable_upload()->add_values(weight);
        Check(Call(upload).empty(), "upload the weight");
        auto request = Operation(ordinal);
        request.mutable_apply()->mutable_values()->Resize(static_cast<int>(rows), input);
        auto &op = *request.mutable_apply()->mutable_product();
        op.set_left(a);
        op.set_right(b);
        op.set_output(c);
        op.set_rows(rows);
        op.set_inner(1);
        op.set_columns(1);
        return request;
    }
    compute::Service &Sessions() { return service_; }
    std::vector<std::string> Log() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return log_;
    }
    std::vector<data::Progress> Reports() {
        const std::lock_guard<std::mutex> lock(mutex_);
        return reports_;
    }

    SlowCpu backend;

  private:
    std::mutex mutex_;
    std::vector<std::string> log_;
    std::vector<data::Progress> reports_;
    compute::Service service_;
    compute::ProgressReporter progress_;
    compute::DirectService direct_;
};

void TestAuthorization() {
    Agent agent;
    auto attach = For<data::AttachRequest>(0);
    data::AttachResponse attached;
    Check(!agent.Attach(attach, &attached).empty(), "attached to a session that does not exist");
    Check(agent.Sessions().Launch(Launch(0)).applied(), "launch");
    Check(agent.Attach(attach, &attached).empty() && attached.node_id() == "test" &&
              attached.max_payload_bytes() == compute::kMaxDirectBytes,
          "attach to a live session");
    attach.set_lease_generation(7);
    Check(!agent.Attach(attach, &attached).empty(), "attached with a stale lease");

    auto request = Operation(0);
    request.mutable_allocate()->set_elements(1);
    const auto refused = [&](const data::ComputeRequest &bad) {
        return agent.Call(bad).find("unauthorized") != std::string::npos;
    };
    auto bad = request;
    bad.clear_capability();
    Check(refused(bad), "no capability");
    bad.set_capability(std::string(32, 'x'));
    Check(refused(bad), "wrong capability");
    bad = request;
    bad.set_task_id("task-1");
    Check(refused(bad), "task of another session");
    bad = request;
    bad.set_lease_generation(2);
    Check(refused(bad), "stale generation");
    Check(agent.Call(request).empty(), "owner was refused");

    auto refresh = Operation(0);
    refresh.mutable_refresh();
    Check(agent.Call(refresh).find("through the Controller") != std::string::npos, "an Agent granted itself time");
    Check(agent.Sessions().Cancel(For<api::CancelTaskCommand>(0)).applied() && refused(request),
          "canceled session still served");
}

void TestOneOperationPerSession() {
    Agent agent;
    Check(agent.Sessions().Launch(Launch(0)).applied() && agent.Sessions().Launch(Launch(1)).applied(), "launch");
    // 16 slices of 32 rows. Other calls are answered between two of them.
    const auto product = agent.Product(0, {3, 2, 512});
    const auto start = [&] {
        const auto before = agent.backend.slices.load();
        agent.backend.delay_ms = 20;
        auto running = std::async(std::launch::async, [&] { return agent.Call(product); });
        while (agent.backend.slices == before) {
            std::this_thread::sleep_for(1ms);
        }
        return running;
    };
    auto running = start();
    const auto refused = agent.Call(product);
    Check(refused.find("busy") != std::string::npos, "concurrent operation: " + refused);
    Check(running.wait_for(0ms) == std::future_status::timeout && running.get().empty(), "the first one was disturbed");
    Check(agent.Call(product).empty(), "the session stayed busy");

    // Only cancellation ends a session in the middle of its work.
    running = start();
    auto release = Operation(0);
    release.mutable_release();
    Check(agent.Call(release).find("busy") != std::string::npos, "released a session that still works");
    const auto slices = agent.backend.slices.load();
    Check(agent.Sessions().Cancel(For<api::CancelTaskCommand>(0)).applied(), "cancel");
    Check(running.get().find("inactive") != std::string::npos && agent.backend.slices - slices < 8,
          "canceled work kept running");
    agent.backend.delay_ms = 0;

    // Two sessions are independent, and a failed call frees its session.
    auto invalid = Operation(1);
    invalid.mutable_download()->set_buffer(99);
    Check(!agent.Call(invalid).empty() && !agent.Call(invalid).empty(), "invalid download");
    data::ComputeResponse reply;
    Check(agent.Call(agent.Product(1, {5, 4}), &reply).empty() && reply.values_size() == 1 && reply.values(0) == 20,
          "session after a failed call");
}

void TestAccounting() {
    Agent agent;
    Check(agent.Sessions().Launch(Launch(0)).applied(), "launch");
    auto product = agent.Product(0, {3, 2});
    data::ComputeResponse reply;
    Check(agent.Call(product, &reply).empty() && reply.values(0) == 6 && reply.yield_hint() == data::YIELD_HINT_NONE,
          "unadvised product");
    product.set_request_yield_hint(true);
    Check(agent.Call(product, &reply).empty() && reply.yield_hint() == data::YIELD_HINT_DRAIN,
          "the Controller's advice did not reach the client");
    Check(agent.Call(product).empty(), "third product");
    product.set_request_yield_hint(false);
    Check(agent.Call(product).empty(), "fourth product");
    auto release = Operation(0);
    release.mutable_release();
    Check(agent.Call(release).empty() && agent.Sessions().ActiveCount() == 0, "release");

    // One upload and four products, all accounted for before the session ended.
    const auto log = agent.Log();
    const auto reports = agent.Reports();
    Check(log.size() == 6 && log.back() == "released task-0", "the release overtook its accounting");
    Check(reports.size() == 5 && !reports[0].completed_batch() && reports[0].input_bytes() == sizeof(float), "upload");
    for (std::size_t i = 1; i < reports.size(); ++i) {
        Check(reports[i].completed_batch() && reports[i].input_bytes() == sizeof(float) &&
                  reports[i].allocation_id() == "allocation-0" && reports[i].metrics().macs() == 1,
              "product " + std::to_string(i));
    }
}

void TestReporter() {
    std::atomic<bool> open{false};
    std::atomic<bool> lose{false};
    std::mutex mutex;
    std::vector<int> sizes;
    compute::ProgressReporter reporter(Identity(), [&](const data::ProgressReport &report) {
        while (!open) {
            std::this_thread::sleep_for(1ms);
        }
        const std::lock_guard<std::mutex> lock(mutex);
        Check(report.agent().agent_instance_id() == "instance", "report identity");
        sizes.push_back(report.operations_size());
        std::optional<data::ProgressAck> ack;
        if (!lose) {
            ack.emplace();
            for (const auto &item : report.operations()) {
                ack->add_yield_hints(item.task_id() == "drain" ? data::YIELD_HINT_DRAIN : data::YIELD_HINT_PRIORITY);
            }
        }
        return ack;
    });
    const auto named = [](const char *task) {
        data::Progress progress;
        progress.set_task_id(task);
        return progress;
    };
    constexpr int kCount = 150;
    for (int i = 0; i < kCount; ++i) {
        reporter.Add(named("other"));
    }
    // Two sessions ask inside one batch. Each must get its own answer.
    auto drain = std::async(std::launch::async, [&] { return reporter.Ask(named("drain")); });
    auto priority = std::async(std::launch::async, [&] { return reporter.Ask(named("priority")); });
    std::this_thread::sleep_for(50ms);
    open = true;
    Check(drain.get() == data::YIELD_HINT_DRAIN && priority.get() == data::YIELD_HINT_PRIORITY, "mixed up advice");
    reporter.Flush();
    {
        const std::lock_guard<std::mutex> lock(mutex);
        int total = 0;
        for (const auto size : sizes) {
            Check(size > 0 && size <= static_cast<int>(compute::kMaxProgressReport), "report size");
            total += size;
        }
        Check(total == kCount + 2 && sizes.size() <= 5, "operations were lost, repeated or sent one by one");
        sizes.clear();
    }
    // An unreachable Controller costs the report, never the operation.
    lose = true;
    Check(reporter.Ask(named("drain")) == data::YIELD_HINT_NONE, "advice from a lost report");
    reporter.Flush();
    const std::lock_guard<std::mutex> lock(mutex);
    Check(sizes == std::vector{1}, "a lost report was replayed");
}
} // namespace

int main() {
    try {
        TestAuthorization();
        TestOneOperationPerSession();
        TestAccounting();
        TestReporter();
        std::cout << "compute_direct_test: PASS\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "FAIL: " << error.what() << '\n';
        return 1;
    }
}
