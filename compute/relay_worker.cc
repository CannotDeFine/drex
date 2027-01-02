#include "compute/service.h"

#include <brpc/channel.h>
#include <brpc/controller.h>

#include <chrono>
#include <optional>
#include <thread>

namespace drex::compute {

void Service::Step(brpc::Channel &channel, const v1::PollRequest &identity) {
    v1::ComputeService_Stub stub(&channel);
    v1::Work work;
    brpc::Controller poll;
    const auto started = Clock::now();
    stub.Poll(&poll, &identity, &work, nullptr);
    if (poll.Failed()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        return;
    }
    if (!work.has_request()) {
        return;
    }

    v1::Completion completion;
    *completion.mutable_agent() = identity;
    completion.set_operation_id(work.operation_id());
    try {
        std::optional<Clock::time_point> deadline;
        if (work.remaining_lease_ms() > 0) {
            // Start from before the long poll: never add transit time to a grant.
            deadline = started + std::chrono::milliseconds(work.remaining_lease_ms());
        }
        Execute(work.request(), *completion.mutable_result(), deadline);
        if (completion.result().output().size() > kMaxRelayedBytes) {
            throw std::runtime_error("operator output exceeds 1 MiB, the limit of data relayed by the Controller");
        }
    } catch (const std::exception &error) {
        completion.clear_result();
        completion.set_error(error.what());
    }
    v1::CompletionAck ack;
    brpc::Controller rpc;
    stub.Complete(&rpc, &completion, &ack, nullptr);
}

} // namespace drex::compute
