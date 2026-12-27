#include "ModbusRTUGrpcService.h"

#include <grpcpp/support/status.h>

#include "DisplayTransport.hpp"
#include "Logger.h"
#include "ModbusRTU.h"

namespace ModbusRTU {
void ModbusRTUGrpcServiceImpl::setModbusRTU(ModbusRTU* module) {
  module_ = module;
}
grpc::Status ModbusRTUGrpcServiceImpl::UpdateConfig(
    grpc::ServerContext*, const ModbusRTUProto::UpdateConfigRequest* request, ModbusRTUProto::UpdateConfigResponse* response) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("ModbusRTU UpdateConfig 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().UpdateConfig(*request, response);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 更新 MQTT 配置失败: 原因={}", status.error_message());
  } else {
    LOG_INFO("ModbusRTU MQTT 配置更新完成: ok={}, message={}", response->ok(), response->message());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::GetConfig(
    grpc::ServerContext*, const ModbusRTUProto::Empty* request, ModbusRTUProto::GetConfigResponse* response) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("ModbusRTU GetConfig 请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().GetConfig(response);
  LOG_INFO("ModbusRTU MQTT 配置查询响应报文: configured={}, message={}", response->configured(), response->message());
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 查询 MQTT 配置失败: 原因={}", status.error_message());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::UpsertLink(
    grpc::ServerContext*, const ModbusRTUProto::UpsertLinkRequest* request, ModbusRTUProto::LinkInfo* response) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("ModbusRTU UpsertLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().UpsertLink(*request, response);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 配置连接失败: conn_name={}, 原因={}", request->config().conn_name(), status.error_message());
  } else {
    LOG_INFO("ModbusRTU 已配置连接: conn_name={}, conn_id={}", request->config().conn_name(), response->conn_id());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::RenameLink(
    grpc::ServerContext*, const ModbusRTUProto::RenameLinkRequest* request, ModbusRTUProto::LinkInfo* response) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("ModbusRTU RenameLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().RenameLink(request->old_conn_name(), request->new_conn_name(), response);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 改名连接失败: old_conn_name={}, new_conn_name={}, 原因={}",
              request->old_conn_name(),
              request->new_conn_name(),
              status.error_message());
  } else {
    LOG_INFO("ModbusRTU 已改名连接: old_conn_name={}, new_conn_name={}, conn_id={}",
             request->old_conn_name(),
             request->new_conn_name(),
             response->conn_id());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::GetLink(
    grpc::ServerContext*, const ModbusRTUProto::GetLinkRequest* request, ModbusRTUProto::LinkInfo* response) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("ModbusRTU GetLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().GetLink(request->conn_name(), response);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 查询连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::ListLinks(
    grpc::ServerContext* context, const ModbusRTUProto::Empty*, ModbusRTUProto::ListLinksResponse* response) {
  auto status = readLinks(response, mskdsp::display::HasDisplayFlag(context, "x-msk-link-count-only"));
  if (status.ok() && context) mskdsp::display::PrepareResponse(context, *response, "ModbusRTU.ListLinks");
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::ListLinkChanges(
    grpc::ServerContext* context, const ModbusRTUProto::ListLinkChangesRequest* request,
    ModbusRTUProto::ListLinkChangesResponse* response) {
  if (!request || !response) return {grpc::StatusCode::INVALID_ARGUMENT, "连接增量请求或响应为空"};
  ModbusRTUProto::ListLinksResponse all;
  auto status = readLinks(&all);
  if (!status.ok()) return status;
  linkSnapshots_.Build(request->cursor(), all.links(), *response);
  // 快照游标只比较连接行，空增量也要传递本次读取时的恢复进度。
  if (all.has_restore_progress()) *response->mutable_restore_progress() = all.restore_progress();
  LOG_DEBUG("ModbusRTU 连接列表同步完成: 全量={}, 返回连接数={}, 删除数={}, 恢复中={}, 已处理={}, 总数={}",
            response->full(), response->links_size(), response->removed_conn_ids_size(),
            all.has_restore_progress(), all.restore_progress().processed(), all.restore_progress().total());
  if (context) mskdsp::display::PrepareResponse(context, *response, "ModbusRTU.ListLinkChanges");
  return grpc::Status::OK;
}

grpc::Status ModbusRTUGrpcServiceImpl::readLinks(ModbusRTUProto::ListLinksResponse* response, bool countOnly) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (response == nullptr) {
    LOG_ERROR("ModbusRTU ListLinks 响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
  }
  auto status = module_->linkManager().ListLinks(response, countOnly);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 获取连接列表失败: {}", status.error_message());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::DeleteLink(
    grpc::ServerContext*, const ModbusRTUProto::DeleteLinkRequest* request, ModbusRTUProto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("ModbusRTU DeleteLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = module_->linkManager().DeleteLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 删除连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("ModbusRTU 已删除连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::StartLink(
    grpc::ServerContext*, const ModbusRTUProto::StartLinkRequest* request, ModbusRTUProto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("ModbusRTU StartLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = module_->linkManager().StartLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 启动连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("ModbusRTU 已启动连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::StopLink(
    grpc::ServerContext*, const ModbusRTUProto::StopLinkRequest* request, ModbusRTUProto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("ModbusRTU StopLink 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = module_->linkManager().StopLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 停止连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("ModbusRTU 已停止连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::UpsertPointTable(
    grpc::ServerContext* context, const ModbusRTUProto::UpsertPointTableRequest* request, ModbusRTUProto::Empty*) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("ModbusRTU UpsertPointTable 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  std::string revision;
  auto status = module_->linkManager().UpsertPointTable(*request, &revision);
  if (status.ok() && context) context->AddInitialMetadata("x-msk-point-table-revision", revision);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 点表更新失败: conn_name={}, 点数={}, replace={}, 原因={}",
              request->conn_name(), request->points_size(), request->replace(), status.error_message());
  } else {
    LOG_INFO("ModbusRTU 点表更新成功: conn_name={}, 点数={}, replace={}",
             request->conn_name(), request->points_size(), request->replace());
  }
  return status;
}

grpc::Status ModbusRTUGrpcServiceImpl::GetPointTable(
    grpc::ServerContext* context, const ModbusRTUProto::GetPointTableRequest* request, ModbusRTUProto::PointTable* response) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("ModbusRTU GetPointTable 请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().GetPointTable(request->conn_name(), response, request->has_page() ? &request->page() : nullptr);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 查询点表失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else if (context) {
    mskdsp::display::PreparePointTableResponse(context, *response, "ModbusRTU.GetPointTable");
  }
  return status;
}

void ModbusRTUCommandExecutorServiceImpl::setModbusRTU(ModbusRTU* module) {
  module_ = module;
}

grpc::Status ModbusRTUCommandExecutorServiceImpl::ExecuteCommand(
    grpc::ServerContext*,
    const DataCenterProto::ExecuteCommandRequest* request,
    DataCenterProto::ExecuteCommandResponse* response) {
  if (module_ == nullptr) {
    LOG_ERROR("ModbusRTU 同步命令服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("ModbusRTU 同步命令请求/响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = module_->linkManager().ExecuteCommand(*request, response);
  if (!status.ok()) {
    LOG_ERROR("ModbusRTU 同步命令调用失败: dst_conn_name={}, dst_tag={}, 原因={}",
              request->dst().conn_name(),
              request->dst().tag(),
              status.error_message());
  }
  return status;
}
}  // namespace ModbusRTU
