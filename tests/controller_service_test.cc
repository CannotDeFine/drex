#include "controller/controller_service.h"

#include <brpc/channel.h>
#include <brpc/controller.h>
#include <brpc/server.h>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <string>

namespace {

namespace api = ::drex::control::v1;
using namespace std::chrono_literals;
using drex::controller::ControllerServiceClock;
using drex::controller::ControllerServiceImpl;
using drex::controller::ResourceController;
using drex::controller::TimePoint;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool ExpectRpcError(const brpc::Controller &rpc, api::ErrorCode error, const std::string &message) {
    return Expect(rpc.Failed() && rpc.ErrorCode() == static_cast<int>(error),
                  message + "; actual error=" + std::to_string(rpc.ErrorCode()) + " text=" + rpc.ErrorText());
}

ControllerServiceClock MakeClock(TimePoint *monotonic_now, std::int64_t *unix_now_ms) {
    ControllerServiceClock clock;
    clock.monotonic_now = [monotonic_now]() { return *monotonic_now; };
    clock.unix_now_ms = [unix_now_ms]() { return *unix_now_ms; };
    return clock;
}

api::RegisterNodeRequest MakeRegisterNodeRequest() {
    api::RegisterNodeRequest request;
    request.set_heartbeat_generation(1);
    request.set_agent_instance_id("agent-instance-a");
    auto *node = request.mutable_node();
    node->set_node_id("node-a");
    node->mutable_endpoint()->set_host("127.0.0.1");
    node->mutable_endpoint()->set_port(8063);
    node->set_cpu_core_count(8);
    node->set_memory_bytes(64 * 1024);

    auto *gpu = node->add_compute_resources();
    gpu->set_resource_id("gpu-0");
    gpu->set_kind(api::COMPUTE_KIND_GPU);
    gpu->set_vendor("NVIDIA");
    gpu->set_model("simulated-gpu");
    gpu->set_profile("gpu-medium");
    gpu->set_tier(api::COMPUTE_TIER_MEDIUM);
    (*gpu->mutable_labels())["backend"] = "simulated";
    gpu->mutable_capacity()->set_memory_bytes(16 * 1024);
    gpu->mutable_capacity()->set_compute_units(80);
    gpu->mutable_capacity()->set_utilization_percent(100);
    return request;
}

api::SubmitTaskRequest MakeSubmitTaskRequest(const std::string &task_id) {
    api::SubmitTaskRequest request;
    request.set_lease_duration_ms(30'000);
    auto *task = request.mutable_task();
    task->set_task_id(task_id);
    task->mutable_resources()->set_cpu_core_count(2);
    task->mutable_resources()->set_memory_bytes(1'024);
    auto *gpu = task->mutable_resources()->add_compute_resources();
    gpu->set_kind(api::COMPUTE_KIND_GPU);
    gpu->set_count(1);
    gpu->set_minimum_tier(api::COMPUTE_TIER_LOW);
    (*gpu->mutable_required_labels())["backend"] = "simulated";
    gpu->set_memory_bytes(4'096);
    gpu->set_compute_units(10);
    gpu->set_utilization_percent(50);
    return request;
}

bool RegisterNode(ControllerServiceImpl *service, api::RegisterNodeResponse *response = nullptr) {
    const api::RegisterNodeRequest request = MakeRegisterNodeRequest();
    api::RegisterNodeResponse local_response;
    brpc::Controller rpc;
    service->RegisterNode(&rpc, &request, response == nullptr ? &local_response : response, nullptr);
    return Expect(!rpc.Failed(), "valid node registration should succeed: " + rpc.ErrorText());
}

bool TestControllerServiceLifecycle() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(controller, MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = true;

    api::RegisterNodeResponse register_response;
    ok &= RegisterNode(&service, &register_response);
    ok &= Expect(register_response.node().node().endpoint().host() == "127.0.0.1" &&
                     register_response.node().node().endpoint().port() == 8063,
                 "registered node should preserve its agent endpoint");
    ok &= Expect(register_response.node().last_heartbeat_unix_ms() == unix_now_ms,
                 "node heartbeat time should be converted to Unix milliseconds");
    ok &= Expect(register_response.node().agent_instance_id() == "agent-instance-a",
                 "registered node should expose its owning Agent instance");

    api::RegisterNodeResponse registration_retry_response;
    ok &= RegisterNode(&service, &registration_retry_response);
    ok &= Expect(registration_retry_response.node().agent_instance_id() == "agent-instance-a",
                 "registration retry from the same Agent instance should be idempotent");

    api::HeartbeatRequest heartbeat_request;
    heartbeat_request.set_node_id("node-a");
    heartbeat_request.set_agent_instance_id("agent-instance-a");
    heartbeat_request.set_heartbeat_generation(2);
    api::HeartbeatResponse heartbeat_response;
    brpc::Controller heartbeat_rpc;
    service.Heartbeat(&heartbeat_rpc, &heartbeat_request, &heartbeat_response, nullptr);
    ok &= Expect(!heartbeat_rpc.Failed() && heartbeat_response.node().heartbeat_generation() == 2,
                 "owning Agent instance should advance its heartbeat generation");

    api::HeartbeatRequest fenced_heartbeat = heartbeat_request;
    fenced_heartbeat.set_agent_instance_id("agent-instance-old");
    fenced_heartbeat.set_heartbeat_generation(3);
    api::HeartbeatResponse fenced_response;
    brpc::Controller fenced_rpc;
    service.Heartbeat(&fenced_rpc, &fenced_heartbeat, &fenced_response, nullptr);
    ok &= ExpectRpcError(fenced_rpc, api::ERROR_CODE_FAILED_PRECONDITION,
                         "heartbeat from a different Agent instance should be fenced");

    const api::SubmitTaskRequest submit_request = MakeSubmitTaskRequest("task-a");
    api::SubmitTaskResponse submit_response;
    brpc::Controller submit_rpc;
    service.SubmitTask(&submit_rpc, &submit_request, &submit_response, nullptr);
    ok &= Expect(!submit_rpc.Failed(), "valid task submission should allocate: " + submit_rpc.ErrorText());
    ok &= Expect(submit_response.task().state() == api::TASK_STATE_ALLOCATED,
                 "submitted task should enter allocated state");
    ok &= Expect(submit_response.task().allocation().node_id() == "node-a" &&
                     submit_response.task().allocation().compute_resources_size() == 1 &&
                     submit_response.task().allocation().compute_resources(0).resource_id() == "gpu-0",
                 "allocation should expose the selected node and concrete GPU");
    ok &= Expect(submit_response.task().allocation().lease().generation() == 1 &&
                     submit_response.task().allocation().lease().expires_at_unix_ms() == unix_now_ms + 30'000,
                 "allocation should expose generation and converted lease deadline");

    api::SubmitTaskResponse retry_response;
    brpc::Controller retry_rpc;
    service.SubmitTask(&retry_rpc, &submit_request, &retry_response, nullptr);
    ok &= Expect(!retry_rpc.Failed(), "identical task submission retry should be idempotent: " + retry_rpc.ErrorText());
    ok &= Expect(retry_response.task().allocation().allocation_id() == submit_response.task().allocation().allocation_id(),
                 "submission retry should return the existing allocation");

    api::SubmitTaskRequest conflicting_request = submit_request;
    conflicting_request.mutable_task()->mutable_resources()->set_cpu_core_count(3);
    api::SubmitTaskResponse conflicting_response;
    brpc::Controller conflicting_rpc;
    service.SubmitTask(&conflicting_rpc, &conflicting_request, &conflicting_response, nullptr);
    ok &= ExpectRpcError(conflicting_rpc, api::ERROR_CODE_ALREADY_EXISTS,
                         "same task_id with a different specification should be rejected");

    monotonic_now += 5s;
    unix_now_ms += 5'000;
    api::RenewLeaseRequest renew_request;
    renew_request.set_task_id("task-a");
    renew_request.set_lease_generation(1);
    renew_request.set_lease_duration_ms(40'000);
    api::RenewLeaseResponse renew_response;
    brpc::Controller renew_rpc;
    service.RenewLease(&renew_rpc, &renew_request, &renew_response, nullptr);
    ok &= Expect(!renew_rpc.Failed(), "active lease renewal should succeed: " + renew_rpc.ErrorText());
    ok &= Expect(renew_response.lease().expires_at_unix_ms() == unix_now_ms + 40'000,
                 "renewed lease deadline should use the current service clock");

    api::ReportTaskStateRequest running_request;
    running_request.set_task_id("task-a");
    running_request.set_lease_generation(1);
    running_request.set_state(api::TASK_STATE_RUNNING);
    running_request.set_message("agent started task");
    api::ReportTaskStateResponse running_response;
    brpc::Controller running_rpc;
    service.ReportTaskState(&running_rpc, &running_request, &running_response, nullptr);
    ok &= Expect(!running_rpc.Failed() && running_response.task().state() == api::TASK_STATE_RUNNING,
                 "agent should report allocated task as running");

    api::ReportTaskStateRequest succeeded_request = running_request;
    succeeded_request.set_state(api::TASK_STATE_SUCCEEDED);
    succeeded_request.set_message("task completed");
    api::ReportTaskStateResponse succeeded_response;
    brpc::Controller succeeded_rpc;
    service.ReportTaskState(&succeeded_rpc, &succeeded_request, &succeeded_response, nullptr);
    ok &= Expect(!succeeded_rpc.Failed() && succeeded_response.task().state() == api::TASK_STATE_SUCCEEDED,
                 "agent should report a successful terminal state");
    ok &= Expect(!succeeded_response.task().has_allocation() && succeeded_response.task().status_message() == "task completed",
                 "terminal response should release allocation and preserve status message");
    return ok;
}

bool TestErrorsAndPendingSubmissionRetry() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(controller, MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = true;

    api::GetTaskRequest missing_request;
    missing_request.set_task_id("missing");
    api::GetTaskResponse missing_response;
    brpc::Controller missing_rpc;
    service.GetTask(&missing_rpc, &missing_request, &missing_response, nullptr);
    ok &= ExpectRpcError(missing_rpc, api::ERROR_CODE_NOT_FOUND, "missing task should return stable not-found code");

    api::RegisterNodeRequest invalid_node = MakeRegisterNodeRequest();
    invalid_node.mutable_node()->mutable_compute_resources(0)->set_kind(api::COMPUTE_KIND_UNSPECIFIED);
    api::RegisterNodeResponse invalid_node_response;
    brpc::Controller invalid_node_rpc;
    service.RegisterNode(&invalid_node_rpc, &invalid_node, &invalid_node_response, nullptr);
    ok &= ExpectRpcError(invalid_node_rpc, api::ERROR_CODE_INVALID_ARGUMENT,
                         "invalid protobuf enum should return stable invalid-argument code");

    const api::SubmitTaskRequest submit_request = MakeSubmitTaskRequest("pending-task");
    api::SubmitTaskResponse unavailable_response;
    brpc::Controller unavailable_rpc;
    service.SubmitTask(&unavailable_rpc, &submit_request, &unavailable_response, nullptr);
    ok &= ExpectRpcError(unavailable_rpc, api::ERROR_CODE_RESOURCE_EXHAUSTED,
                         "task without an eligible node should remain pending");

    ok &= RegisterNode(&service);
    api::SubmitTaskResponse retry_response;
    brpc::Controller retry_rpc;
    service.SubmitTask(&retry_rpc, &submit_request, &retry_response, nullptr);
    ok &= Expect(!retry_rpc.Failed() && retry_response.task().state() == api::TASK_STATE_ALLOCATED,
                 "retrying the same pending task should allocate after capacity appears");
    return ok;
}

bool TestBrpcRoundTrip() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(controller, MakeClock(&monotonic_now, &unix_now_ms));

    brpc::Server server;
    if (!Expect(server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) == 0,
                "loopback server should register ControllerService")) {
        return false;
    }
    brpc::ServerOptions server_options;
    if (!Expect(server.Start("127.0.0.1", brpc::PortRange(20'000, 30'000), &server_options) == 0,
                "loopback bRPC server should start on an available test port")) {
        return false;
    }

    bool ok = true;
    brpc::ChannelOptions channel_options;
    channel_options.protocol = "baidu_std";
    channel_options.timeout_ms = 5'000;
    channel_options.max_retry = 0;
    brpc::Channel channel;
    const std::string target = "127.0.0.1:" + std::to_string(server.listen_address().port);
    ok &= Expect(channel.Init(target.c_str(), "", &channel_options) == 0,
                 "loopback client should initialize a bRPC channel");
    if (ok) {
        api::ControllerService_Stub stub(&channel);
        const api::RegisterNodeRequest register_request = MakeRegisterNodeRequest();
        api::RegisterNodeResponse register_response;
        brpc::Controller register_rpc;
        stub.RegisterNode(&register_rpc, &register_request, &register_response, nullptr);
        ok &= Expect(!register_rpc.Failed() && register_response.node().node().node_id() == "node-a",
                     "node registration should cross the real bRPC transport: " + register_rpc.ErrorText());

        const api::SubmitTaskRequest submit_request = MakeSubmitTaskRequest("network-task");
        api::SubmitTaskResponse submit_response;
        brpc::Controller submit_rpc;
        stub.SubmitTask(&submit_rpc, &submit_request, &submit_response, nullptr);
        ok &= Expect(!submit_rpc.Failed() && submit_response.task().state() == api::TASK_STATE_ALLOCATED,
                     "task submission should cross the real bRPC transport: " + submit_rpc.ErrorText());

        api::GetTaskRequest missing_request;
        missing_request.set_task_id("missing-network-task");
        api::GetTaskResponse missing_response;
        brpc::Controller missing_rpc;
        stub.GetTask(&missing_rpc, &missing_request, &missing_response, nullptr);
        ok &= ExpectRpcError(missing_rpc, api::ERROR_CODE_NOT_FOUND,
                             "stable DReX errors should cross the real bRPC transport");
    }

    server.Stop(0);
    server.Join();
    return ok;
}

} // namespace

int main() {
    const bool ok = TestControllerServiceLifecycle() && TestErrorsAndPendingSubmissionRetry() && TestBrpcRoundTrip();
    if (ok) {
        std::cout << "controller_service_test: PASS\n";
        return 0;
    }
    return 1;
}
