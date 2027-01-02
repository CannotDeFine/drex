#pragma once

#include "controller/resource_controller.h"
#include "controller/sequence.h"
#include "drex/compute/v1/compute.pb.h"

#include <bthread/condition_variable.h>
#include <bthread/mutex.h>

#include <map>
#include <utility>

namespace drex::controller {

// One operation per allocation. A timed-out handoff is never replayed.
class ComputeRelay final : public compute::v1::ComputeService {
  public:
    explicit ComputeRelay(ResourceController &pool) : pool_(pool) {}

    void Invoke(google::protobuf::RpcController *rpc, const compute::v1::ComputeRequest *request,
                compute::v1::ComputeResponse *reply, google::protobuf::Closure *done) override;
    void Poll(google::protobuf::RpcController *rpc, const compute::v1::PollRequest *request,
              compute::v1::Work *reply, google::protobuf::Closure *done) override;
    void Complete(google::protobuf::RpcController *rpc, const compute::v1::Completion *request,
                  compute::v1::CompletionAck *reply, google::protobuf::Closure *done) override;
    // Accounting for operations that clients sent directly to an Agent.
    void ReportProgress(google::protobuf::RpcController *rpc, const compute::v1::ProgressReport *request,
                        compute::v1::ProgressAck *reply, google::protobuf::Closure *done) override;

  private:
    // Empty if the session is no longer active or the metrics are invalid.
    std::optional<compute::v1::YieldHint> Record(const Allocation &allocation, const compute::v1::Progress &progress);

    struct Pending {
        std::string node;
        std::string instance;
        compute::v1::Work work;
        TimePoint handoff_deadline{};
        std::optional<TimePoint> refresh_expiry;
        bool delivered{false};
        std::optional<compute::v1::Completion> completion;
        bthread::ConditionVariable completed;
    };

    ResourceController &pool_;
    bthread::Mutex mutex_;
    struct PollGroup {
        bthread::ConditionVariable available;
        std::size_t waiting{0};
    };
    // Only live long polls retain a group. A replacement Agent must not
    // share a wakeup with the previous instance of the same node.
    using Agent = std::pair<std::string, std::string>;
    std::map<Agent, PollGroup> pollers_;
    // Key by allocation, not node: an old Release reply may still be in
    // flight after the slot has been reassigned to a different allocation.
    std::map<std::string, Pending> pending_;
    std::uint64_t sequence_{NewSequenceBase()};
};

} // namespace drex::controller
