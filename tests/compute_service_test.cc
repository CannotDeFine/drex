#include "compute/service.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
namespace api = drex::control::v1;
namespace data = drex::compute::v1;
using namespace std::chrono_literals;
using drex::compute::Service;

void Check(bool ok, const char *what) {
    if (!ok) {
        throw std::runtime_error(what);
    }
}

class Probe final : public drex::compute::Backend {
  public:
    std::string Model() const override { return "test"; }
    drex::compute::Memory Allocate(std::size_t n) override { return cpu_->Allocate(n); }
    void Upload(void *dst, const float *src, std::size_t n) override { cpu_->Upload(dst, src, n); }
    void Download(float *dst, const void *src, std::size_t n) override { cpu_->Download(dst, src, n); }
    void Matmul(const drex::compute::Slice &slice) override {
        ++slices;
        if (static_cast<const float *>(slice.left)[0] < 0) {
            throw std::runtime_error("injected backend error");
        }
        if (slow) {
            std::this_thread::sleep_for(10ms);
        }
        cpu_->Matmul(slice);
    }
    std::atomic<int> slices{0};
    std::atomic<bool> slow{false};

  private:
    std::unique_ptr<Backend> cpu_{drex::compute::MakeBackend("cpu")};
};

struct Reservation {
    std::uint32_t core;
    std::uint32_t weight;
};

api::LaunchTaskCommand Launch(std::uint64_t generation, Reservation slot_request) {
    const auto [core, weight] = slot_request;
    api::LaunchTaskCommand command;
    command.mutable_process()->set_compute_session_digest(std::string(32, 'x'));
    auto &a = *command.mutable_allocation();
    a.set_node_id("test");
    a.set_task_id("task-" + std::to_string(generation));
    a.set_allocation_id("allocation-" + std::to_string(generation));
    a.mutable_lease()->set_generation(generation);
    a.mutable_lease()->set_remaining_duration_ms(60'000);
    a.add_cpu_core_ids(core);
    a.set_memory_bytes(drex::compute::kHostBytes);
    auto &slot = *a.add_compute_resources();
    slot.set_kind(api::COMPUTE_KIND_CPU);
    slot.set_resource_id("cpu-0");
    slot.set_profile(drex::compute::kProfile);
    slot.set_tier(api::COMPUTE_TIER_MEDIUM);
    slot.set_compute_units(1);
    slot.set_utilization_percent(weight);
    slot.set_memory_bytes(drex::compute::kSessionBytes);
    return command;
}

template <typename Request>
Request For(const api::LaunchTaskCommand &launch) {
    Request request;
    const auto &a = launch.allocation();
    request.set_task_id(a.task_id());
    request.set_allocation_id(a.allocation_id());
    request.set_lease_generation(a.lease().generation());
    return request;
}

auto MakeNode(const Probe &backend) {
    auto node = drex::compute::Inventory({"test", "127.0.0.1:1234", "cpu"}, backend);
    node.cpu_core_count = 2;
    node.cpu_core_ids = {0, 1};
    node.memory_bytes *= 2;
    auto &slot = node.compute_resources.front();
    slot.capacity.compute_units = 2;
    slot.capacity.memory_bytes *= 2;
    slot.labels[drex::compute::kSharingLabel] = drex::compute::kSharingMode;
    return node;
}

auto Report(const drex::agent::TaskStateReport &report) {
    Check(report.state == api::TASK_STATE_SUCCEEDED, "bad release state");
    return drex::agent::ControllerCallResult::Success();
}

void TestOwnership() {
    Probe backend;
    Service service(backend, MakeNode(backend), Report);
    const auto first = Launch(10, {0, 60});
    const auto second = Launch(11, {1, 40});
    Check(service.Launch(first).applied() && service.Launch(first).applied(), "launch replay");
    Check(!service.Launch(Launch(11, {1, 41})).applied(), "overcommit");
    Check(!service.Launch(Launch(11, {0, 40})).applied(), "duplicate host slot");
    Check(service.Launch(second).applied() && service.ActiveCount() == 2, "second session");
    auto update = For<api::UpdateTaskComputeShareCommand>(first);
    update.set_resource_id("cpu-0");
    update.set_utilization_percent(61);
    update.set_revision(3);
    Check(!service.UpdateComputeShare(update).applied(), "overcommitted update");
    update.set_utilization_percent(20);
    update.set_revision(4);
    Check(service.UpdateComputeShare(update).applied() && service.UpdateComputeShare(update).applied(),
          "idempotent update");
    update.set_utilization_percent(30);
    Check(!service.UpdateComputeShare(update).applied(), "conflicting revision");
    update.set_revision(3);
    Check(!service.UpdateComputeShare(update).applied(), "stale revision");
    auto cancel = For<api::CancelTaskCommand>(first);
    cancel.set_lease_generation(11);
    Check(!service.Cancel(cancel).applied(), "wrong generation");
    cancel.set_lease_generation(10);
    Check(service.Cancel(cancel).applied() && service.Cancel(cancel).applied(), "cancel replay");
    Check(!service.Launch(first).applied(), "released launch replay");
    Check(!service.UpdateComputeShare(update).applied(), "update after cancellation");
    Check(service.Launch(Launch(12, {0, 60})).applied(), "slot reuse");
    Check(service.Cancel(cancel).applied() && service.ActiveCount() == 2, "late cancel reached new session");
    service.ForgetRegistration();
    Check(service.ActiveCount() == 0 && service.Launch(Launch(1, {0, 100})).applied(), "registration reset");
}

void TestSparseIds() {
    Probe backend;
    auto node = MakeNode(backend);
    node.cpu_core_ids = {2, 17};
    Service service(backend, node, Report);
    Check(!service.Launch(Launch(1, {0, 50})).applied(), "slot index is not a CPU ID");
    const auto a = Launch(3, {17, 50});
    Check(service.Launch(a).applied() && service.Launch(Launch(1, {2, 50})).applied(), "independent sparse CPU slots");
    Check(service.Cancel(For<api::CancelTaskCommand>(a)).applied(), "sparse slot release");
    Check(!service.Launch(a).applied() && service.Launch(Launch(4, {17, 50})).applied(), "sparse generation fence");
}

data::ComputeResponse Call(Service &service, const data::ComputeRequest &request) {
    data::ComputeResponse response;
    service.Execute(request, response);
    return response;
}

void Submit(Service &service, const api::LaunchTaskCommand &launch, float value) {
    auto request = For<data::ComputeRequest>(launch);
    request.mutable_allocate()->set_elements(512);
    const auto a = Call(service, request).buffer();
    const auto c = Call(service, request).buffer();
    request.mutable_allocate()->set_elements(1);
    const auto b = Call(service, request).buffer();
    request.mutable_upload()->set_buffer(a);
    request.mutable_upload()->mutable_values()->Resize(512, value);
    Call(service, request);
    request.mutable_upload()->set_buffer(b);
    request.mutable_upload()->clear_values();
    request.mutable_upload()->add_values(2);
    Call(service, request);
    auto &op = *request.mutable_matmul();
    op.set_rows(512);
    op.set_columns(1);
    op.set_inner(1);
    op.set_left(a);
    op.set_right(b);
    op.set_output(c);
    Check(Call(service, request).event() == 1, "unexpected event");
}

std::string Wait(Service &service, const api::LaunchTaskCommand &launch) {
    auto request = For<data::ComputeRequest>(launch);
    request.mutable_wait()->set_event(1);
    try {
        Call(service, request);
        return {};
    } catch (const std::runtime_error &error) {
        return error.what();
    }
}

void TestRefresh() {
    Probe backend;
    Service service(backend, MakeNode(backend), Report);
    const auto launch = Launch(1, {0, 100});
    Check(service.Launch(launch).applied(), "refresh launch");
    auto refresh = For<data::ComputeRequest>(launch);
    refresh.mutable_refresh();
    const auto now = std::chrono::steady_clock::now();
    const auto rejected = [&](std::optional<std::chrono::steady_clock::time_point> grant) {
        data::ComputeResponse response;
        try {
            service.Execute(refresh, response, grant);
        } catch (const std::exception &) {
            return !response.refreshed();
        }
        return false;
    };
    Check(rejected(std::nullopt) && rejected(now) && rejected(now + 90s), "missing or invalid grant accepted");
    refresh.set_lease_generation(2);
    Check(rejected(now + 5s), "stale grant accepted");
    refresh.set_lease_generation(1);
    data::ComputeResponse response;
    service.Execute(refresh, response, now + 5s);
    Check(response.refreshed(), "valid grant rejected");
    Check(service.Cancel(For<api::CancelTaskCommand>(launch)).applied() && rejected(now + 5s),
          "canceled session was renewed");
}

void TestFailureIsolation() {
    Probe backend;
    Service service(backend, MakeNode(backend), Report);
    const auto a = Launch(1, {0, 30});
    const auto b = Launch(2, {1, 70});
    Check(service.Launch(a).applied() && service.Launch(b).applied(), "session admission");
    Submit(service, a, -1);
    Submit(service, b, 6);
    Check(Wait(service, a) == "injected backend error", "error did not reach owning waiter");
    auto request = For<data::ComputeRequest>(a);
    request.mutable_download()->set_buffer(2);
    bool rejected = false;
    try {
        Call(service, request);
    } catch (const std::invalid_argument &) {
        rejected = true;
    }
    Check(rejected, "failed output readable");
    Check(Wait(service, b).empty(), "other session was disrupted");
    request = For<data::ComputeRequest>(b);
    request.mutable_download()->set_buffer(2);
    const auto output = Call(service, request);
    Check(output.values_size() == 512 &&
              std::all_of(output.values().begin(), output.values().end(), [](float x) { return x == 12; }),
          "cross-session corruption");
    request.mutable_release();
    Call(service, request);
    Check(!service.Launch(b).applied() && service.ActiveCount() == 1, "released session resurrected");
}

void TestIterationFailure() {
    Probe backend;
    Service service(backend, MakeNode(backend), Report);
    const auto launch = Launch(1, {0, 100});
    Check(service.Launch(launch).applied(), "iteration launch");
    auto request = For<data::ComputeRequest>(launch);
    request.mutable_allocate()->set_elements(1);
    const auto input = Call(service, request).buffer();
    const auto weights = Call(service, request).buffer();
    const auto output = Call(service, request).buffer();
    const auto set_weight = [&](float weight) {
        request.mutable_upload()->set_buffer(weights);
        request.mutable_upload()->add_values(weight);
        Call(service, request);
    };
    set_weight(-1);
    auto iteration = For<data::ComputeRequest>(launch);
    auto *op = iteration.mutable_iterate();
    op->set_steps(3);
    op->mutable_initial()->add_values(1);
    auto *mm = op->mutable_initial()->mutable_product();
    mm->set_left(input);
    mm->set_right(weights);
    mm->set_output(output);
    mm->set_rows(1);
    mm->set_inner(1);
    mm->set_columns(1);
    bool failed = false;
    try {
        Call(service, iteration);
    } catch (const std::runtime_error &error) {
        failed = std::string_view(error.what()) == "injected backend error";
    }
    Check(failed && backend.slices == 2, "second step did not fail");
    for (const auto id : {input, output}) {
        request.mutable_download()->set_buffer(id);
        bool rejected = false;
        try {
            Call(service, request);
        } catch (const std::invalid_argument &) {
            rejected = true;
        }
        Check(rejected, "failed iteration exposed a partial result");
    }
    set_weight(2);
    const auto result = Call(service, iteration);
    Check(result.values_size() == 1 && result.values(0) == 8 && result.metrics().slices() == 3,
          "failed iteration poisoned next batch");
}

void TestInterruption(bool expire) {
    Probe backend;
    backend.slow = true;
    Service service(backend, MakeNode(backend), Report);
    auto launch = Launch(1, {0, 50});
    if (expire) {
        launch.mutable_allocation()->mutable_lease()->set_remaining_duration_ms(65);
    }
    Check(service.Launch(launch).applied(), "interruption launch");
    Submit(service, launch, 3);
    auto waiter = std::async(std::launch::async, [&]() { return Wait(service, launch); });
    const auto until = std::chrono::steady_clock::now() + 2s;
    while (backend.slices == 0 && std::chrono::steady_clock::now() < until) {
        std::this_thread::yield();
    }
    if (!expire) {
        Check(service.Cancel(For<api::CancelTaskCommand>(launch)).applied(), "cancel");
    }
    Check(waiter.get() == "inactive compute session", "waiter survived interruption");
    Check(backend.slices > 0 && backend.slices < 16, "interruption did not stop outstanding slices");
    Check(service.ActiveCount() == 0 && !service.Launch(launch).applied(), "expired session replay");
}
} // namespace

int main() {
    try {
        TestOwnership();
        TestSparseIds();
        TestRefresh();
        TestFailureIsolation();
        TestIterationFailure();
        TestInterruption(false);
        TestInterruption(true);
        std::cout << "compute_service_test: PASS\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
