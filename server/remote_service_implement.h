#ifndef REMOTE_SERVICE_IMPLEMENT_H
#define REMOTE_SERVICE_IMPLEMENT_H

#include "remote_service.pb.h"

class RemoteServiceImplement final : public remote_service::TaskManage {
  public:
    void prepare_task(google::protobuf::RpcController *controller, const remote_service::PrepareTaskRequest *request,
                      remote_service::PrepareTaskResponse *response, google::protobuf::Closure *done) override;
    void upload_file_chunk(google::protobuf::RpcController *controller, const remote_service::UploadFileChunkRequest *request,
                           remote_service::UploadFileChunkResponse *response, google::protobuf::Closure *done) override;
    void start_task(google::protobuf::RpcController *controller, const remote_service::StartTaskRequest *request,
                    remote_service::StartTaskResponse *response, google::protobuf::Closure *done) override;
    void fetch_task_logs(google::protobuf::RpcController *controller, const remote_service::FetchTaskLogsRequest *request,
                         remote_service::FetchTaskLogsResponse *response, google::protobuf::Closure *done) override;
    void query_task_status(google::protobuf::RpcController *controller, const remote_service::QueryTaskStatusRequest *request,
                           remote_service::QueryTaskStatusResponse *response, google::protobuf::Closure *done) override;
    void update_utilization(google::protobuf::RpcController *controller, const remote_service::UpdateUtilizationRequest *request,
                            remote_service::UpdateUtilizationResponse *response, google::protobuf::Closure *done) override;
    void cancel_task(google::protobuf::RpcController *controller, const remote_service::CancelTaskRequest *request,
                     remote_service::CancelTaskResponse *response, google::protobuf::Closure *done) override;
};

#endif
