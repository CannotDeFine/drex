#include "compute/direct_service.h"

#include "compute/progress.h"
#include "compute/shape.h"

#include <brpc/closure_guard.h>

#include <exception>
#include <stdexcept>
#include <utility>

namespace drex::compute {

DirectService::DirectService(compute::Service &service, ProgressReporter &progress, std::string node_id,
                             std::size_t max_sessions)
    : service_(service), progress_(progress), node_id_(std::move(node_id)) {
    // Service blocks its caller until the device has finished. Threads of
    // our own keep that away from the ones bRPC needs for heartbeats. Each
    // session has one operation at a time; the extra thread answers others.
    workers_.reserve(max_sessions + 1);
    for (std::size_t i = 0; i <= max_sessions; ++i) {
        workers_.emplace_back(&DirectService::Run, this);
    }
}

DirectService::~DirectService() {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    queued_.notify_all();
    for (auto &worker : workers_) {
        worker.join();
    }
}

void DirectService::Queue(std::function<void()> call) {
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        calls_.push_back(std::move(call));
    }
    queued_.notify_one();
}

void DirectService::Run() {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        queued_.wait(lock, [this] { return stopping_ || !calls_.empty(); });
        if (calls_.empty()) {
            return;
        }
        const auto call = std::move(calls_.front());
        calls_.pop_front();
        lock.unlock();
        call();
        lock.lock();
    }
}

void DirectService::Attach(google::protobuf::RpcController *rpc, const v1::AttachRequest *request,
                           v1::AttachResponse *reply, google::protobuf::Closure *done) {
    Queue([this, rpc, request, reply, done] {
        const brpc::ClosureGuard guard(done);
        if (!service_.Holds(*request)) {
            rpc->SetFailed("this Agent does not hold the compute session");
            return;
        }
        reply->set_node_id(node_id_);
        reply->set_max_payload_bytes(kMaxDirectBytes);
    });
}

void DirectService::Invoke(google::protobuf::RpcController *rpc, const v1::ComputeRequest *request,
                           v1::ComputeResponse *reply, google::protobuf::Closure *done) {
    Queue([this, rpc, request, reply, done] {
        const brpc::ClosureGuard guard(done);
        try {
            Serve(*request, *reply);
        } catch (const std::exception &error) {
            reply->Clear();
            rpc->SetFailed(error.what());
        }
    });
}

void DirectService::Serve(const v1::ComputeRequest &request, v1::ComputeResponse &reply) {
    if (!service_.Authorized(request)) {
        throw std::runtime_error("inactive or unauthorized compute session");
    }
    if (request.has_refresh()) {
        // Only the Controller can reserve more time.
        throw std::invalid_argument("refresh a compute lease through the Controller");
    }
    if (request.has_release()) {
        // The Controller stops accepting reports once the session has ended.
        progress_.Flush();
    }
    service_.Execute(request, reply);
    if (auto progress = ProgressOf(request, reply)) {
        if (progress->request_yield_hint()) {
            reply.set_yield_hint(progress_.Ask(std::move(*progress)));
        } else {
            progress_.Add(std::move(*progress));
        }
    }
}

} // namespace drex::compute
