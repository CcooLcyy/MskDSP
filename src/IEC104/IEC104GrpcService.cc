#include "IEC104GrpcService.h"

#include <chrono>
#include <functional>
#include <memory>
#include <new>

#include <grpcpp/support/sync_stream.h>

#include "DisplayTransport.hpp"
#include "Logger.h"
#include "IEC104.h"

namespace IEC104 {
namespace {
const char* roleToString(IEC104Proto::Role role) {
  switch (role) {
    case IEC104Proto::ROLE_SERVER:
      return "服务端";
    case IEC104Proto::ROLE_CLIENT:
      return "客户端";
    default:
      return "未指定";
  }
}

const char* stationRoleToString(IEC104Proto::StationRole role) {
  switch (role) {
    case IEC104Proto::STATION_ROLE_MASTER:
      return "主站";
    case IEC104Proto::STATION_ROLE_SLAVE:
      return "从站";
    default:
      return "未指定";
  }
}
}  // namespace

void IEC104GrpcServiceImpl::getIEC104(IEC104 *iec104) {
  iec104_ = iec104;
}

grpc::Status IEC104GrpcServiceImpl::SubscribeFrames(
    grpc::ServerContext *context, const IEC104Proto::SubscribeFramesRequest *request,
    grpc::ServerWriter<IEC104Proto::FrameEvent> *writer) {
  if (!iec104_) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (!context || !request || !writer) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "报文订阅请求或响应为空");
  }

  const auto& connName = request->conn_name();
  std::shared_ptr<FrameCapture> capture;
  auto status = iec104_->linkManager().GetFrameCapture(connName, capture);
  if (!status.ok()) {
    return status;
  }
  return streamFrames(context, writer, capture, connName, nullptr);
}

grpc::Status IEC104GrpcServiceImpl::SubscribeAllFrames(
    grpc::ServerContext *context, const IEC104Proto::SubscribeAllFramesRequest *request,
    grpc::ServerWriter<IEC104Proto::FrameEvent> *writer) {
  if (!iec104_) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (!context || !request || !writer) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "全连接报文订阅请求或响应为空");
  }
  return streamFrames(context, writer, iec104_->linkManager().AllFrameCapture(), "全部连接", request);
}

grpc::Status IEC104GrpcServiceImpl::streamFrames(
    grpc::ServerContext *context, grpc::ServerWriter<IEC104Proto::FrameEvent> *writer,
    const std::shared_ptr<FrameCapture>& capture, const std::string& connName,
    const IEC104Proto::SubscribeAllFramesRequest *all) {
  constexpr std::size_t kMaxSubscriptions = 4;
  {
    std::lock_guard lock(frameSubscriptionMutex_);
    if (frameSubscriptionsStopped_) {
      return grpc::Status(grpc::StatusCode::UNAVAILABLE, "IEC104 模块正在停止");
    }
    if (frameSubscriptions_.size() >= kMaxSubscriptions) {
      LOG_WARNING("IEC104 报文订阅已达并发上限: conn_name={}, 上限={}", connName, kMaxSubscriptions);
      return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "IEC104 报文订阅已达并发上限");
    }
    frameSubscriptions_.insert(context);
  }
  auto unregister = [this](grpc::ServerContext* streamContext) {
    std::lock_guard lock(frameSubscriptionMutex_);
    frameSubscriptions_.erase(streamContext);
  };
  const std::unique_ptr<grpc::ServerContext, decltype(unregister)> registration(context, unregister);

  std::unique_ptr<FrameCapture::Subscription> subscription;
  try {
    subscription = all ? capture->Subscribe(all->capture_id(), all->after_sequence()) : capture->Subscribe();
  } catch (const std::bad_alloc&) {
    LOG_ERROR("IEC104 监看缓冲分配失败: 连接={}", connName);
    return grpc::Status(grpc::StatusCode::RESOURCE_EXHAUSTED, "无法分配报文监看缓冲");
  }
  if (!subscription) {
    if (all) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "报文续传游标不在当前采集实例范围内");
    }
    return grpc::Status(grpc::StatusCode::NOT_FOUND, "报文订阅对应的连接已删除或改名");
  }

  const auto ready = subscription->Ready();
  LOG_INFO("IEC104 报文订阅已建立: 连接={}, 采集实例={}, 起始游标={}", connName, ready.capture_id(), ready.sequence());
  const auto cancelled = [context] { return context->IsCancelled(); };

  if (writer->Write(ready)) {
    using Clock = std::chrono::steady_clock;
    Clock::time_point nextHeartbeat;
    const std::function<bool()> stopWaiting = [&] {
      return cancelled() || (all && Clock::now() >= nextHeartbeat);
    };
    while (!cancelled()) {
      if (all) {
        nextHeartbeat = Clock::now() + std::chrono::seconds(3);
      }
      auto event = subscription->Read(stopWaiting);
      if (!event) {
        if (!all || cancelled() || Clock::now() < nextHeartbeat) {
          break;
        }
        // 仅在全量监看流空闲时发心跳，不写采集环、不消耗序号。
        event.emplace();
        event->set_kind(IEC104Proto::FRAME_EVENT_KIND_HEARTBEAT);
        event->set_timestamp_ms(FrameCapture::TimestampMs());
      }
      if (!writer->Write(*event)) {
        break;
      }
    }
  }
  LOG_INFO("IEC104 报文订阅已结束: conn_name={}", connName);
  return cancelled() ? grpc::Status(grpc::StatusCode::CANCELLED, "IEC104 报文订阅已取消") : grpc::Status::OK;
}

void IEC104GrpcServiceImpl::StopFrameSubscriptions() {
  std::lock_guard lock(frameSubscriptionMutex_);
  if (frameSubscriptionsStopped_) {
    return;
  }
  frameSubscriptionsStopped_ = true;
  LOG_INFO("IEC104 正在结束报文订阅: 订阅数={}", frameSubscriptions_.size());
  for (auto* context : frameSubscriptions_) {
    // 取消流控阻塞中的写请求，空闲流在下次队列检查时退出。
    context->TryCancel();
  }
}

grpc::Status IEC104GrpcServiceImpl::UpsertLink(
    grpc::ServerContext *, const IEC104Proto::UpsertLinkRequest *request, IEC104Proto::LinkInfo *response) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("IEC104 更新连接请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().UpsertLink(*request, response);
  const auto &config = status.ok() ? response->config() : request->config();
  if (!status.ok()) {
    LOG_ERROR("IEC104 配置连接失败: conn_name={}, 传输角色={}, 站点角色={}, 原因={}",
              config.conn_name(),
              roleToString(config.role()),
              stationRoleToString(config.station_role()),
              status.error_message());
  } else {
    LOG_INFO("IEC104 已配置连接: conn_name={}, 传输角色={}, 站点角色={}, conn_id={}",
             config.conn_name(),
             roleToString(config.role()),
             stationRoleToString(config.station_role()),
             response->conn_id());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::SetCommunicationMode(
    grpc::ServerContext *, const IEC104Proto::SetCommunicationModeRequest *request, IEC104Proto::LinkInfo *response) {
  if (!iec104_) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (!request || !response) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "通信模式切换请求或响应为空");
  }
  const auto status = iec104_->linkManager().SetCommunicationMode(*request, response);
  if (!status.ok()) {
    LOG_ERROR("IEC104 人工切换通信模式失败: conn_name={}, conn_id={}, 原因={}",
              request->conn_name(), request->conn_id(), status.error_message());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::RenameLink(
    grpc::ServerContext *, const IEC104Proto::RenameLinkRequest *request, IEC104Proto::LinkInfo *response) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("IEC104 改名连接请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().RenameLink(request->old_conn_name(), request->new_conn_name(), response);
  if (!status.ok()) {
    LOG_ERROR("IEC104 改名连接失败: old_conn_name={}, new_conn_name={}, 原因={}",
              request->old_conn_name(),
              request->new_conn_name(),
              status.error_message());
  } else {
    LOG_INFO("IEC104 已改名连接: old_conn_name={}, new_conn_name={}, conn_id={}",
             request->old_conn_name(),
             request->new_conn_name(),
             response->conn_id());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::GetLink(
    grpc::ServerContext *, const IEC104Proto::GetLinkRequest *request, IEC104Proto::LinkInfo *response) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("IEC104 查询连接请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().GetLink(request->conn_name(), response);
  if (!status.ok()) {
    LOG_ERROR("IEC104 查询连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::ListLinks(
    grpc::ServerContext *context, const IEC104Proto::Empty *, IEC104Proto::ListLinksResponse *response) {
  auto status = readLinks(response, mskdsp::display::HasDisplayFlag(context, "x-msk-link-count-only"));
  if (status.ok() && context) mskdsp::display::PrepareResponse(context, *response, "IEC104.ListLinks");
  return status;
}

grpc::Status IEC104GrpcServiceImpl::ListLinkChanges(
    grpc::ServerContext *context, const IEC104Proto::ListLinkChangesRequest *request,
    IEC104Proto::ListLinkChangesResponse *response) {
  if (!request || !response) return {grpc::StatusCode::INVALID_ARGUMENT, "连接增量请求或响应为空"};
  IEC104Proto::ListLinksResponse all;
  auto status = readLinks(&all);
  if (!status.ok()) return status;
  linkSnapshots_.Build(request->cursor(), all.links(), *response);
  LOG_DEBUG("IEC104 连接列表同步完成: 全量={}, 返回连接数={}, 删除数={}",
            response->full(), response->links_size(), response->removed_conn_ids_size());
  if (context) mskdsp::display::PrepareResponse(context, *response, "IEC104.ListLinkChanges");
  return grpc::Status::OK;
}

grpc::Status IEC104GrpcServiceImpl::readLinks(IEC104Proto::ListLinksResponse *response, bool countOnly) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (response == nullptr) {
    LOG_ERROR("IEC104 连接列表响应为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应为空");
  }
  auto status = iec104_->linkManager().ListLinks(response, countOnly);
  if (!status.ok()) {
    LOG_ERROR("IEC104 获取连接列表失败: {}", status.error_message());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::DeleteLink(grpc::ServerContext *, const IEC104Proto::DeleteLinkRequest *request, IEC104Proto::Empty *) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("IEC104 删除连接请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = iec104_->linkManager().DeleteLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("IEC104 删除连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("IEC104 已删除连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::StartLink(grpc::ServerContext *, const IEC104Proto::StartLinkRequest *request, IEC104Proto::Empty *) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("IEC104 启动连接请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = iec104_->linkManager().StartLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("IEC104 启动连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("IEC104 已启动连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::StopLink(grpc::ServerContext *, const IEC104Proto::StopLinkRequest *request, IEC104Proto::Empty *) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("IEC104 停止连接请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = iec104_->linkManager().StopLink(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("IEC104 停止连接失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("IEC104 已停止连接: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::UpsertPointTable(
    grpc::ServerContext *context, const IEC104Proto::UpsertPointTableRequest *request, IEC104Proto::Empty *) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("IEC104 点表更新请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  std::string revision;
  auto status = iec104_->linkManager().UpsertPointTable(*request, &revision);
  if (status.ok() && context) context->AddInitialMetadata("x-msk-point-table-revision", revision);
  if (!status.ok()) {
    LOG_ERROR("IEC104 点表更新失败: conn_name={}, 点数={}, replace={}, 原因={}",
              request->conn_name(), request->points_size(), request->replace(), status.error_message());
  } else {
    LOG_INFO("IEC104 点表更新成功: conn_name={}, 点数={}, replace={}",
             request->conn_name(), request->points_size(), request->replace());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::GetPointTable(
    grpc::ServerContext *context, const IEC104Proto::GetPointTableRequest *request, IEC104Proto::PointTable *response) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("IEC104 点表查询请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().GetPointTable(request->conn_name(), response, request->has_page() ? &request->page() : nullptr);
  if (!status.ok()) {
    LOG_ERROR("IEC104 查询点表失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else if (context) {
    mskdsp::display::PreparePointTableResponse(context, *response, "IEC104.GetPointTable");
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::QuerySoe(
    grpc::ServerContext *context, const IEC104Proto::QuerySoeRequest *request, IEC104Proto::QuerySoeResponse *response) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    LOG_ERROR("IEC104 SOE 查询请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().QuerySoe(*request, response);
  if (!status.ok()) {
    LOG_ERROR("IEC104 查询 SOE 历史失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    mskdsp::display::PrepareResponse(context, *response, "IEC104.QuerySoe", mskdsp::display::kPointTableLimit);
    LOG_DEBUG("IEC104 查询 SOE 历史成功: conn_name={}, 返回条数={}, 总条数={}, 未确认条数={}",
              request->conn_name(),
              response->events_size(),
              response->total_count(),
              response->unacknowledged_count());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::SendTimeSync(
    grpc::ServerContext *, const IEC104Proto::SendTimeSyncRequest *request, IEC104Proto::Empty *) {
  if (iec104_ == nullptr) {
    LOG_ERROR("IEC104 服务未就绪");
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    LOG_ERROR("IEC104 对时请求为空");
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = iec104_->linkManager().SendTimeSync(request->conn_name(), request->ts_ms());
  if (!status.ok()) {
    LOG_ERROR("IEC104 对时发送失败: conn_name={}, ts_ms={}, 原因={}",
              request->conn_name(),
              request->ts_ms(),
              status.error_message());
  } else {
    LOG_INFO("IEC104 已触发对时发送: conn_name={}, ts_ms={}", request->conn_name(), request->ts_ms());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::GenerateSimulationValues(
    grpc::ServerContext *, const IEC104Proto::SimulationRequest *request, IEC104Proto::SimulationSnapshot *response) {
  if (iec104_ == nullptr) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().GenerateSimulationValues(*request, response);
  if (!status.ok()) {
    LOG_ERROR("IEC104 生成模拟值失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("IEC104 生成模拟值成功: conn_name={}, 点数={}", request->conn_name(), response->points_size());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::SetSimulationValues(
    grpc::ServerContext *, const IEC104Proto::SetSimulationValuesRequest *request, IEC104Proto::SimulationSnapshot *response) {
  if (iec104_ == nullptr) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().SetSimulationValues(*request, response);
  if (!status.ok()) {
    LOG_ERROR("IEC104 手动设置临时模拟值失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("IEC104 手动设置临时模拟值成功: conn_name={}, 点数={}", request->conn_name(), response->points_size());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::GetSimulationSnapshot(
    grpc::ServerContext *context, const IEC104Proto::SimulationRequest *request, IEC104Proto::SimulationSnapshot *response) {
  if (iec104_ == nullptr) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr || response == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().GetSimulationSnapshot(request->conn_name(), response,
      request->has_selection() ? &request->selection() : nullptr);
  if (status.ok()) {
    mskdsp::display::PrepareResponse(context, *response, "IEC104.GetSimulationSnapshot", mskdsp::display::kPointTableLimit);
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::ApplySimulationValues(
    grpc::ServerContext *, const IEC104Proto::SimulationRequest *request, IEC104Proto::Empty *) {
  if (iec104_ == nullptr) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = iec104_->linkManager().ApplySimulationValues(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("IEC104 应用模拟值失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("IEC104 已应用模拟值: conn_name={}", request->conn_name());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::ClearSimulationValues(
    grpc::ServerContext *, const IEC104Proto::SimulationRequest *request, IEC104Proto::Empty *) {
  if (iec104_ == nullptr) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (request == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求为空");
  }
  auto status = iec104_->linkManager().ClearSimulationValues(request->conn_name());
  if (!status.ok()) {
    LOG_ERROR("IEC104 清除模拟值失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  } else {
    LOG_INFO("IEC104 已清除模拟值: conn_name={}", request->conn_name());
  }
  return status;
}
grpc::Status IEC104GrpcServiceImpl::SetSimulationPeriodicReport(
    grpc::ServerContext *, const IEC104Proto::SimulationPeriodicReportRequest *request, IEC104Proto::SimulationPeriodicStatus *response) {
  if (!iec104_) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (!request || !response) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  auto status = iec104_->linkManager().SetSimulationPeriodicReport(*request, response);
  if (!status.ok()) {
    LOG_ERROR("IEC104 设置模拟周期上报失败: conn_name={}, 原因={}", request->conn_name(), status.error_message());
  }
  return status;
}

grpc::Status IEC104GrpcServiceImpl::GetSimulationPeriodicStatus(
    grpc::ServerContext *, const IEC104Proto::SimulationRequest *request, IEC104Proto::SimulationPeriodicStatus *response) {
  if (!iec104_) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "模块未就绪");
  }
  if (!request || !response) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "请求/响应为空");
  }
  return iec104_->linkManager().GetSimulationPeriodicStatus(request->conn_name(), response);
}

}  // namespace IEC104
