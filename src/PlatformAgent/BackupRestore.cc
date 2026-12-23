#include "BackupRelay.h"

#include <algorithm>
#include <utility>

#include "BackupInternal.h"
#include "Logger.h"

namespace mskdsp::backup {
namespace {
bool SameSelection(const rpc::RestoreSelection &a, const rpc::RestoreSelection &b) {
  return a.source_device_id() == b.source_device_id() && a.target_device_id() == b.target_device_id() &&
         a.snapshot_id() == b.snapshot_id() && a.current_sha256() == b.current_sha256() &&
         a.request_id() == b.request_id();
}
// 平台管理隧道的设备侧连接只拨 127.0.0.1。只有可明确识别的非回环直连才能恢复网络。
bool LocalTunnel(const grpc::ServerContext &ctx) {
  const auto peer = ctx.peer();
  return !peer.starts_with("ipv4:") || peer.starts_with("ipv4:127.");
}
grpc::Status Expired() {
  return {grpc::StatusCode::FAILED_PRECONDITION, "恢复预演已失效，请重新核对目标并预演"};
}
}  // namespace

bool BackupRelay::ValidChallenge(const BackupIdentity &identity) const {
  return preview_ && std::chrono::steady_clock::now() < preview_->expires &&
         preview_->identity.device_id == identity.device_id && preview_->identity.token == identity.token;
}

void BackupRelay::ExpirePreview() {
  std::unique_lock lock(work_, std::try_to_lock);
  if (lock.owns_lock() && preview_ && !ValidChallenge(readIdentity_())) preview_.reset();
}

grpc::Status BackupRelay::PreviewRestore(grpc::ServerContext *context, grpc::ServerReader<rpc::BackupFrame> *reader,
                                          rpc::RestorePreview *result) try {
  std::unique_lock lock(work_, std::try_to_lock);
  if (!lock.owns_lock()) return Busy();
  const auto identity = readIdentity_();
  auto status = Check(identity, {});
  if (!status.ok()) return status;
  if (!ValidChallenge(identity) || preview_->details.has_selection()) return Expired();
  rpc::BackupHeader header;
  std::string payload;
  TransferDeadline deadline(context);
  status = ReadRestore(identity, [&](rpc::BackupFrame *frame) {
    return !context->IsCancelled() && reader->Read(frame);
  }, &header, &payload);
  if (!status.ok() || context->IsCancelled()) {
    LOG_WARNING("设备恢复预演密文未通过校验或传输中断，设备={}", identity.device_id);
    return status.ok() ? grpc::Status(grpc::StatusCode::CANCELLED, "恢复预演已取消") : status;
  }
  const auto &selection = header.restore();
  if (!ValidChallenge(identity) || selection.request_id() != preview_->requestId ||
      selection.current_sha256() != preview_->currentDigest ||
      selection.source_device_id().empty() || selection.source_device_id().size() > 128 ||
      !HexId(selection.snapshot_id())) return Expired();
  if (!IsCurrent(identity)) return Changed();
  auto access = lockAccess_();
  if (!access.owns_lock()) return Busy();
  RestorePlan plan;
  status = store_.ForDevice(identity.device_id, identity.token).Preview(payload, &plan);
  if (!status.ok()) return status;
  if (plan.current_sha256 != selection.current_sha256() || !IsCurrent(identity)) return Changed();
  if (plan.changes.size() > 128 || std::any_of(plan.changes.begin(), plan.changes.end(),
                                               [](const auto &change) { return change.size() > 256; }))
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, "配置预演差异超出显示范围"};
  *result->mutable_selection() = selection;
  result->set_source_sn(header.source_sn());
  result->set_target_sn(header.target_sn());
  result->set_network_changed(plan.network_changed);
  for (const auto &change : plan.changes) result->add_changes(change);
  preview_->details = *result;
  preview_->payload = std::move(payload);
  preview_->loopback = LocalTunnel(*context);
  LOG_INFO("收到加密恢复包并完成预演，目标={}，差异项={}，网络变化={}",
           identity.device_id, result->changes_size(), result->network_changed());
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("设备恢复预演异常，未安排写入");
  return {grpc::StatusCode::INTERNAL, "设备恢复预演失败"};
}

grpc::Status BackupRelay::ApplyRestore(grpc::ServerContext *context, const rpc::RestorePermit *permit,
                                        rpc::RestoreResult *result) try {
  std::unique_lock lock(work_, std::try_to_lock);
  if (!lock.owns_lock()) return Busy();
  const auto identity = readIdentity_();
  auto status = Check(identity, {});
  if (!status.ok()) return status;
  if (!ValidChallenge(identity) || !preview_->details.has_selection()) return Expired();
  rpc::RestoreConfirmation confirmed;
  status = VerifyPermit(identity, *permit, &confirmed);
  if (!status.ok()) return status;
  const auto &details = preview_->details;
  const auto &selected = confirmed.selection();
  if (!SameSelection(details.selection(), selected) ||
      details.source_sn() != confirmed.source_sn() || details.target_sn() != confirmed.target_sn())
    return {grpc::StatusCode::PERMISSION_DENIED, "恢复许可与本机预演不一致"};
  if (selected.source_device_id() != selected.target_device_id() && !confirmed.confirm_replacement())
    return {grpc::StatusCode::FAILED_PRECONDITION, "换机恢复需要再次确认新旧设备编号"};
  if (confirmed.include_network() && (preview_->loopback || LocalTunnel(*context)))
    return {grpc::StatusCode::PERMISSION_DENIED, "远程恢复必须保留目标设备的网络设置"};

  auto access = lockAccess_();
  if (!access.owns_lock()) return Busy();
  if (context->IsCancelled() || !IsCurrent(identity) || !ValidChallenge(identity)) return Expired();
  // 先消费挑战。暂存失败或回执丢失都不能重用原许可，结果由请求编号查询。
  auto pending = std::move(*preview_);
  preview_.reset();
  result->set_device_id(identity.device_id);
  result->set_request_id(selected.request_id());
  result->set_state("pending");
  result->set_message("已登记恢复任务，下位机将停止业务模块并重启应用进程");
  bool published = false;
  status = store_.ForDevice(identity.device_id, identity.token)
               .StageRestore(pending.payload, selected.current_sha256(), confirmed.include_network(),
                             selected.request_id(), &published);
  if (!status.ok() && !published) return status;
  restarting_.store(true);
  restart_();
  if (!status.ok()) {
    LOG_ERROR("恢复任务文件已替换，但未能确认目录同步，重启后按原任务编号核实");
    return {grpc::StatusCode::UNKNOWN, "恢复任务持久性未确认，请按原编号查询"};
  }
  LOG_INFO("恢复许可已核验并暂存，目标设备={}，换机={}，覆盖网络={}", identity.device_id,
           selected.source_device_id() != identity.device_id, confirmed.include_network());
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("恢复请求处理异常，请按原任务编号查询结果");
  return {grpc::StatusCode::INTERNAL, "恢复结果暂不确定，请查询原任务"};
}

grpc::Status BackupRelay::GetRestoreResult(grpc::ServerContext *, const rpc::RestoreLookup *lookup,
                                            rpc::RestoreResult *result) try {
  if (!HexId(lookup->request_id()) || lookup->device_id().empty())
    return {grpc::StatusCode::INVALID_ARGUMENT, "恢复请求编号或设备身份无效"};
  std::unique_lock lock(work_, std::try_to_lock);
  if (!lock.owns_lock()) return Busy();
  auto access = lockAccess_();
  if (!access.owns_lock()) return Busy();
  const auto identity = readIdentity_();
  if (lookup->device_id() != identity.device_id || identity.token.empty()) return Changed();
  auto status = store_.ForDevice(identity.device_id, identity.token)
                    .RestoreResult(lookup->request_id(), result->mutable_state(), result->mutable_message());
  if (!status.ok()) return status;
  result->set_request_id(lookup->request_id());
  result->set_device_id(identity.device_id);
  LOG_DEBUG("收到恢复结果查询，目标设备={}，状态={}", identity.device_id, result->state());
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("设备恢复结果查询异常");
  return {grpc::StatusCode::INTERNAL, "设备恢复结果查询失败"};
}
}  // namespace mskdsp::backup
