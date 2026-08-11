#include "client/controller_client.h"
#include "controller/controller_service.h"

#include <brpc/controller.h>
#include <brpc/server.h>

#include <iostream>
#include <string>

namespace {

namespace api = ::drex::control::v1;
using drex::client::BrpcControllerClient;
using drex::client::BrpcControllerClientOptions;
using drex::controller::ControllerServiceImpl;
using drex::controller::ResourceController;

bool Expect(bool condition, const std::string &message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
    }
    return condition;
}

bool RegisterCpuNode(api::ControllerService_Stub *stub) {
    api::RegisterNodeRequest request;
    request.set_heartbeat_generation(1);
    request.set_agent_instance_id("client-test-agent");
    auto *node = request.mutable_node();
    node->set_node_id("client-test-node");
    node->mutable_endpoint()->set_host("127.0.0.1");
    node->mutable_endpoint()->set_port(8063);
    node->set_accepts_tasks(true);
    node->set_cpu_core_count(4);
    node->set_memory_bytes(1ULL << 30U);

    api::RegisterNodeResponse response;
    brpc::Controller rpc;
    stub->RegisterNode(&rpc, &request, &response, nullptr);
    return Expect(!rpc.Failed(),
                  "test CPU node should register: " + rpc.ErrorText());
}

api::SubmitTaskRequest MakeTask() {
    api::SubmitTaskRequest request;
    request.set_lease_duration_ms(30'000);
    auto *task = request.mutable_task();
    task->set_task_id("client-task");
    task->mutable_resources()->set_cpu_core_count(1);
    task->mutable_resources()->set_memory_bytes(1'024);
    task->mutable_process()->add_argv("/bin/true");
    task->mutable_process()->set_working_directory("/tmp");
    return request;
}

bool TestBrpcTaskClient() {
    ResourceController controller;
    ControllerServiceImpl service(controller);
    brpc::Server server;
    bool ok = Expect(server.AddService(&service, brpc::SERVER_DOESNT_OWN_SERVICE) ==
                         0,
                     "Controller service should register for the Client test");
    brpc::ServerOptions server_options;
    ok &= Expect(server.Start("127.0.0.1", brpc::PortRange(55'001, 60'000),
                              &server_options) == 0,
                 "Controller should listen on loopback for the Client test");
    if (!ok) {
        server.Stop(0);
        server.Join();
        return false;
    }

    const std::string address =
        "127.0.0.1:" + std::to_string(server.listen_address().port);
    brpc::Channel raw_channel;
    brpc::ChannelOptions raw_options;
    raw_options.protocol = "baidu_std";
    raw_options.timeout_ms = 2'000;
    ok &= Expect(raw_channel.Init(address.c_str(), "", &raw_options) == 0,
                 "test setup should connect to the Controller");
    api::ControllerService_Stub raw_stub(&raw_channel);
    ok &= RegisterCpuNode(&raw_stub);

    BrpcControllerClientOptions options;
    options.controller_address = address;
    options.timeout_ms = 2'000;
    BrpcControllerClient client(options);
    ok &= Expect(client.ready(), "production Client should initialize");

    const auto submitted = client.SubmitTask(MakeTask());
    ok &= Expect(submitted.call.ok() &&
                     submitted.task.state() == api::TASK_STATE_ALLOCATED &&
                     submitted.task.allocation().node_id() == "client-test-node",
                 "Client should submit and receive the concrete allocation");

    const auto fetched = client.GetTask("client-task");
    ok &= Expect(fetched.call.ok() &&
                     fetched.task.state() == api::TASK_STATE_ALLOCATED,
                 "Client should fetch the current task state");

    api::ListNodesRequest list_nodes;
    list_nodes.set_page_size(8);
    const auto nodes = client.ListNodes(list_nodes);
    ok &= Expect(nodes.call.ok() && nodes.response.nodes_size() == 1 &&
                     nodes.response.nodes(0).node().node_id() ==
                         "client-test-node",
                 "Client should list the Controller node inventory");

    api::ListTasksRequest list_tasks;
    list_tasks.set_page_size(8);
    const auto tasks = client.ListTasks(list_tasks);
    ok &= Expect(tasks.call.ok() && tasks.response.tasks_size() == 1 &&
                     tasks.response.tasks(0).spec().task_id() == "client-task",
                 "Client should list the Controller task inventory");

    api::UpdateTaskComputeShareRequest share_update;
    share_update.set_task_id("client-task");
    share_update.set_utilization_percent(50);
    const auto unsupported_share =
        client.UpdateTaskComputeShare(share_update);
    ok &= Expect(!unsupported_share.call.ok() &&
                     unsupported_share.call.error_code ==
                         api::ERROR_CODE_FAILED_PRECONDITION,
                 "Client should preserve runtime-share RPC application errors");

    const auto canceled = client.CancelTask("client-task");
    ok &= Expect(canceled.call.ok() &&
                     canceled.task.state() == api::TASK_STATE_CANCELING,
                 "Client should request cancellation through bRPC");

    const auto missing = client.GetTask("missing");
    ok &= Expect(!missing.call.ok() &&
                     missing.call.error_code == api::ERROR_CODE_NOT_FOUND,
                 "Client should preserve stable Controller application errors");

    server.Stop(0);
    server.Join();
    return ok;
}

bool TestInvalidOptions() {
    BrpcControllerClientOptions options;
    options.timeout_ms = 0;
    BrpcControllerClient client(options);
    const auto result = client.GetTask("task");
    return Expect(!client.ready() && !result.call.ok(),
                  "invalid bRPC options should fail before making a call");
}

} // namespace

int main() {
    if (TestInvalidOptions() && TestBrpcTaskClient()) {
        std::cout << "client_controller_client_test: PASS\n";
        return 0;
    }
    return 1;
}
