#include "DLT645GrpcService.h"

#include <grpcpp/support/status.h>

#include <google/protobuf/message.h>

#include "DisplayTransport.hpp"
#include "Logger.h"
#include "ProtoLogUtil.hpp"

namespace DLT645 {
void DLT645GrpcServiceImpl::getDLT645(DLT645* module) {
  module_ = module;
}

grpc::Status DLT645GrpcServiceImpl::UpdateConfig(grpc::ServerContext*,
                                                 const DLT645Proto::UpdateConfigRequest* request,
                                                 DLT645Proto::UpdateConfigResponse* response) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DLT645 UpdateConfig 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  LOG_INFO("收到 DLT645 配置更新请求报文: {}", formatProtoForLog(*request));
  auto status = module_->linkManager().UpdateConfig(*request, response);
  LOG_INFO("收到 DLT645 配置更新响应报文: {}", formatProtoForLog(*response));
  if (!status.ok()) {
    LOG_ERROR("DLT645 配置更新失败: 原因={}", status.error_message());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::GetConfig(grpc::ServerContext*,
                                              const DLT645Proto::Empty* request,
                                              DLT645Proto::GetConfigResponse* response) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DLT645 GetConfig 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().GetConfig(response);
  LOG_INFO("DLT645 MQTT 配置查询响应报文: configured={}, message={}", response->configured(), response->message());
  if (!status.ok()) {
    LOG_ERROR("DLT645 查询 MQTT 配置失败: 原因={}", status.error_message());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::UpsertLink(grpc::ServerContext*,
                                               const DLT645Proto::UpsertLinkRequest* request,
                                               DLT645Proto::LinkInfo* response) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DLT645 UpsertLink 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  LOG_INFO("收到 DLT645 连接配置请求报文: {}", formatProtoForLog(*request));
  auto status = module_->linkManager().UpsertLink(*request, response);
  LOG_INFO("收到 DLT645 连接配置响应报文: {}", formatProtoForLog(*response));
  if (!status.ok()) {
    LOG_ERROR("DLT645 连接配置失败: conn_name={}, 原因={}", request->config().conn_name(), status.error_message());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::RenameLink(grpc::ServerContext*,
                                               const DLT645Proto::RenameLinkRequest* request,
                                               DLT645Proto::LinkInfo* response) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DLT645 RenameLink 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  LOG_INFO("收到 DLT645 连接改名请求报文: {}", formatProtoForLog(*request));
  auto status = module_->linkManager().RenameLink(request->old_conn_name(), request->new_conn_name(), response);
  LOG_INFO("收到 DLT645 连接改名响应报文: {}", formatProtoForLog(*response));
  if (!status.ok()) {
    LOG_ERROR("DLT645 连接改名失败: old_conn_name={}, new_conn_name={}, 原因={}",
              request->old_conn_name(),
              request->new_conn_name(),
              status.error_message());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::GetLink(grpc::ServerContext*,
                                            const DLT645Proto::GetLinkRequest* request,
                                            DLT645Proto::LinkInfo* response) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DLT645 GetLink 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().GetLink(request->conn_name(), response);
  if (!status.ok()) {
    LOG_ERROR("DLT645 查询连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::ListLinks(
    grpc::ServerContext* context, const DLT645Proto::Empty*, DLT645Proto::ListLinksResponse* response) {
  auto status = readLinks(response, mskdsp::display::HasDisplayFlag(context, "x-msk-link-count-only"));
  if (status.ok() && context) mskdsp::display::PrepareResponse(context, *response, "DLT645.ListLinks");
  return status;
}

grpc::Status DLT645GrpcServiceImpl::ListLinkChanges(
    grpc::ServerContext* context, const DLT645Proto::ListLinkChangesRequest* request,
    DLT645Proto::ListLinkChangesResponse* response) {
  if (!request || !response) return {grpc::StatusCode::INVALID_ARGUMENT, "连接增量请求或响应为空"};
  DLT645Proto::ListLinksResponse all;
  auto status = readLinks(&all);
  if (!status.ok()) return status;
  linkSnapshots_.Build(request->cursor(), all.links(), *response);
  LOG_DEBUG("DLT645 连接列表同步完成: 全量={}, 返回连接数={}, 删除数={}",
            response->full(), response->links_size(), response->removed_conn_ids_size());
  if (context) mskdsp::display::PrepareResponse(context, *response, "DLT645.ListLinkChanges");
  return grpc::Status::OK;
}

grpc::Status DLT645GrpcServiceImpl::readLinks(DLT645Proto::ListLinksResponse* response, bool countOnly) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (response == nullptr) {
    LOG_ERROR("DLT645 ListLinks 响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
  }
  auto status = module_->linkManager().ListLinks(response, countOnly);
  if (!status.ok()) {
    LOG_ERROR("DLT645 获取连接列表失败: {}", status.error_message());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::DeleteLink(grpc::ServerContext*,
                                               const DLT645Proto::DeleteLinkRequest* request,
                                               DLT645Proto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("DLT645 DeleteLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = module_->linkManager().DeleteLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("DLT645 删除连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("DLT645 已删除连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::StartLink(grpc::ServerContext*,
                                              const DLT645Proto::StartLinkRequest* request,
                                              DLT645Proto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("DLT645 StartLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = module_->linkManager().StartLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("DLT645 启动连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("DLT645 已启动连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::StopLink(grpc::ServerContext*,
                                             const DLT645Proto::StopLinkRequest* request,
                                             DLT645Proto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("DLT645 StopLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = module_->linkManager().StopLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("DLT645 停止连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("DLT645 已停止连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::UpsertPointTable(grpc::ServerContext* context,
                                                     const DLT645Proto::UpsertPointTableRequest* request,
                                                     DLT645Proto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("DLT645 UpsertPointTable 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  std::string revision;
  auto status = module_->linkManager().UpsertPointTable(*request, &revision);
  if (status.ok() && context) context->AddInitialMetadata("x-msk-point-table-revision", revision);
  if (!status.ok()) {
    LOG_ERROR("DLT645 点表更新失败: conn_name={}, 点数={}, 数据块数={}, replace={}, 原因={}",
              request->conn_name(), request->points_size(), request->blocks_size(),
              request->replace(), status.error_message());
  } else {
    LOG_INFO("DLT645 点表更新成功: conn_name={}, 点数={}, 数据块数={}, replace={}",
             request->conn_name(), request->points_size(), request->blocks_size(),
             request->replace());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::AppendPointTable(grpc::ServerContext*,
                                                     const DLT645Proto::AppendPointTableRequest* request,
                                                     DLT645Proto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("DLT645 AppendPointTable 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = module_->linkManager().AppendPointTable(*request);
  if (status.ok()) {
    LOG_INFO("DLT645 模板点表追加成功: conn_name={}, 单点数={}, 数据块数={}",
             request->conn_name(), request->points_size(), request->blocks_size());
  } else {
    LOG_WARNING("DLT645 模板点表追加失败: conn_name={}, 单点数={}, 数据块数={}, 原因={}",
                request->conn_name(), request->points_size(), request->blocks_size(), status.error_message());
  }
  return status;
}

grpc::Status DLT645GrpcServiceImpl::GetPointTable(grpc::ServerContext* context,
                                                  const DLT645Proto::GetPointTableRequest* request,
                                                  DLT645Proto::PointTable* response) {
  if (module_ == nullptr) {
    LOG_ERROR("DLT645 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("DLT645 GetPointTable 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().GetPointTable(request->conn_name(), response, request->has_page() ? &request->page() : nullptr);
  if (!status.ok()) {
    LOG_ERROR("DLT645 查询点表失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else if (context) {
    mskdsp::display::PreparePointTableResponse(context, *response, "DLT645.GetPointTable");
  }
  return status;
}
}  // namespace DLT645
