#include "controller/controller_service.h"

#include "common/control_limits.h"
#include "compute/capability.h"
#include "controller/compute_relay.h"
#include "controller/placement_policy.h"

#include <brpc/channel.h>
#include <brpc/controller.h>
#include <brpc/server.h>

#include <chrono>
#include <cstdint>
#include <future>
#include <exception>
#include <iostream>
#include <string>
#include <thread>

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

struct TestNodeIdentity {
    std::string node_id{"node-a"};
    std::string agent_instance_id{"agent-instance-a"};
    std::uint32_t port{8063};
    std::string gpu_id{"gpu-0"};
};

api::RegisterNodeRequest MakeRegisterNodeRequest(TestNodeIdentity identity = {}) {
    api::RegisterNodeRequest request;
    request.set_heartbeat_generation(1);
    request.set_agent_instance_id(identity.agent_instance_id);
    auto *node = request.mutable_node();
    node->set_node_id(identity.node_id);
    node->mutable_endpoint()->set_host("127.0.0.1");
    node->mutable_endpoint()->set_port(identity.port);
    node->set_cpu_core_count(8);
    for (std::uint32_t cpu = 0; cpu < 8; ++cpu) {
        node->add_cpu_core_ids(cpu);
    }
    node->set_memory_bytes(64ULL * 1024ULL);
    node->set_accepts_tasks(true);

    auto *gpu = node->add_compute_resources();
    gpu->set_resource_id(identity.gpu_id);
    gpu->set_kind(api::COMPUTE_KIND_GPU);
    gpu->set_vendor("NVIDIA");
    gpu->set_model("simulated-gpu");
    gpu->set_profile("gpu-medium");
    gpu->set_tier(api::COMPUTE_TIER_MEDIUM);
    (*gpu->mutable_labels())["backend"] = "simulated";
    gpu->mutable_capacity()->set_memory_bytes(16ULL * 1024ULL);
    gpu->mutable_capacity()->set_compute_units(80);
    gpu->mutable_capacity()->set_utilization_percent(100);
    return request;
}

api::SubmitTaskRequest MakeSubmitTaskRequest(const std::string &task_id) {
    api::SubmitTaskRequest request;
    request.set_lease_duration_ms(30'000);
    auto *task = request.mutable_task();
    task->set_task_id(task_id);
    task->mutable_process()->add_argv("/bin/true");
    task->mutable_process()->add_argv("--drex-test");
    (*task->mutable_process()->mutable_environment())["DREX_TEST"] = "enabled";
    task->mutable_process()->set_working_directory("/tmp");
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

bool TestListPagination() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(
        controller, MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = true;

    for (const TestNodeIdentity &identity : {
             TestNodeIdentity{"node-a", "agent-a", 8063, "gpu-a"},
             TestNodeIdentity{"node-b", "agent-b", 8064, "gpu-b"}}) {
        const api::RegisterNodeRequest request =
            MakeRegisterNodeRequest(identity);
        api::RegisterNodeResponse response;
        brpc::Controller rpc;
        service.RegisterNode(&rpc, &request, &response, nullptr);
        ok &= Expect(!rpc.Failed(),
                     "pagination fixture node should register: " +
                         rpc.ErrorText());
    }
    for (const char *task_id : {"task-a", "task-b"}) {
        const api::SubmitTaskRequest request =
            MakeSubmitTaskRequest(task_id);
        api::SubmitTaskResponse response;
        brpc::Controller rpc;
        service.SubmitTask(&rpc, &request, &response, nullptr);
        ok &= Expect(!rpc.Failed(),
                     "pagination fixture task should submit: " +
                         rpc.ErrorText());
    }

    api::ListNodesRequest first_nodes_request;
    first_nodes_request.set_page_size(1);
    api::ListNodesResponse first_nodes_response;
    brpc::Controller first_nodes_rpc;
    service.ListNodes(&first_nodes_rpc, &first_nodes_request,
                      &first_nodes_response, nullptr);
    ok &= Expect(!first_nodes_rpc.Failed() &&
                     first_nodes_response.nodes_size() == 1 &&
                     first_nodes_response.nodes(0).node().node_id() ==
                         "node-a" &&
                     first_nodes_response.next_page_token() == "node-a",
                 "first node page should expose a continuation token");

    api::ListNodesRequest second_nodes_request;
    second_nodes_request.set_page_size(1);
    second_nodes_request.set_page_token(
        first_nodes_response.next_page_token());
    api::ListNodesResponse second_nodes_response;
    brpc::Controller second_nodes_rpc;
    service.ListNodes(&second_nodes_rpc, &second_nodes_request,
                      &second_nodes_response, nullptr);
    ok &= Expect(!second_nodes_rpc.Failed() &&
                     second_nodes_response.nodes_size() == 1 &&
                     second_nodes_response.nodes(0).node().node_id() ==
                         "node-b" &&
                     second_nodes_response.next_page_token().empty(),
                 "last node page should terminate pagination");

    api::ListTasksRequest first_tasks_request;
    first_tasks_request.set_page_size(1);
    api::ListTasksResponse first_tasks_response;
    brpc::Controller first_tasks_rpc;
    service.ListTasks(&first_tasks_rpc, &first_tasks_request,
                      &first_tasks_response, nullptr);
    ok &= Expect(!first_tasks_rpc.Failed() &&
                     first_tasks_response.tasks_size() == 1 &&
                     first_tasks_response.tasks(0).spec().task_id() ==
                         "task-a" &&
                     first_tasks_response.next_page_token() == "task-a",
                 "first task page should expose a continuation token");

    api::ListTasksRequest second_tasks_request;
    second_tasks_request.set_page_size(1);
    second_tasks_request.set_page_token(
        first_tasks_response.next_page_token());
    api::ListTasksResponse second_tasks_response;
    brpc::Controller second_tasks_rpc;
    service.ListTasks(&second_tasks_rpc, &second_tasks_request,
                      &second_tasks_response, nullptr);
    return ok &&
           Expect(!second_tasks_rpc.Failed() &&
                      second_tasks_response.tasks_size() == 1 &&
                      second_tasks_response.tasks(0).spec().task_id() ==
                          "task-b" &&
                      second_tasks_response.next_page_token().empty(),
                  "last task page should terminate pagination");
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
    ok &= Expect(register_response.node().node().cpu_core_ids_size() == 8 &&
                     register_response.node().node().cpu_core_ids(7) == 7,
                 "registered node should preserve explicit CPU core IDs");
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
    ok &= Expect(submit_response.task().placement().node_id() == "node-a" &&
                     submit_response.task().placement().cpu_core_ids_size() == 2 &&
                     submit_response.task().placement().memory_bytes() ==
                         submit_request.task().resources().memory_bytes() &&
                     submit_response.task().placement().compute_resources_size() == 1,
                 "task placement should expose assigned resources without lease authority");
    const auto generation = submit_response.task().allocation().lease().generation();
    ok &= Expect(generation != 0 &&
                     submit_response.task().allocation().lease().expires_at_unix_ms() == unix_now_ms + 30'000 &&
                     submit_response.task().allocation().lease().remaining_duration_ms() == 30'000,
                 "allocation should expose generation and both lease deadline forms");

    api::HeartbeatRequest draining_heartbeat = heartbeat_request;
    draining_heartbeat.set_heartbeat_generation(3);
    draining_heartbeat.mutable_runtime_status()->set_accepts_tasks(false);
    draining_heartbeat.mutable_runtime_status()->set_health_error(
        "task isolation cleanup is blocked");
    api::HeartbeatResponse draining_response;
    brpc::Controller draining_rpc;
    service.Heartbeat(&draining_rpc, &draining_heartbeat,
                      &draining_response, nullptr);
    ok &= Expect(!draining_rpc.Failed() &&
                     !draining_response.node().node().accepts_tasks() &&
                     draining_response.node().workload_health_error() ==
                         "task isolation cleanup is blocked",
                 "heartbeat should drain new work while retaining an active allocation");

    api::ListNodesRequest list_nodes_request;
    api::ListNodesResponse list_nodes_response;
    brpc::Controller list_nodes_rpc;
    service.ListNodes(&list_nodes_rpc, &list_nodes_request,
                      &list_nodes_response, nullptr);
    ok &= Expect(!list_nodes_rpc.Failed() &&
                     list_nodes_response.nodes_size() == 1 &&
                     list_nodes_response.nodes(0).node().node_id() == "node-a" &&
                     !list_nodes_response.nodes(0).node().accepts_tasks() &&
                     list_nodes_response.nodes(0).workload_health_error() ==
                         "task isolation cleanup is blocked",
                 "node listing should expose health and admission diagnostics");

    api::ListTasksRequest list_tasks_request;
    api::ListTasksResponse list_tasks_response;
    brpc::Controller list_tasks_rpc;
    service.ListTasks(&list_tasks_rpc, &list_tasks_request,
                      &list_tasks_response, nullptr);
    ok &= Expect(!list_tasks_rpc.Failed() &&
                     list_tasks_response.tasks_size() == 1 &&
                     list_tasks_response.tasks(0).spec().task_id() == "task-a" &&
                     list_tasks_response.tasks(0).state() ==
                         api::TASK_STATE_ALLOCATED,
                 "task listing should expose current lifecycle state");

    api::ListTasksRequest oversized_page_request;
    oversized_page_request.set_page_size(65);
    api::ListTasksResponse oversized_page_response;
    brpc::Controller oversized_page_rpc;
    service.ListTasks(&oversized_page_rpc, &oversized_page_request,
                      &oversized_page_response, nullptr);
    ok &= ExpectRpcError(oversized_page_rpc,
                         api::ERROR_CODE_INVALID_ARGUMENT,
                         "oversized list pages should be rejected");

    api::GetTaskRequest oversized_lookup_request;
    oversized_lookup_request.set_task_id(std::string(256, 't'));
    api::GetTaskResponse oversized_lookup_response;
    brpc::Controller oversized_lookup_rpc;
    service.GetTask(&oversized_lookup_rpc, &oversized_lookup_request,
                    &oversized_lookup_response, nullptr);
    ok &= ExpectRpcError(oversized_lookup_rpc,
                         api::ERROR_CODE_INVALID_ARGUMENT,
                         "oversized lookup task IDs should be rejected");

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
    renew_request.set_lease_generation(generation);
    renew_request.set_lease_duration_ms(40'000);
    api::RenewLeaseResponse renew_response;
    brpc::Controller renew_rpc;
    service.RenewLease(&renew_rpc, &renew_request, &renew_response, nullptr);
    ok &= Expect(!renew_rpc.Failed(), "active lease renewal should succeed: " + renew_rpc.ErrorText());
    ok &= Expect(renew_response.lease().expires_at_unix_ms() == unix_now_ms + 40'000 &&
                     renew_response.lease().remaining_duration_ms() == 40'000,
                 "renewed lease should expose absolute and monotonic-relative deadlines");

    api::ReportTaskStateRequest running_request;
    running_request.set_task_id("task-a");
    running_request.set_lease_generation(generation);
    running_request.set_state(api::TASK_STATE_RUNNING);
    running_request.set_message("agent started task");
    api::ReportTaskStateRequest oversized_running_request = running_request;
    oversized_running_request.set_message(std::string(16'385, 'd'));
    api::ReportTaskStateResponse oversized_running_response;
    brpc::Controller oversized_running_rpc;
    service.ReportTaskState(&oversized_running_rpc,
                            &oversized_running_request,
                            &oversized_running_response, nullptr);
    const auto still_allocated = controller.GetTask("task-a");
    ok &= ExpectRpcError(
        oversized_running_rpc, api::ERROR_CODE_INVALID_ARGUMENT,
        "oversized task diagnostics should fail at the bRPC boundary");
    ok &= Expect(still_allocated.has_value() &&
                     still_allocated->state ==
                         drex::controller::TaskState::kAllocated &&
                     still_allocated->status_message.empty(),
                 "an oversized bRPC diagnostic must not mutate task state");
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
    ok &= Expect(!succeeded_rpc.Failed() && succeeded_response.task().state() == api::TASK_STATE_SUCCEEDED &&
                     succeeded_response.disposition() ==
                         api::TASK_STATE_REPORT_DISPOSITION_APPLIED,
                 "agent should report a successful terminal state");
    ok &= Expect(!succeeded_response.task().has_allocation() &&
                     succeeded_response.task().has_placement() &&
                     succeeded_response.task().placement().node_id() == "node-a" &&
                     succeeded_response.task().placement().cpu_core_ids_size() == 2 &&
                     succeeded_response.task().status_message() == "task completed",
                 "terminal response should release capacity and preserve placement and status");

    api::ReportTaskStateResponse duplicate_response;
    brpc::Controller duplicate_rpc;
    service.ReportTaskState(&duplicate_rpc, &succeeded_request,
                            &duplicate_response, nullptr);
    ok &= Expect(!duplicate_rpc.Failed() &&
                     duplicate_response.disposition() ==
                         api::TASK_STATE_REPORT_DISPOSITION_DUPLICATE,
                 "same terminal report should be acknowledged as a duplicate");

    api::ReportTaskStateRequest stale_request = succeeded_request;
    stale_request.set_state(api::TASK_STATE_FAILED);
    api::ReportTaskStateResponse stale_response;
    brpc::Controller stale_rpc;
    service.ReportTaskState(&stale_rpc, &stale_request, &stale_response,
                            nullptr);
    ok &= Expect(!stale_rpc.Failed() &&
                     stale_response.disposition() ==
                         api::TASK_STATE_REPORT_DISPOSITION_SUPERSEDED &&
                     stale_response.task().state() == api::TASK_STATE_SUCCEEDED,
                 "a stale terminal race should acknowledge the canonical state");
    return ok;
}

bool TestRpcEnvelopeAndResponseBounds() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(
        controller, MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = true;

    api::RegisterNodeRequest oversized_node = MakeRegisterNodeRequest();
    while (static_cast<std::size_t>(
               oversized_node.node().compute_resources_size()) <=
           drex::control_limits::kMaximumComputeResourcesPerNode) {
        oversized_node.mutable_node()->add_compute_resources();
    }
    api::RegisterNodeResponse oversized_node_response;
    brpc::Controller oversized_node_rpc;
    service.RegisterNode(&oversized_node_rpc, &oversized_node,
                         &oversized_node_response, nullptr);
    ok &= ExpectRpcError(
        oversized_node_rpc, api::ERROR_CODE_INVALID_ARGUMENT,
        "oversized node envelopes should be rejected before conversion");

    api::SubmitTaskRequest oversized_task =
        MakeSubmitTaskRequest("oversized-task-envelope");
    while (static_cast<std::size_t>(
               oversized_task.task().process().argv_size()) <=
           drex::control_limits::kMaximumArguments) {
        oversized_task.mutable_task()->mutable_process()->add_argv("arg");
    }
    api::SubmitTaskResponse oversized_task_response;
    brpc::Controller oversized_task_rpc;
    service.SubmitTask(&oversized_task_rpc, &oversized_task,
                       &oversized_task_response, nullptr);
    ok &= ExpectRpcError(
        oversized_task_rpc, api::ERROR_CODE_INVALID_ARGUMENT,
        "oversized task envelopes should be rejected before conversion");

    constexpr int kNodeCount = 9;
    const std::string label_value(925, 'v');
    for (int node_index = 0; node_index < kNodeCount; ++node_index) {
        api::RegisterNodeRequest request = MakeRegisterNodeRequest(
            {"large-node-" + std::to_string(node_index),
             "large-agent-" + std::to_string(node_index),
             static_cast<std::uint32_t>(8'100 + node_index),
             "unused"});
        request.mutable_node()->clear_compute_resources();
        for (int resource_index = 0; resource_index < 16;
             ++resource_index) {
            auto *resource =
                request.mutable_node()->add_compute_resources();
            resource->set_resource_id(
                "gpu-" + std::to_string(resource_index));
            resource->set_kind(api::COMPUTE_KIND_GPU);
            resource->set_vendor("NVIDIA");
            resource->set_model("pagination-fixture");
            resource->set_profile("gpu-medium");
            resource->set_tier(api::COMPUTE_TIER_MEDIUM);
            for (int label_index = 0; label_index < 64; ++label_index) {
                (*resource->mutable_labels())
                    ["label-" + std::to_string(label_index)] = label_value;
            }
            resource->mutable_capacity()->set_memory_bytes(16ULL * 1024ULL);
            resource->mutable_capacity()->set_compute_units(80);
            resource->mutable_capacity()->set_utilization_percent(100);
        }
        api::RegisterNodeResponse response;
        brpc::Controller rpc;
        service.RegisterNode(&rpc, &request, &response, nullptr);
        ok &= Expect(!rpc.Failed(),
                     "large pagination fixture should register: " +
                         rpc.ErrorText());
    }

    api::ListNodesRequest first_request;
    first_request.set_page_size(64);
    api::ListNodesResponse first_response;
    brpc::Controller first_rpc;
    service.ListNodes(&first_rpc, &first_request, &first_response, nullptr);
    ok &= Expect(
        !first_rpc.Failed() && first_response.nodes_size() > 0 &&
            first_response.nodes_size() < kNodeCount &&
            !first_response.next_page_token().empty() &&
            first_response.ByteSizeLong() <=
                drex::control_limits::kMaximumListResponseBytes,
        "node pages should stop at the serialized response budget");

    api::ListNodesRequest second_request;
    second_request.set_page_size(64);
    second_request.set_page_token(first_response.next_page_token());
    api::ListNodesResponse second_response;
    brpc::Controller second_rpc;
    service.ListNodes(&second_rpc, &second_request, &second_response, nullptr);
    ok &= Expect(
        !second_rpc.Failed() &&
            first_response.nodes_size() + second_response.nodes_size() ==
                kNodeCount &&
            second_response.next_page_token().empty(),
        "byte-bounded node pages should resume without gaps or duplicates");
    return ok;
}

bool TestErrorsAndPendingAutomaticScheduling() {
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

    api::RegisterNodeRequest status_only_node = MakeRegisterNodeRequest();
    status_only_node.mutable_node()->set_accepts_tasks(false);
    api::RegisterNodeResponse status_only_response;
    brpc::Controller status_only_rpc;
    service.RegisterNode(&status_only_rpc, &status_only_node,
                         &status_only_response, nullptr);
    ok &= Expect(!status_only_rpc.Failed() &&
                     !status_only_response.node().node().accepts_tasks(),
                 "status-only Agent should remain visible but unschedulable");

    const api::SubmitTaskRequest submit_request = MakeSubmitTaskRequest("pending-task");
    api::SubmitTaskResponse unavailable_response;
    brpc::Controller unavailable_rpc;
    service.SubmitTask(&unavailable_rpc, &submit_request, &unavailable_response, nullptr);
    ok &= Expect(!unavailable_rpc.Failed() &&
                     unavailable_response.task().state() ==
                         api::TASK_STATE_PENDING,
                 "resource exhaustion should retain a visible pending task");

    ok &= RegisterNode(&service);
    const auto automatically_allocated = controller.GetTask("pending-task");
    ok &= Expect(automatically_allocated.has_value() &&
                     automatically_allocated->state ==
                         drex::controller::TaskState::kAllocated,
                 "node registration should automatically schedule pending work");
    api::SubmitTaskResponse retry_response;
    brpc::Controller retry_rpc;
    service.SubmitTask(&retry_rpc, &submit_request, &retry_response, nullptr);
    ok &= Expect(!retry_rpc.Failed() && retry_response.task().state() == api::TASK_STATE_ALLOCATED,
                 "an idempotent retry should return the automatic allocation");

    api::SubmitTaskRequest changed_process = submit_request;
    changed_process.mutable_task()->mutable_process()->set_argv(0, "/bin/false");
    api::SubmitTaskResponse changed_process_response;
    brpc::Controller changed_process_rpc;
    service.SubmitTask(&changed_process_rpc, &changed_process,
                       &changed_process_response, nullptr);
    ok &= ExpectRpcError(changed_process_rpc, api::ERROR_CODE_ALREADY_EXISTS,
                         "a task ID must not be reused with a different process");
    return ok;
}

bool TestNodeCommandPullLifecycle() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(controller, MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = true;

    const api::RegisterNodeRequest register_a = MakeRegisterNodeRequest();
    api::RegisterNodeResponse register_a_response;
    brpc::Controller register_a_rpc;
    service.RegisterNode(&register_a_rpc, &register_a, &register_a_response, nullptr);
    ok &= Expect(!register_a_rpc.Failed(), "first command-pull node should register");

    const api::RegisterNodeRequest register_b =
        MakeRegisterNodeRequest({"node-b", "agent-instance-b", 8064, "gpu-1"});
    api::RegisterNodeResponse register_b_response;
    brpc::Controller register_b_rpc;
    service.RegisterNode(&register_b_rpc, &register_b, &register_b_response, nullptr);
    ok &= Expect(!register_b_rpc.Failed(), "second command-pull node should register");

    const api::SubmitTaskRequest submit_a = MakeSubmitTaskRequest("pull-task-a");
    api::SubmitTaskResponse submit_a_response;
    brpc::Controller submit_a_rpc;
    service.SubmitTask(&submit_a_rpc, &submit_a, &submit_a_response, nullptr);
    ok &= Expect(!submit_a_rpc.Failed() &&
                     submit_a_response.task().allocation().node_id() == "node-a",
                 "first pulled task should allocate on the first node");

    api::SubmitTaskRequest submit_b = MakeSubmitTaskRequest("pull-task-b");
    submit_b.mutable_task()
        ->mutable_resources()
        ->mutable_compute_resources(0)
        ->set_utilization_percent(60);
    api::SubmitTaskResponse submit_b_response;
    brpc::Controller submit_b_rpc;
    service.SubmitTask(&submit_b_rpc, &submit_b, &submit_b_response, nullptr);
    ok &= Expect(!submit_b_rpc.Failed() &&
                     submit_b_response.task().allocation().node_id() == "node-b",
                 "second task should allocate on the other node when node-a lacks capacity");

    monotonic_now += 5s;
    unix_now_ms += 5'000;
    api::RenewLeaseRequest renew_b;
    renew_b.set_task_id("pull-task-b");
    renew_b.set_lease_generation(submit_b_response.task().allocation().lease().generation());
    renew_b.set_lease_duration_ms(40'000);
    api::RenewLeaseResponse renew_b_response;
    brpc::Controller renew_b_rpc;
    service.RenewLease(&renew_b_rpc, &renew_b, &renew_b_response, nullptr);
    ok &= Expect(!renew_b_rpc.Failed(), "queued task lease should renew before delivery");

    auto poll = [&service](const TestNodeIdentity &identity,
                           std::uint32_t wait_timeout_ms,
                           api::PollNodeCommandsResponse *response,
                           brpc::Controller *rpc) {
        api::PollNodeCommandsRequest request;
        request.set_node_id(identity.node_id);
        request.set_agent_instance_id(identity.agent_instance_id);
        request.set_max_commands(4);
        request.set_wait_timeout_ms(wait_timeout_ms);
        service.PollNodeCommands(rpc, &request, response, nullptr);
    };

    api::PollNodeCommandsResponse node_a_commands;
    brpc::Controller node_a_poll_rpc;
    poll({}, 0, &node_a_commands, &node_a_poll_rpc);
    ok &= Expect(!node_a_poll_rpc.Failed() && node_a_commands.commands_size() == 1 &&
                     node_a_commands.commands(0).launch_task().allocation().task_id() ==
                         "pull-task-a" &&
                     node_a_commands.commands(0).launch_task().process().argv(0) ==
                         "/bin/true" &&
                     node_a_commands.commands(0)
                             .launch_task()
                             .process()
                             .environment()
                             .at("DREX_TEST") == "enabled" &&
                     node_a_commands.commands(0)
                             .launch_task()
                             .process()
                             .working_directory() == "/tmp",
                 "node-a should receive only its launch command");

    api::PollNodeCommandsResponse node_b_commands;
    brpc::Controller node_b_poll_rpc;
    poll({"node-b", "agent-instance-b", 8064, "gpu-1"}, 0, &node_b_commands,
         &node_b_poll_rpc);
    ok &= Expect(!node_b_poll_rpc.Failed() && node_b_commands.commands_size() == 1 &&
                     node_b_commands.commands(0).launch_task().allocation().task_id() ==
                         "pull-task-b",
                 "node-b should receive only its launch command");
    ok &= Expect(node_b_commands.commands(0)
                         .launch_task()
                         .allocation()
                         .lease()
                         .expires_at_unix_ms() == unix_now_ms + 40'000,
                 "redelivered launch should contain the latest renewed lease deadline");

    api::PollNodeCommandsResponse redelivery;
    brpc::Controller redelivery_rpc;
    poll({}, 0, &redelivery, &redelivery_rpc);
    ok &= Expect(!redelivery_rpc.Failed() && redelivery.commands_size() == 1 &&
                     redelivery.commands(0).command_id() ==
                         node_a_commands.commands(0).command_id() &&
                     redelivery.commands(0).sequence() == node_a_commands.commands(0).sequence(),
                 "unacknowledged launch should be redelivered with the same identity");

    api::PollNodeCommandsResponse fenced_commands;
    brpc::Controller fenced_poll_rpc;
    poll({"node-a", "agent-instance-old", 8063, "gpu-0"}, 0, &fenced_commands,
         &fenced_poll_rpc);
    ok &= ExpectRpcError(fenced_poll_rpc, api::ERROR_CODE_FAILED_PRECONDITION,
                         "an old Agent instance must not pull node commands");

    api::AckNodeCommandRequest launch_ack;
    launch_ack.set_node_id("node-a");
    launch_ack.set_agent_instance_id("agent-instance-a");
    launch_ack.set_command_id(node_a_commands.commands(0).command_id());
    launch_ack.set_sequence(node_a_commands.commands(0).sequence());
    launch_ack.set_result(api::NODE_COMMAND_RESULT_APPLIED);
    launch_ack.set_message("fake executor started task");
    api::AckNodeCommandResponse launch_ack_response;
    brpc::Controller launch_ack_rpc;
    service.AckNodeCommand(&launch_ack_rpc, &launch_ack, &launch_ack_response, nullptr);
    ok &= Expect(!launch_ack_rpc.Failed() && !launch_ack_response.duplicate(),
                 "first launch acknowledgement should be applied");
    const auto running_task = controller.GetTask("pull-task-a");
    ok &= Expect(running_task.has_value() &&
                     running_task->state == drex::controller::TaskState::kRunning,
                 "applied launch acknowledgement should move the task to running");

    api::AckNodeCommandResponse duplicate_ack_response;
    brpc::Controller duplicate_ack_rpc;
    service.AckNodeCommand(&duplicate_ack_rpc, &launch_ack, &duplicate_ack_response,
                           nullptr);
    ok &= Expect(!duplicate_ack_rpc.Failed() && duplicate_ack_response.duplicate(),
                 "repeated launch acknowledgement should be idempotent");

    api::PollNodeCommandsResponse cancellation_commands;
    brpc::Controller cancellation_poll_rpc;
    std::promise<void> poll_started;
    auto poll_started_future = poll_started.get_future();
    std::thread waiting_poll([&]() {
        poll_started.set_value();
        poll({}, 2'000, &cancellation_commands, &cancellation_poll_rpc);
    });
    poll_started_future.wait();

    api::CancelTaskRequest cancel_request;
    cancel_request.set_task_id("pull-task-a");
    api::CancelTaskResponse cancel_response;
    brpc::Controller cancel_rpc;
    service.CancelTask(&cancel_rpc, &cancel_request, &cancel_response, nullptr);
    waiting_poll.join();
    ok &= Expect(!cancel_rpc.Failed() &&
                     cancel_response.task().state() == api::TASK_STATE_CANCELING &&
                     cancel_response.task().has_allocation(),
                 "client cancellation should retain allocation while the Agent stops work");
    ok &= Expect(!cancellation_poll_rpc.Failed() &&
                     cancellation_commands.commands_size() == 1 &&
                     cancellation_commands.commands(0).has_cancel_task() &&
                     cancellation_commands.commands(0).sequence() >
                         node_a_commands.commands(0).sequence(),
                 "cancellation should wake the node's long poll with a later command");

    api::AckNodeCommandRequest cancel_ack;
    cancel_ack.set_node_id("node-a");
    cancel_ack.set_agent_instance_id("agent-instance-a");
    cancel_ack.set_command_id(cancellation_commands.commands(0).command_id());
    cancel_ack.set_sequence(cancellation_commands.commands(0).sequence());
    cancel_ack.set_result(api::NODE_COMMAND_RESULT_REJECTED);
    cancel_ack.set_message("fake executor could not stop task yet");
    api::AckNodeCommandResponse rejected_cancel_response;
    brpc::Controller rejected_cancel_rpc;
    service.AckNodeCommand(&rejected_cancel_rpc, &cancel_ack,
                           &rejected_cancel_response, nullptr);
    ok &= ExpectRpcError(rejected_cancel_rpc, api::ERROR_CODE_FAILED_PRECONDITION,
                         "rejected cancellation should remain pending");

    api::RenewLeaseRequest renew_a;
    renew_a.set_task_id("pull-task-a");
    renew_a.set_lease_generation(submit_a_response.task().allocation().lease().generation());
    renew_a.set_lease_duration_ms(40'000);
    api::RenewLeaseResponse renew_a_response;
    brpc::Controller renew_a_rpc;
    service.RenewLease(&renew_a_rpc, &renew_a, &renew_a_response, nullptr);
    ok &= ExpectRpcError(renew_a_rpc, api::ERROR_CODE_FAILED_PRECONDITION,
                         "an Agent awaiting cancellation retry cannot renew the lease");
    ok &= Expect(!renew_a_response.has_lease(), "rejected renewal must not grant a lease");

    api::PollNodeCommandsResponse cancellation_retry;
    brpc::Controller cancellation_retry_rpc;
    poll({}, 0, &cancellation_retry, &cancellation_retry_rpc);
    ok &= Expect(!cancellation_retry_rpc.Failed() &&
                     cancellation_retry.commands_size() == 1 &&
                     cancellation_retry.commands(0).command_id() ==
                         cancellation_commands.commands(0).command_id(),
                 "rejected cancellation should be redelivered unchanged");

    api::SubmitTaskRequest held_submit =
        MakeSubmitTaskRequest("pull-task-rejected");
    held_submit.mutable_task()
        ->mutable_resources()
        ->mutable_compute_resources(0)
        ->set_utilization_percent(60);
    api::SubmitTaskResponse held_submit_response;
    brpc::Controller held_submit_rpc;
    service.SubmitTask(&held_submit_rpc, &held_submit, &held_submit_response,
                       nullptr);
    ok &= Expect(!held_submit_rpc.Failed() &&
                     held_submit_response.task().state() == api::TASK_STATE_PENDING,
                 "canceling task must retain capacity while later work remains pending");

    cancel_ack.set_result(api::NODE_COMMAND_RESULT_APPLIED);
    api::AckNodeCommandResponse applied_cancel_response;
    brpc::Controller applied_cancel_rpc;
    service.AckNodeCommand(&applied_cancel_rpc, &cancel_ack, &applied_cancel_response,
                           nullptr);
    const auto canceled_task = controller.GetTask("pull-task-a");
    ok &= Expect(!applied_cancel_rpc.Failed() && canceled_task.has_value() &&
                     canceled_task->state == drex::controller::TaskState::kCanceled &&
                     !canceled_task->allocation.has_value(),
                 "applied cancellation should release allocation and remove the command");

    const auto automatically_scheduled =
        controller.GetTask("pull-task-rejected");
    ok &= Expect(automatically_scheduled.has_value() &&
                     automatically_scheduled->state ==
                         drex::controller::TaskState::kAllocated &&
                     automatically_scheduled->allocation.has_value() &&
                     automatically_scheduled->allocation->node_id == "node-a",
                 "capacity release should automatically schedule pending work");

    api::PollNodeCommandsResponse rejected_launch_commands;
    brpc::Controller rejected_launch_poll_rpc;
    poll({}, 0, &rejected_launch_commands, &rejected_launch_poll_rpc);
    ok &= Expect(!rejected_launch_poll_rpc.Failed() &&
                     rejected_launch_commands.commands_size() == 1 &&
                     rejected_launch_commands.commands(0).has_launch_task(),
                 "automatic allocation should produce a launch command");
    if (rejected_launch_commands.commands_size() == 1) {
        api::AckNodeCommandRequest rejected_launch_ack;
        rejected_launch_ack.set_node_id("node-a");
        rejected_launch_ack.set_agent_instance_id("agent-instance-a");
        rejected_launch_ack.set_command_id(
            rejected_launch_commands.commands(0).command_id());
        rejected_launch_ack.set_sequence(
            rejected_launch_commands.commands(0).sequence());
        rejected_launch_ack.set_result(api::NODE_COMMAND_RESULT_REJECTED);
        rejected_launch_ack.set_message("fake executor rejected launch");
        api::AckNodeCommandResponse rejected_launch_ack_response;
        brpc::Controller rejected_launch_ack_rpc;
        service.AckNodeCommand(&rejected_launch_ack_rpc, &rejected_launch_ack,
                               &rejected_launch_ack_response, nullptr);
        const auto rejected_task = controller.GetTask("pull-task-rejected");
        ok &= Expect(!rejected_launch_ack_rpc.Failed() &&
                         rejected_task.has_value() &&
                         rejected_task->state ==
                             drex::controller::TaskState::kFailed &&
                         !rejected_task->allocation.has_value(),
                     "rejected launch should fail the task and release its allocation");
    }

    const auto heartbeat_b =
        controller.Heartbeat("node-b", "agent-instance-b", 2, monotonic_now);
    ok &= Expect(heartbeat_b.ok(), "second node should remain healthy during restart test");
    ok &= Expect(controller.MarkStaleNodes(monotonic_now, 1s) == 1,
                 "only the idle first Agent instance should become stale");
    const api::RegisterNodeRequest replacement_a =
        MakeRegisterNodeRequest({"node-a", "agent-instance-a2", 8063, "gpu-0"});
    api::RegisterNodeResponse replacement_a_response;
    brpc::Controller replacement_a_rpc;
    service.RegisterNode(&replacement_a_rpc, &replacement_a,
                         &replacement_a_response, nullptr);
    ok &= Expect(!replacement_a_rpc.Failed(),
                 "replacement Agent should register after allocation release");

    api::PollNodeCommandsResponse replaced_instance_commands;
    brpc::Controller replaced_instance_rpc;
    poll({}, 0, &replaced_instance_commands, &replaced_instance_rpc);
    ok &= ExpectRpcError(replaced_instance_rpc,
                         api::ERROR_CODE_FAILED_PRECONDITION,
                         "replaced Agent instance must be fenced from later commands");

    monotonic_now += 40s;
    unix_now_ms += 40'000;
    api::PollNodeCommandsResponse expired_commands;
    brpc::Controller expired_poll_rpc;
    poll({"node-b", "agent-instance-b", 8064, "gpu-1"}, 0, &expired_commands,
         &expired_poll_rpc);
    const auto expired_task = controller.GetTask("pull-task-b");
    ok &= Expect(!expired_poll_rpc.Failed() && expired_commands.commands_size() == 0 &&
                     expired_task.has_value() &&
                     expired_task->state == drex::controller::TaskState::kExpired,
                 "launch must not be delivered at its exact lease deadline");
    return ok;
}

bool TestRuntimeComputeShareCommandLifecycle() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(
        controller, MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = RegisterNode(&service);

    const api::SubmitTaskRequest submit =
        MakeSubmitTaskRequest("runtime-share-task");
    api::SubmitTaskResponse submit_response;
    brpc::Controller submit_rpc;
    service.SubmitTask(&submit_rpc, &submit, &submit_response, nullptr);
    ok &= Expect(!submit_rpc.Failed() &&
                     submit_response.task().has_allocation(),
                 "runtime-share task should allocate");
    if (!submit_response.task().has_allocation()) {
        return false;
    }

    api::PollNodeCommandsRequest poll_request;
    poll_request.set_node_id("node-a");
    poll_request.set_agent_instance_id("agent-instance-a");
    poll_request.set_max_commands(4);
    api::PollNodeCommandsResponse launch_commands;
    brpc::Controller launch_poll_rpc;
    service.PollNodeCommands(&launch_poll_rpc, &poll_request,
                             &launch_commands, nullptr);
    if (!Expect(!launch_poll_rpc.Failed() &&
                    launch_commands.commands_size() == 1 &&
                    launch_commands.commands(0).has_launch_task(),
                "runtime-share task should produce a launch command")) {
        return false;
    }

    api::AckNodeCommandRequest launch_ack;
    launch_ack.set_node_id("node-a");
    launch_ack.set_agent_instance_id("agent-instance-a");
    launch_ack.set_command_id(launch_commands.commands(0).command_id());
    launch_ack.set_sequence(launch_commands.commands(0).sequence());
    launch_ack.set_result(api::NODE_COMMAND_RESULT_APPLIED);
    api::AckNodeCommandResponse launch_ack_response;
    brpc::Controller launch_ack_rpc;
    service.AckNodeCommand(&launch_ack_rpc, &launch_ack,
                           &launch_ack_response, nullptr);
    ok &= Expect(!launch_ack_rpc.Failed(),
                 "applied launch should make runtime updates eligible");

    api::UpdateTaskComputeShareRequest update;
    update.set_task_id("runtime-share-task");
    update.set_utilization_percent(75);
    api::UpdateTaskComputeShareResponse update_response;
    brpc::Controller update_rpc;
    service.UpdateTaskComputeShare(&update_rpc, &update, &update_response,
                                   nullptr);
    ok &= Expect(
        !update_rpc.Failed() &&
            update_response.task().has_compute_share_update() &&
            update_response.task().compute_share_update().state() ==
                api::TASK_COMPUTE_SHARE_UPDATE_STATE_PENDING &&
            update_response.task()
                    .compute_share_update()
                    .previous_utilization_percent() == 50 &&
            update_response.task()
                    .compute_share_update()
                    .target_utilization_percent() == 75,
        "Controller RPC should expose the pending share transition");

    api::PollNodeCommandsResponse update_commands;
    brpc::Controller update_poll_rpc;
    service.PollNodeCommands(&update_poll_rpc, &poll_request,
                             &update_commands, nullptr);
    if (!Expect(!update_poll_rpc.Failed() &&
                    update_commands.commands_size() == 1 &&
                    update_commands.commands(0).has_update_compute_share(),
                "running task should deliver a runtime-share command")) {
        return false;
    }
    const auto &delivered =
        update_commands.commands(0).update_compute_share();
    ok &= Expect(delivered.task_id() == "runtime-share-task" &&
                     delivered.allocation_id() ==
                         submit_response.task().allocation().allocation_id() &&
                     delivered.lease_generation() ==
                         submit_response.task().allocation().lease().generation() &&
                     delivered.resource_id() == "gpu-0" &&
                     delivered.utilization_percent() == 75 &&
                     delivered.revision() ==
                         update_response.task()
                             .compute_share_update()
                             .revision(),
                 "runtime-share command should preserve allocation fencing and revision");

    api::AckNodeCommandRequest update_ack;
    update_ack.set_node_id("node-a");
    update_ack.set_agent_instance_id("agent-instance-a");
    update_ack.set_command_id(update_commands.commands(0).command_id());
    update_ack.set_sequence(update_commands.commands(0).sequence());
    update_ack.set_result(api::NODE_COMMAND_RESULT_APPLIED);
    update_ack.set_message("XSched queue shares updated");
    api::AckNodeCommandResponse update_ack_response;
    brpc::Controller update_ack_rpc;
    service.AckNodeCommand(&update_ack_rpc, &update_ack,
                           &update_ack_response, nullptr);
    const auto applied_task = controller.GetTask("runtime-share-task");
    const auto applied_node = controller.GetNode("node-a");
    ok &= Expect(
        !update_ack_rpc.Failed() && applied_task.has_value() &&
            applied_task->allocation.has_value() &&
            applied_task->allocation->compute_resources.front()
                    .utilization_percent == 75 &&
            applied_task->compute_share_update.has_value() &&
            applied_task->compute_share_update->state ==
                drex::controller::TaskComputeShareUpdateState::kApplied &&
            applied_node.has_value() &&
            applied_node->compute_resources.front()
                    .used.utilization_percent == 75,
        "applied acknowledgement should commit the share and node accounting");

    api::UpdateTaskComputeShareRequest rejected_update;
    rejected_update.set_task_id("runtime-share-task");
    rejected_update.set_resource_id("gpu-0");
    rejected_update.set_utilization_percent(40);
    rejected_update.set_expected_revision(delivered.revision());
    api::UpdateTaskComputeShareResponse rejected_update_response;
    brpc::Controller rejected_update_rpc;
    service.UpdateTaskComputeShare(&rejected_update_rpc, &rejected_update,
                                   &rejected_update_response, nullptr);
    ok &= Expect(!rejected_update_rpc.Failed(),
                 "second runtime-share update should stage");

    api::PollNodeCommandsResponse rejected_commands;
    brpc::Controller rejected_poll_rpc;
    service.PollNodeCommands(&rejected_poll_rpc, &poll_request,
                             &rejected_commands, nullptr);
    if (!Expect(!rejected_poll_rpc.Failed() &&
                    rejected_commands.commands_size() == 1 &&
                    rejected_commands.commands(0).has_update_compute_share(),
                "second runtime-share command should be delivered")) {
        return false;
    }
    update_ack.set_command_id(rejected_commands.commands(0).command_id());
    update_ack.set_sequence(rejected_commands.commands(0).sequence());
    update_ack.set_result(api::NODE_COMMAND_RESULT_REJECTED);
    update_ack.set_message("runtime cannot apply the requested share");
    api::AckNodeCommandResponse rejected_ack_response;
    brpc::Controller rejected_ack_rpc;
    service.AckNodeCommand(&rejected_ack_rpc, &update_ack,
                           &rejected_ack_response, nullptr);
    const auto rejected_task = controller.GetTask("runtime-share-task");
    const auto rejected_node = controller.GetNode("node-a");
    ok &= Expect(
        !rejected_ack_rpc.Failed() && rejected_task.has_value() &&
            rejected_task->allocation.has_value() &&
            rejected_task->allocation->compute_resources.front()
                    .utilization_percent == 75 &&
            rejected_task->compute_share_update.has_value() &&
            rejected_task->compute_share_update->state ==
                drex::controller::TaskComputeShareUpdateState::kRejected &&
            rejected_node.has_value() &&
            rejected_node->compute_resources.front()
                    .used.utilization_percent == 75,
        "rejected acknowledgement should preserve the previously applied share");
    return ok;
}

bool TestTerminalReportBeforeLaunchAcknowledgement() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(controller,
                                  MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = RegisterNode(&service);

    const api::SubmitTaskRequest submit_request =
        MakeSubmitTaskRequest("fast-terminal-task");
    api::SubmitTaskResponse submit_response;
    brpc::Controller submit_rpc;
    service.SubmitTask(&submit_rpc, &submit_request, &submit_response, nullptr);
    ok &= Expect(!submit_rpc.Failed() &&
                     submit_response.task().state() == api::TASK_STATE_ALLOCATED,
                 "fast task should allocate before command delivery");

    api::PollNodeCommandsRequest poll_request;
    poll_request.set_node_id("node-a");
    poll_request.set_agent_instance_id("agent-instance-a");
    poll_request.set_max_commands(1);
    api::PollNodeCommandsResponse poll_response;
    brpc::Controller poll_rpc;
    service.PollNodeCommands(&poll_rpc, &poll_request, &poll_response, nullptr);
    ok &= Expect(!poll_rpc.Failed() && poll_response.commands_size() == 1,
                 "fast task launch should be delivered");
    if (!ok) {
        return false;
    }

    const api::NodeCommand &command = poll_response.commands(0);
    api::ReportTaskStateRequest result_request;
    result_request.set_task_id("fast-terminal-task");
    result_request.set_lease_generation(
        command.launch_task().allocation().lease().generation());
    result_request.set_state(api::TASK_STATE_SUCCEEDED);
    result_request.set_message("process exited before launch acknowledgement");
    api::ReportTaskStateResponse result_response;
    brpc::Controller result_rpc;
    service.ReportTaskState(&result_rpc, &result_request, &result_response, nullptr);
    ok &= Expect(!result_rpc.Failed() &&
                     result_response.task().state() == api::TASK_STATE_SUCCEEDED,
                 "terminal result should be accepted before launch acknowledgement");

    api::AckNodeCommandRequest acknowledgement;
    acknowledgement.set_node_id("node-a");
    acknowledgement.set_agent_instance_id("agent-instance-a");
    acknowledgement.set_command_id(command.command_id());
    acknowledgement.set_sequence(command.sequence());
    acknowledgement.set_result(api::NODE_COMMAND_RESULT_APPLIED);
    acknowledgement.set_message("process started");
    api::AckNodeCommandResponse acknowledgement_response;
    brpc::Controller acknowledgement_rpc;
    service.AckNodeCommand(&acknowledgement_rpc, &acknowledgement,
                           &acknowledgement_response, nullptr);
    ok &= Expect(!acknowledgement_rpc.Failed() &&
                     !acknowledgement_response.duplicate(),
                 "late launch acknowledgement should complete its command");

    api::AckNodeCommandResponse duplicate_response;
    brpc::Controller duplicate_rpc;
    service.AckNodeCommand(&duplicate_rpc, &acknowledgement,
                           &duplicate_response, nullptr);
    const auto task = controller.GetTask("fast-terminal-task");
    ok &= Expect(!duplicate_rpc.Failed() && duplicate_response.duplicate() &&
                     task.has_value() &&
                     task->state == drex::controller::TaskState::kSucceeded &&
                     task->status_message ==
                         "process exited before launch acknowledgement",
                 "late acknowledgement retry must preserve the terminal result");
    return ok;
}

bool TestCommandHistoryRetentionBound() {
    drex::controller::NodeCommandQueue queue(1);
    const drex::controller::NodeCommandTarget target{"node-a", "agent-a"};
    bool ok = true;

    for (std::uint64_t generation = 1; generation <= 2; ++generation) {
        drex::controller::Allocation allocation;
        allocation.allocation_id =
            "bounded-allocation-" + std::to_string(generation);
        allocation.task_id = "bounded-task-" + std::to_string(generation);
        allocation.node_id = target.node_id;
        allocation.lease.generation = generation;
        drex::controller::ProcessSpec process;
        process.argv = {"/bin/true"};
        process.working_directory = "/tmp";
        queue.EnqueueLaunch(allocation, process, target.agent_instance_id);

        const auto commands = queue.Poll(target, 1, 0ms);
        ok &= Expect(commands.size() == 1,
                     "bounded command should be available for acknowledgement");
        if (commands.size() != 1) {
            return false;
        }
        const auto claim = queue.ClaimAcknowledgement(
            {target, commands.front().command_id, commands.front().sequence,
             drex::controller::NodeCommandOutcome::kApplied});
        ok &= Expect(claim.state ==
                         drex::controller::AcknowledgementClaimState::kClaimed,
                     "bounded command acknowledgement should be claimed");
        queue.CompleteAcknowledgement(
            commands.front().command_id,
            drex::controller::NodeCommandOutcome::kApplied);
    }

    const auto snapshot = queue.GetSnapshot();
    ok &= Expect(snapshot.pending_commands == 0 &&
                     snapshot.completed_commands == 1 &&
                     snapshot.known_command_ids == 1,
                 "completed command tombstones should respect their retention bound");
    return ok;
}

bool TestHeartbeatReconcilesPendingTask() {
    ResourceController controller;
    TimePoint monotonic_now{};
    std::int64_t unix_now_ms = 1'700'000'000'000;
    ControllerServiceImpl service(
        controller, MakeClock(&monotonic_now, &unix_now_ms));
    bool ok = RegisterNode(&service);

    monotonic_now += 2s;
    unix_now_ms += 2'000;
    ok &= Expect(controller.MarkStaleNodes(monotonic_now, 1s) == 1,
                 "heartbeat reconciliation node should become stale");

    const api::SubmitTaskRequest request =
        MakeSubmitTaskRequest("heartbeat-pending-task");
    api::SubmitTaskResponse submit_response;
    brpc::Controller submit_rpc;
    service.SubmitTask(&submit_rpc, &request, &submit_response, nullptr);
    ok &= Expect(!submit_rpc.Failed() &&
                     submit_response.task().state() == api::TASK_STATE_PENDING,
                 "stale node should leave submitted work pending");

    api::HeartbeatRequest heartbeat;
    heartbeat.set_node_id("node-a");
    heartbeat.set_agent_instance_id("agent-instance-a");
    heartbeat.set_heartbeat_generation(2);
    api::HeartbeatResponse heartbeat_response;
    brpc::Controller heartbeat_rpc;
    service.Heartbeat(&heartbeat_rpc, &heartbeat, &heartbeat_response, nullptr);
    const auto task = controller.GetTask("heartbeat-pending-task");
    ok &= Expect(!heartbeat_rpc.Failed() && task.has_value() &&
                     task->state == drex::controller::TaskState::kAllocated,
                 "healthy heartbeat should immediately schedule pending work");
    return ok;
}

bool TestComputeCommandPruning() {
    namespace ctl = drex::controller;
    ctl::NodeCommandQueue queue;
    const ctl::NodeCommandTarget target{"node-a", "agent-a"};
    ctl::Allocation old;
    old.compute_session = true;
    old.allocation_id = "old";
    old.task_id = "reused";
    old.node_id = target.node_id;
    old.lease.generation = 1;
    ctl::TaskComputeShareUpdate update;
    update.revision = 1;
    queue.EnqueueComputeShareUpdate(old, update, target.agent_instance_id);
    const auto commands = queue.Poll(target, 1, 0ms);
    if (commands.size() != 1 || queue.PendingReferences().sessions.count("old") != 1) {
        return false;
    }
    const auto &command = commands.front();
    const auto claim = queue.ClaimAcknowledgement(
        {target, command.command_id, command.sequence, ctl::NodeCommandOutcome::kApplied});
    if (claim.state != ctl::AcknowledgementClaimState::kClaimed) {
        return false;
    }
    ctl::Allocation current = old;
    current.lease.generation = 2;
    current.allocation_id = "new";
    queue.EnqueueLaunch(current, {}, target.agent_instance_id);
    ctl::Allocation process = old;
    process.compute_session = false;
    process.allocation_id = "process";
    process.task_id = "process-task";
    queue.EnqueueCancel(process, target.agent_instance_id);
    queue.Discard(command.command_id);
    queue.DiscardEndedSessions({"old", "process"});
    if (!Expect(queue.GetSnapshot().pending_commands == 3, "claimed acknowledgements must survive pruning")) {
        return false;
    }
    queue.ReleaseAcknowledgement(command.command_id);
    queue.DiscardEndedSessions({"old", "process"});
    const auto remaining = queue.PendingReferences();
    return Expect(remaining.tasks.size() == 2 && remaining.sessions.size() == 1 &&
                      remaining.sessions.count("new") == 1 && queue.GetSnapshot().known_command_ids == 2,
                  "only the ended compute generation should be discarded");
}

bool TestCancelDuringComputePlacement() {
    using namespace drex::controller;
    struct Gate final : PlacementPolicy {
        mutable std::promise<void> selected;
        mutable std::promise<void> resume;
        PlacementDecision Consider(const TaskSpec &, const PlacementCandidate &,
                                   const PlacementCandidate *) const override {
            selected.set_value();
            resume.get_future().wait();
            return PlacementDecision::kSelectCandidateAndStop;
        }
    };
    // Either side can win. Only a pending cancellation can complete
    // locally. Every allocated cancellation must reach the owning Agent.
    for (int trial = 0; trial < 32; ++trial) {
        auto gate = std::make_shared<Gate>();
        ResourceController pool(1, gate);
        TimePoint now{};
        std::int64_t unix_ms = 1'700'000'000'000;
        ControllerServiceImpl service(pool, MakeClock(&now, &unix_ms));
        auto registration = MakeRegisterNodeRequest();
        registration.mutable_node()->set_compute_sessions_only(true);
        registration.mutable_node()->mutable_compute_resources(0)->set_resource_id("gpu:GPU-race");
        api::RegisterNodeResponse registered;
        brpc::Controller rpc;
        service.RegisterNode(&rpc, &registration, &registered, nullptr);
        auto request = MakeSubmitTaskRequest("race");
        auto *process = request.mutable_task()->mutable_process();
        process->Clear();
        process->set_compute_session_digest(drex::compute::Digest(std::string(32, 'x')));
        request.mutable_task()->mutable_resources()->mutable_compute_resources(0)->set_utilization_percent(100);
        api::SubmitTaskResponse result;
        brpc::Controller submit_rpc;
        auto start = std::async(std::launch::async, [&]() {
            service.SubmitTask(&submit_rpc, &request, &result, nullptr);
        });
        api::CancelTaskRequest cancel;
        cancel.set_task_id("race");
        api::CancelTaskResponse canceled;
        brpc::Controller cancel_rpc;
        if (gate->selected.get_future().wait_for(5s) != std::future_status::ready) {
            gate->resume.set_value();
            return Expect(false, "placement did not reach the test gate");
        }
        gate->resume.set_value();
        if (trial % 2 == 0) {
            std::this_thread::yield();
        }
        service.CancelTask(&cancel_rpc, &cancel, &canceled, nullptr);
        start.get();
        api::PollNodeCommandsRequest poll;
        poll.set_node_id(registration.node().node_id());
        poll.set_agent_instance_id(registration.agent_instance_id());
        poll.set_max_commands(4);
        api::PollNodeCommandsResponse response;
        brpc::Controller poll_rpc;
        service.PollNodeCommands(&poll_rpc, &poll, &response, nullptr);
        const auto &task = canceled.task();
        const bool pending = task.state() == api::TASK_STATE_CANCELED && !task.has_allocation() &&
                             response.commands_size() == 0;
        const bool assigned = task.state() == api::TASK_STATE_CANCELING && task.has_allocation() &&
                              response.commands_size() == 1 && response.commands(0).has_cancel_task() &&
                              response.commands(0).cancel_task().allocation_id() == task.allocation().allocation_id();
        if (!Expect(!rpc.Failed() && !submit_rpc.Failed() && !cancel_rpc.Failed() && !poll_rpc.Failed() &&
                        (pending || assigned),
                    "cancellation concurrent with allocation lost its Agent command")) {
            return false;
        }
    }
    return true;
}

bool TestAbandonedComputeCommands() {
    ResourceController pool(1);
    TimePoint now{};
    std::int64_t unix_ms = 1'700'000'000'000;
    ControllerServiceImpl service(pool, MakeClock(&now, &unix_ms));
    auto registration = MakeRegisterNodeRequest();
    registration.mutable_node()->set_compute_sessions_only(true);
    registration.mutable_node()->mutable_compute_resources(0)->set_resource_id("gpu:GPU-retention");
    api::RegisterNodeResponse registered;
    brpc::Controller rpc;
    service.RegisterNode(&rpc, &registration, &registered, nullptr);
    if (!Expect(!rpc.Failed(), "compute node registration should succeed")) {
        return false;
    }
    auto submit = [&](const std::string &id) {
        auto request = MakeSubmitTaskRequest(id);
        auto *process = request.mutable_task()->mutable_process();
        process->Clear();
        process->set_compute_session_digest(drex::compute::Digest(std::string(32, 'x')));
        request.mutable_task()->mutable_resources()->mutable_compute_resources(0)->set_utilization_percent(100);
        api::SubmitTaskResponse result;
        brpc::Controller call;
        service.SubmitTask(&call, &request, &result, nullptr);
        return Expect(!call.Failed() && result.task().has_allocation(), "compute task must acquire the slot");
    };
    if (!submit("lost-launch")) {
        return false;
    }
    // No command consumer: an unacknowledged launch and then an
    // unacknowledged cancellation both outlive their allocation.
    now += 31s;
    service.Maintain(now, 5min);
    if (!submit("lost-cancel")) {
        return false;
    }
    api::CancelTaskRequest cancel;
    cancel.set_task_id("lost-cancel");
    api::CancelTaskResponse canceled;
    brpc::Controller cancel_rpc;
    service.CancelTask(&cancel_rpc, &cancel, &canceled, nullptr);
    if (!Expect(!cancel_rpc.Failed() && canceled.task().has_allocation(), "cancellation should await the Agent")) {
        return false;
    }
    now += 31s;
    service.Maintain(now, 5min);
    if (!Expect(!pool.GetTask("lost-launch") && pool.GetTask("lost-cancel"),
                "unacknowledged compute commands must not pin expired tasks past the history bound")) {
        return false;
    }
    if (!submit("lost-launch")) {
        return false;
    }
    api::PollNodeCommandsRequest poll;
    poll.set_node_id(registration.node().node_id());
    poll.set_agent_instance_id(registration.agent_instance_id());
    poll.set_max_commands(4);
    api::PollNodeCommandsResponse response;
    brpc::Controller poll_rpc;
    service.PollNodeCommands(&poll_rpc, &poll, &response, nullptr);
    return Expect(!poll_rpc.Failed() && response.commands_size() == 1 &&
                      response.commands(0).has_launch_task() &&
                      response.commands(0).launch_task().allocation().task_id() == "lost-launch",
                  "recovering Agent must receive only the current generation");
}

bool TestComputeRelay() {
    namespace data = drex::compute::v1;
    using drex::controller::MonotonicClock;
    ResourceController pool;
    ControllerServiceImpl control(pool);
    drex::controller::ComputeRelay relay(pool);
    auto registration = MakeRegisterNodeRequest();
    registration.mutable_node()->set_compute_sessions_only(true);
    registration.mutable_node()->mutable_compute_resources(0)->set_resource_id("gpu:GPU-relay");
    api::RegisterNodeResponse registered;
    brpc::Controller registration_rpc;
    control.RegisterNode(&registration_rpc, &registration, &registered, nullptr);
    const std::string token(32, 'a');
    auto submit = MakeSubmitTaskRequest("compute");
    submit.mutable_task()->set_compute_priority(7);
    submit.mutable_task()->set_compute_queue_seconds(20);
    auto *process = submit.mutable_task()->mutable_process();
    process->Clear();
    process->set_compute_session_digest(drex::compute::Digest(token));
    submit.mutable_task()->mutable_resources()->mutable_compute_resources(0)->set_utilization_percent(100);
    brpc::Controller submit_rpc;
    api::SubmitTaskResponse submitted;
    control.SubmitTask(&submit_rpc, &submit, &submitted, nullptr);
    const auto &allocation = submitted.task().allocation();
    if (registration_rpc.Failed() || submit_rpc.Failed() || !submitted.task().has_allocation() ||
        !pool.ReportTaskState("compute", allocation.lease().generation(), drex::controller::TaskState::kRunning,
                              MonotonicClock::now())
             .ok()) {
        return Expect(false, "compute session should start");
    }
    if (!Expect(submitted.task().spec().compute_priority() == 7 &&
                    submitted.task().spec().compute_queue_seconds() == 20,
                "submit must acknowledge compute admission options")) {
        return false;
    }
    auto changed = submit;
    changed.mutable_task()->set_compute_priority(8);
    brpc::Controller changed_rpc;
    api::SubmitTaskResponse rejected;
    control.SubmitTask(&changed_rpc, &changed, &rejected, nullptr);
    if (!ExpectRpcError(changed_rpc, api::ERROR_CODE_ALREADY_EXISTS,
                        "an idempotent retry cannot change compute priority")) {
        return false;
    }
    changed = submit;
    changed.mutable_task()->set_compute_queue_seconds(21);
    brpc::Controller queue_rpc;
    control.SubmitTask(&queue_rpc, &changed, &rejected, nullptr);
    if (!ExpectRpcError(queue_rpc, api::ERROR_CODE_ALREADY_EXISTS,
                        "an idempotent retry cannot change the queue limit")) {
        return false;
    }
    data::ComputeRequest request;
    request.set_task_id("compute");
    request.set_allocation_id(allocation.allocation_id());
    request.set_lease_generation(allocation.lease().generation());
    request.mutable_allocate()->set_elements(4);
    auto invoke = [&]() {
        brpc::Controller rpc;
        data::ComputeResponse response;
        relay.Invoke(&rpc, &request, &response, nullptr);
        return !rpc.Failed() && response.buffer() == 7;
    };
    request.set_capability(std::string(32, 'b'));
    bool ok = Expect(!invoke(), "wrong capability must be rejected");
    request.set_capability(token);
    auto result = std::async(std::launch::async, invoke);
    data::PollRequest identity;
    identity.set_node_id(allocation.node_id());
    identity.set_agent_instance_id(registration.agent_instance_id());
    data::Work work;
    brpc::Controller poll;
    relay.Poll(&poll, &identity, &work, nullptr);
    ok &= Expect(!poll.Failed() && work.has_request() && work.request().capability().empty() &&
                     work.request().allocate().elements() == 4,
                 "Agent receives the operation without the capability");
    data::Completion response;
    *response.mutable_agent() = identity;
    response.mutable_result()->set_buffer(7);
    auto complete = [&]() {
        brpc::Controller rpc;
        data::CompletionAck ack;
        relay.Complete(&rpc, &response, &ack, nullptr);
        return !rpc.Failed();
    };
    ok &= Expect(!complete(), "mismatched operation ID must fail");
    response.set_operation_id(work.operation_id());
    ok &= Expect(complete() && result.get(), "correct operation completes once");
    ok &= Expect(!complete(), "duplicate completion must fail");

    // A release reports the terminal task state before returning its RPC
    // completion. Hold that completion until a second client has used the slot.
    auto release = request;
    release.mutable_release();
    auto closing = std::async(std::launch::async, [&relay, release]() {
        brpc::Controller rpc;
        data::ComputeResponse reply;
        relay.Invoke(&rpc, &release, &reply, nullptr);
        return !rpc.Failed();
    });
    brpc::Controller release_poll;
    data::Work closing_work;
    relay.Poll(&release_poll, &identity, &closing_work, nullptr);
    ok &= Expect(!release_poll.Failed() && closing_work.request().has_release(),
                 "first session release must reach the Agent");
    ok &= Expect(pool.ReportTaskState("compute", allocation.lease().generation(),
                                      drex::controller::TaskState::kSucceeded, MonotonicClock::now())
                     .ok(),
                 "first task frees capacity before its final reply");
    submit.mutable_task()->set_task_id("next");
    const std::string next_token(32, 'c');
    submit.mutable_task()->mutable_process()->set_compute_session_digest(drex::compute::Digest(next_token));
    brpc::Controller next_rpc;
    api::SubmitTaskResponse next;
    control.SubmitTask(&next_rpc, &submit, &next, nullptr);
    const auto &second = next.task().allocation();
    ok &= Expect(!next_rpc.Failed() && second.node_id() == allocation.node_id() &&
                     second.allocation_id() != allocation.allocation_id() &&
                     pool.ReportTaskState("next", second.lease().generation(), drex::controller::TaskState::kRunning,
                                          MonotonicClock::now())
                         .ok(),
                 "a different allocation should reuse the slot");
    request.set_task_id("next");
    request.set_allocation_id(second.allocation_id());
    request.set_lease_generation(second.lease().generation());
    request.set_capability(next_token);
    auto second_result = std::async(std::launch::async, invoke);
    data::Work next_work;
    brpc::Controller next_poll;
    relay.Poll(&next_poll, &identity, &next_work, nullptr);
    ok &= Expect(!next_poll.Failed() && next_work.request().task_id() == "next",
                 "old Release must not block the new session");
    response.set_operation_id(next_work.operation_id());
    ok &= Expect(complete() && second_result.get(), "new operation completes before old Release");
    response.set_operation_id(closing_work.operation_id());
    response.clear_result();
    ok &= Expect(complete() && closing.get(), "delayed Release must match only the old allocation");
    ok &= Expect(!complete(), "late duplicate must not affect the next allocation");
    ok &= Expect(pool.ExpireLeases(MonotonicClock::now() + 31s) == 1 && !invoke(),
                 "expired session must not accept data operations");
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

        api::PollNodeCommandsRequest poll_request;
        poll_request.set_node_id("node-a");
        poll_request.set_agent_instance_id("agent-instance-a");
        poll_request.set_max_commands(1);
        poll_request.set_wait_timeout_ms(0);
        api::PollNodeCommandsResponse poll_response;
        brpc::Controller poll_rpc;
        stub.PollNodeCommands(&poll_rpc, &poll_request, &poll_response, nullptr);
        ok &= Expect(!poll_rpc.Failed() && poll_response.commands_size() == 1 &&
                         poll_response.commands(0).has_launch_task(),
                     "node command pull should cross the real bRPC transport: " +
                         poll_rpc.ErrorText());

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

int main() try {
    const bool ok = TestListPagination() &&
                    TestRpcEnvelopeAndResponseBounds() &&
                    TestControllerServiceLifecycle() &&
                    TestErrorsAndPendingAutomaticScheduling() &&
                    TestNodeCommandPullLifecycle() &&
                    TestRuntimeComputeShareCommandLifecycle() &&
                    TestTerminalReportBeforeLaunchAcknowledgement() &&
                    TestCommandHistoryRetentionBound() &&
                    TestComputeCommandPruning() &&
                    TestAbandonedComputeCommands() &&
                    TestCancelDuringComputePlacement() &&
                    TestHeartbeatReconcilesPendingTask() &&
                    TestComputeRelay() && TestBrpcRoundTrip();
    if (ok) {
        std::cout << "controller_service_test: PASS\n";
        return 0;
    }
    return 1;
} catch (const std::exception &error) {
    std::cerr << "controller_service_test: " << error.what() << '\n';
    return 1;
} catch (...) {
    std::cerr << "controller_service_test: unknown exception\n";
    return 1;
}
