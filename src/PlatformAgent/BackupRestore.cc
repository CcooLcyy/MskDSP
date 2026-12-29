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
         a.request_id() == b.request_id() &&
         a.has_scope_mask() == b.has_scope_mask() && a.scope_mask() == b.scope_mask();
}
RestoreScope SelectionScope(const rpc::RestoreSelection &selection, bool legacyDispatch = false) {
  return selection.has_scope_mask() ? RestoreScope::Selected(selection.scope_mask()) : RestoreScope::Legacy(legacyDispatch);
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
  if (waiting_.load() != 0) return;
  std::unique_lock lock(work_, std::try_to_lock);
  if (!lock.owns_lock() || !preview_ || ValidChallenge(readIdentity_())) return;
  std::unique_lock changing(confirming_, std::try_to_lock);
  if (changing.owns_lock()) preview_.reset();
}

grpc::Status BackupRelay::PreviewRestore(grpc::ServerContext *context, grpc::ServerReader<rpc::BackupFrame> *reader,
                                          rpc::RestorePreview *result) try {
  RpcWait wait(context, waiting_, restarting_);
  std::unique_lock stream(incoming_, std::defer_lock);
  auto status = wait.Acquire(stream, "预演接收通道");
  if (!status.ok()) return status;
  std::unique_lock lock(work_, std::defer_lock);
  status = wait.Acquire(lock, "预演接收工作锁");
  if (!status.ok()) return status;
  const auto identity = readIdentity_();
  status = Check(identity, {}, &wait);
  if (!status.ok()) return Rejected("预演身份和启动状态校验", {}, status);
  if (!ValidChallenge(identity) || preview_->details.has_selection())
    return Rejected("预演挑战无效或已经使用", {}, Expired());
  const auto id = preview_->requestId;
  lock.unlock();
  LOG_INFO("设备收到恢复预演请求，开始接收密文，请求={}", RequestTag(id));
  rpc::BackupHeader header;
  std::string payload;
  TransferDeadline deadline(context);
  status = ReadRestore(identity, [&](rpc::BackupFrame *frame) {
    return !context->IsCancelled() && reader->Read(frame);
  }, &header, &payload);
  if (context->IsCancelled()) return Rejected("预演传输取消", id, Cancelled());
  if (!status.ok()) return Rejected("预演分块和密文校验", id, status);
  LOG_INFO("恢复预演密文校验通过，请求={}，配置字节={}", RequestTag(id), payload.size());
  status = wait.Acquire(lock, "预演校验工作锁", id);
  if (!status.ok()) return status;
  const auto &selection = header.restore();
  if (!ValidChallenge(identity) || preview_->details.has_selection() || preview_->requestId != id ||
      selection.request_id() != id ||
      selection.current_sha256() != preview_->currentDigest ||
      selection.source_device_id().empty() || selection.source_device_id().size() > 128 ||
      !HexId(selection.snapshot_id())) return Rejected("预演请求或目标摘要已失效", id, Expired());
  auto access = lockAccess_();
  status = wait.Acquire(access, "预演接入锁", id);
  if (!status.ok()) return status;
  if (!IsCurrent(identity)) return Rejected("预演目标身份已变化", id, Changed());
  if (!ValidChallenge(identity)) return Rejected("预演挑战过期", id, Expired());
  RestorePlan plan;
  const auto scope = SelectionScope(selection);
  status = store_.ForDevice(identity.device_id, identity.token).Preview(payload, &plan, scope);
  if (!status.ok()) {
    // 只将面向运维人员的引用冲突交给上位机。其他内部错误和长文本沿用原有分类提示。
    const auto &message = status.error_message();
    if (scope.detailed() && status.error_code() == grpc::StatusCode::FAILED_PRECONDITION &&
        message.starts_with("恢复冲突：") && message.size() <= 1024 &&
        std::none_of(message.begin(), message.end(), [](unsigned char c) { return c < 32 || c == 127; })) {
      context->AddTrailingMetadata("x-mskdsp-restore-conflict-bin", message);
      return Rejected("预演业务引用校验", id, status);
    }
    return Rejected("预演本机配置校验", id, status);
  }
  if (plan.accepted_scope_mask != selection.scope_mask() || plan.schema_version != header.schema_version() ||
      plan.address_state != header.address_state() ||
      plan.device_state != header.device_state())
    return Rejected("预演采集状态校验", id, {grpc::StatusCode::DATA_LOSS, "预演头与快照采集状态不一致"});
  if (context->IsCancelled()) return Rejected("预演结果已取消", id, Cancelled());
  if (!ValidChallenge(identity)) return Rejected("预演挑战过期", id, Expired());
  if (plan.current_sha256 != selection.current_sha256() || !IsCurrent(identity))
    return Rejected("预演目标配置已变化", id, Changed());
  const auto tooLong = [](const auto &change) { return change.size() > 256; };
  if (plan.changes.size() + plan.dispatch_changes.size() > 128 ||
      std::any_of(plan.changes.begin(), plan.changes.end(), tooLong) ||
      std::any_of(plan.dispatch_changes.begin(), plan.dispatch_changes.end(), tooLong))
    return Rejected("预演结果超限", id, {grpc::StatusCode::RESOURCE_EXHAUSTED, "配置预演差异超出显示范围"});
  *result->mutable_selection() = selection;
  result->set_source_sn(header.source_sn());
  result->set_target_sn(header.target_sn());
  result->set_network_changed(plan.network_changed);
  result->set_accepted_scope_mask(plan.accepted_scope_mask);
  result->set_address_state(plan.address_state);
  result->set_device_state(plan.device_state);
  for (const auto &change : plan.changes) result->add_changes(change);
  for (const auto &change : plan.dispatch_changes) result->add_dispatch_changes(change);
  std::unique_lock changing(confirming_, std::try_to_lock);
  if (!changing.owns_lock()) return Rejected("恢复确认进行中，未替换预演结果", id, InProgress());
  preview_->details = *result;
  preview_->payload = std::move(payload);
  LOG_INFO("收到加密恢复包并完成预演，请求={}，范围={}，业务变化={}，专网变化={}，网络变化={}",
           RequestTag(id), result->accepted_scope_mask(), result->changes_size(),
           result->dispatch_changes_size(), result->network_changed());
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("设备恢复预演异常，未安排写入");
  return {grpc::StatusCode::INTERNAL, "设备恢复预演失败"};
}

grpc::Status BackupRelay::ApplyRestore(grpc::ServerContext *context, const rpc::RestorePermit *permit,
                                        rpc::RestoreResult *result) try {
  RpcWait wait(context, waiting_, restarting_);
  const auto identity = readIdentity_();
  if (identity.device_id.empty() || identity.token.empty())
    return Rejected("恢复确认未配置接入身份", {}, Changed());
  rpc::RestoreConfirmation confirmed;
  auto status = VerifyPermit(identity, *permit, &confirmed);
  if (!status.ok()) return Rejected("恢复确认许可验证", {}, status);
  const auto &selected = confirmed.selection();
  const auto &id = selected.request_id();
  LOG_INFO("设备收到恢复确认，许可验证通过，请求={}", RequestTag(id));
  std::unique_lock applying(confirming_, std::try_to_lock);
  if (!applying.owns_lock()) return Rejected("其他恢复确认进行中", id, InProgress());
  if (restarting_.load()) return Rejected("恢复任务已冻结接入", id, InProgress());
  // 先排除已消费、已失效或不匹配的许可，以免等待无关的本机快照时返回误导性的忙碌。
  if (!ValidChallenge(identity) || !preview_->details.has_selection())
    return Rejected("恢复确认预演已过期或失效", id, Expired());
  const auto &details = preview_->details;
  const auto scope = SelectionScope(selected, confirmed.include_dispatch());
  if (!scope.valid() || !SameSelection(details.selection(), selected) ||
      details.accepted_scope_mask() != selected.scope_mask() ||
      details.source_sn() != confirmed.source_sn() || details.target_sn() != confirmed.target_sn())
    return Rejected("恢复许可与本机预演比对", id, {grpc::StatusCode::PERMISSION_DENIED, "恢复许可与本机预演不一致"});
  if (selected.source_device_id() != selected.target_device_id() && !confirmed.confirm_replacement())
    return Rejected("未确认换机", id, {grpc::StatusCode::FAILED_PRECONDITION, "换机恢复需要再次确认新旧设备编号"});
  if (confirmed.include_network())
    return Rejected("旧网络选项", id, {grpc::StatusCode::PERMISSION_DENIED, "已停用旧网络覆盖，请升级上位机"});
  if (scope.mask && (scope.dispatch() != confirmed.include_dispatch() || scope.vertical() != confirmed.include_vertical()))
    return Rejected("恢复许可的范围与确认选项冲突", id,
                    {grpc::StatusCode::PERMISSION_DENIED, "确认选项与预演范围不同，请重新预演"});
  if ((confirmed.include_dispatch() && details.address_state() != "ready" && details.address_state() != "missing") ||
      (confirmed.include_vertical() && details.device_state() != "ready"))
    return Rejected("扩展恢复范围", id, {grpc::StatusCode::FAILED_PRECONDITION, "所选专网或纵密配置未完成采集"});

  std::unique_lock lock(work_, std::defer_lock);
  status = wait.Acquire(lock, "恢复确认工作锁", id);
  if (!status.ok()) return status;
  auto access = lockAccess_();
  status = wait.Acquire(access, "恢复确认接入锁", id);
  if (!status.ok()) return status;
  if (!IsCurrent(identity)) return Rejected("恢复确认目标身份或启动状态已变化", id, Changed());
  if (!ValidChallenge(identity)) return Rejected("恢复确认预演过期", id, Expired());
  if (context->IsCancelled()) return Rejected("恢复确认取消", id, Cancelled());
  // 先消费挑战。暂存失败或回执丢失都不能重用原许可，结果由请求编号查询。
  auto pending = std::move(*preview_);
  preview_.reset();
  LOG_INFO("设备已消费恢复许可，开始复核并登记，请求={}，范围={}", RequestTag(id), selected.scope_mask());
  result->set_device_id(identity.device_id);
  result->set_request_id(selected.request_id());
  result->set_scope_mask(selected.scope_mask());
  bool published = false;
  status = store_.ForDevice(identity.device_id, identity.token)
               .StageRestore(pending.payload, selected.current_sha256(), scope, selected.request_id(), &published);
  if (!status.ok() && !published)
    return Rejected(status.error_code() == grpc::StatusCode::ABORTED ? "恢复确认目标配置已变化" : "恢复登记",
                    id, status);
  if (scope.verticalOnly()) {
    // 即使回执替换后的目录同步不确定，也不能把仅纵密授权当作下位机配置任务。
    if (!status.ok()) {
      LOG_ERROR("仅纵密授权回执持久性未确认，未安排重启，请按原编号核对，请求={}", RequestTag(id));
      return {grpc::StatusCode::UNKNOWN, "纵密授权回执未确认，请按原编号查询"};
    }
    result->set_state("authorized");
    result->set_message("已确认纵密授权，下位机配置未改动，装置写入结果请单独核对。");
    LOG_INFO("仅纵密授权已登记，无需重启下位机应用，请求={}", RequestTag(id));
    return grpc::Status::OK;
  }
  restarting_.store(true);
  restart_();
  if (!status.ok()) {
    LOG_ERROR("恢复任务文件已替换，接入已冻结，目录同步未确认，重启后按原编号核实，请求={}", RequestTag(id));
    return {grpc::StatusCode::UNKNOWN, "恢复任务持久性未确认，请按原编号查询"};
  }
  result->set_state("pending");
  result->set_message("已登记恢复任务，下位机将停止业务模块并重启应用进程");
  LOG_INFO("恢复任务已暂存，等待应用重启，请求={}，范围={}，换机={}，业务={}，调度专网={}，纵密由上位机写回={}",
           RequestTag(id), selected.scope_mask(), selected.source_device_id() != identity.device_id,
           scope.business(), confirmed.include_dispatch(), confirmed.include_vertical());
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("恢复请求处理异常，请按原任务编号查询结果");
  return {grpc::StatusCode::INTERNAL, "恢复结果暂不确定，请查询原任务"};
}

grpc::Status BackupRelay::GetRestoreResult(grpc::ServerContext *context, const rpc::RestoreLookup *lookup,
                                            rpc::RestoreResult *result) try {
  if (!HexId(lookup->request_id()) || lookup->device_id().empty())
    return {grpc::StatusCode::INVALID_ARGUMENT, "恢复请求编号或设备身份无效"};
  const auto &id = lookup->request_id();
  RpcWait wait(context, waiting_, restarting_);
  std::unique_lock lock(work_, std::defer_lock);
  auto status = wait.Acquire(lock, "恢复结果工作锁", id);
  if (!status.ok()) return status;
  auto access = lockAccess_();
  status = wait.Acquire(access, "恢复结果接入锁", id);
  if (!status.ok()) return status;
  const auto identity = readIdentity_();
  if (lookup->device_id() != identity.device_id || identity.token.empty())
    return Rejected("恢复结果身份比对", id, Changed());
  uint32_t mask = 0;
  status = store_.ForDevice(identity.device_id, identity.token)
               .RestoreResult(id, result->mutable_state(), result->mutable_message(), &mask);
  if (!status.ok()) return Rejected("恢复结果读取", id, status);
  result->set_request_id(lookup->request_id());
  result->set_device_id(identity.device_id);
  result->set_scope_mask(mask);
  LOG_INFO("设备已读取恢复结果，请求={}，范围={}，状态={}", RequestTag(id), mask, result->state());
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("设备恢复结果查询异常");
  return {grpc::StatusCode::INTERNAL, "设备恢复结果查询失败"};
}
}  // namespace mskdsp::backup
