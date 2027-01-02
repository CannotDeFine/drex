#pragma once

#include "compute/progress_reporter.h"
#include "compute/service.h"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace drex::compute {

// The Agent's own data endpoint. The Controller still admits, renews and
// ends every session. Only the bytes of its operations take a shorter path.
class DirectService final : public v1::ComputeService {
  public:
    DirectService(compute::Service &service, ProgressReporter &progress, std::string node_id, std::size_t max_sessions);
    // Every accepted call must have completed: stop and join the server first.
    ~DirectService() override;
    DirectService(const DirectService &) = delete;
    DirectService &operator=(const DirectService &) = delete;

    void Attach(google::protobuf::RpcController *rpc, const v1::AttachRequest *request, v1::AttachResponse *reply,
                google::protobuf::Closure *done) override;
    void Invoke(google::protobuf::RpcController *rpc, const v1::ComputeRequest *request, v1::ComputeResponse *reply,
                google::protobuf::Closure *done) override;

  private:
    void Queue(std::function<void()> call);
    void Run();
    void Serve(const v1::ComputeRequest &request, v1::ComputeResponse &reply);

    compute::Service &service_;
    ProgressReporter &progress_;
    std::string node_id_;
    std::mutex mutex_;
    std::condition_variable queued_;
    std::deque<std::function<void()>> calls_;
    bool stopping_{false};
    std::vector<std::thread> workers_;
};

} // namespace drex::compute
