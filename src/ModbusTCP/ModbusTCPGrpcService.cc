#include "ModbusTCPGrpcService.h"
#include "DisplayTransport.hpp"
#include "Logger.h"
namespace ModbusTCP {
grpc::Status GrpcService::UpsertLink(grpc::ServerContext*, const ModbusTCPProto::UpsertLinkRequest* r, ModbusTCPProto::LinkInfo* o){ if(!module_||!r||!o)return {grpc::StatusCode::INVALID_ARGUMENT,"请求/模块为空"}; LOG_INFO("收到 ModbusTCP UpsertLink 请求: conn_name={}", r->config().conn_name()); auto s = module_->linkManager().UpsertLink(*r,o); LOG_INFO("ModbusTCP UpsertLink 响应: conn_name={}, ok={}, reason={}", r->config().conn_name(), s.ok(), s.ok()?"":s.error_message()); return s; }
grpc::Status GrpcService::RenameLink(grpc::ServerContext*, const ModbusTCPProto::RenameLinkRequest* r, ModbusTCPProto::LinkInfo* o){ if(!module_||!r||!o)return {grpc::StatusCode::INVALID_ARGUMENT,"请求/模块为空"}; return module_->linkManager().RenameLink(*r,o); }
grpc::Status GrpcService::GetLink(grpc::ServerContext*, const ModbusTCPProto::GetLinkRequest* r, ModbusTCPProto::LinkInfo* o){ if(!module_||!r||!o)return {grpc::StatusCode::INVALID_ARGUMENT,"请求/模块为空"}; return module_->linkManager().GetLink(r->conn_name(),o); }
grpc::Status GrpcService::ListLinks(
    grpc::ServerContext* context, const ModbusTCPProto::Empty*, ModbusTCPProto::ListLinksResponse* response) {
  auto status = readLinks(response, mskdsp::display::HasDisplayFlag(context, "x-msk-link-count-only"));
  if (status.ok() && context) mskdsp::display::PrepareResponse(context, *response, "ModbusTCP.ListLinks");
  return status;
}

grpc::Status GrpcService::ListLinkChanges(
    grpc::ServerContext* context, const ModbusTCPProto::ListLinkChangesRequest* request,
    ModbusTCPProto::ListLinkChangesResponse* response) {
  if (!request || !response) return {grpc::StatusCode::INVALID_ARGUMENT, "连接增量请求或响应为空"};
  ModbusTCPProto::ListLinksResponse all;
  auto status = readLinks(&all);
  if (!status.ok()) return status;
  linkSnapshots_.Build(request->cursor(), all.links(), *response);
  LOG_DEBUG("ModbusTCP 连接列表同步完成: 全量={}, 返回连接数={}, 删除数={}",
            response->full(), response->links_size(), response->removed_conn_ids_size());
  if (context) mskdsp::display::PrepareResponse(context, *response, "ModbusTCP.ListLinkChanges");
  return grpc::Status::OK;
}

grpc::Status GrpcService::readLinks(ModbusTCPProto::ListLinksResponse* response, bool countOnly) {
  if (!module_ || !response) return {grpc::StatusCode::INVALID_ARGUMENT, "模块/响应为空"};
  return module_->linkManager().ListLinks(response, countOnly);
}
grpc::Status GrpcService::DeleteLink(grpc::ServerContext*, const ModbusTCPProto::DeleteLinkRequest* r, ModbusTCPProto::Empty*){ if(!module_||!r)return {grpc::StatusCode::INVALID_ARGUMENT,"请求为空"}; return module_->linkManager().DeleteLink(r->conn_name()); }
grpc::Status GrpcService::StartLink(grpc::ServerContext*, const ModbusTCPProto::StartLinkRequest* r, ModbusTCPProto::Empty*){ if(!module_||!r)return {grpc::StatusCode::INVALID_ARGUMENT,"请求为空"}; return module_->linkManager().StartLink(r->conn_name()); }
grpc::Status GrpcService::StopLink(grpc::ServerContext*, const ModbusTCPProto::StopLinkRequest* r, ModbusTCPProto::Empty*){ if(!module_||!r)return {grpc::StatusCode::INVALID_ARGUMENT,"请求为空"}; return module_->linkManager().StopLink(r->conn_name()); }
grpc::Status GrpcService::UpsertPointTable(grpc::ServerContext* context, const ModbusTCPProto::UpsertPointTableRequest* request,
                                           ModbusTCPProto::Empty*) {
  if (!module_ || !request) return {grpc::StatusCode::INVALID_ARGUMENT, "请求为空"};
  std::string revision;
  auto status = module_->linkManager().UpsertPointTable(*request, &revision);
  if (status.ok() && context) context->AddInitialMetadata("x-msk-point-table-revision", revision);
  return status;
}
grpc::Status GrpcService::GetPointTable(grpc::ServerContext* context, const ModbusTCPProto::GetPointTableRequest* request,
                                        ModbusTCPProto::PointTable* response) {
  if (!module_ || !request || !response) return {grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空"};
  auto status = module_->linkManager().GetPointTable(request->conn_name(), response, request->has_page() ? &request->page() : nullptr);
  if (status.ok() && context) {
    mskdsp::display::PreparePointTableResponse(context, *response, "ModbusTCP.GetPointTable");
  }
  return status;
}
grpc::Status CommandService::ExecuteCommand(grpc::ServerContext*, const DataCenterProto::ExecuteCommandRequest* r, DataCenterProto::ExecuteCommandResponse* o){ if(!module_||!r||!o)return {grpc::StatusCode::INVALID_ARGUMENT,"请求/响应为空"}; LOG_INFO("收到 ModbusTCP 同步命令请求: conn_name={}, conn_id={}, tag={}, request_id={}", r->dst().conn_name(), r->dst().conn_id(), r->dst().tag(), r->request_id()); auto s = module_->linkManager().ExecuteCommand(*r,o); LOG_INFO("ModbusTCP 同步命令响应: status={}, ok={}, reason={}", static_cast<int>(o->status()), s.ok(), s.ok()?o->reason():s.error_message()); return s; }
}
