#include "BackupRelay.h"

#include <algorithm>
#include <chrono>
#include <utility>

#include "BackupInternal.h"
#include "Logger.h"
#include "PlatformAccessStore.h"

namespace mskdsp::backup {
grpc::Status Rejected(std::string_view stage, std::string_view id, grpc::Status status) {
  LOG_WARNING("设备配置请求未完成，阶段={}，请求={}，状态码={}", stage, RequestTag(id),
              static_cast<int>(status.error_code()));
  // 连接名和点名只通过分项预演校验过的专用元数据返回，不放入通用状态文本。
  if (status.error_code() == grpc::StatusCode::FAILED_PRECONDITION && status.error_message().starts_with("恢复冲突："))
    return {grpc::StatusCode::FAILED_PRECONDITION, "恢复配置存在引用冲突"};
  return status;
}

grpc::Status RpcWait::Unaccepted(std::string_view stage, std::string_view id) const {
  if (context_->IsCancelled()) return Rejected(stage, id, Cancelled());
  if (restarting_.load()) return Rejected("恢复任务已冻结接入", id, InProgress());
  // 仅在确认许可尚未消费、尚未开始任何写入的入口附加标志。容量超限等错误不走这里。
  context_->AddTrailingMetadata("x-mskdsp-backup-reason", "busy");
  return Rejected(stage, id, Busy());
}

grpc::Status RpcWait::Acquire(std::unique_lock<std::timed_mutex> &lock, std::string_view stage,
                             std::string_view id) {
  using Clock = std::chrono::steady_clock;
  if (context_->IsCancelled()) return Rejected(stage, id, Cancelled());
  if (lock.owns_lock() || (lock.mutex() && lock.try_lock())) return grpc::Status::OK;
  if (!lock.mutex()) return Unaccepted(stage, id);
  struct Slot {
    std::atomic_uint &waiting;
    ~Slot() { waiting.fetch_sub(1); }
  };
  const auto queued = waiting_.fetch_add(1);
  const Slot slot{waiting_};
  if (queued >= 2) return Unaccepted(stage, id);
  const auto started = Clock::now();
  const auto deadline = started + remaining_;
  LOG_INFO("设备配置请求等待锁，阶段={}，请求={}", stage, RequestTag(id));
  while (!context_->IsCancelled()) {
    const auto now = Clock::now();
    if (now >= deadline) return Unaccepted(stage, id);
    if (lock.try_lock_until(std::min(deadline, now + std::chrono::milliseconds(20)))) {
      remaining_ -= Clock::now() - started;
      if (context_->IsCancelled()) break;
      LOG_INFO("设备配置请求已取得锁，阶段={}，请求={}", stage, RequestTag(id));
      return grpc::Status::OK;
    }
  }
  return Rejected(stage, id, Cancelled());
}

BackupRelay::BackupRelay(SnapshotStore store, IdentityReader reader, LockAccess lockAccess, Ready ready, Restart restart)
    : store_(std::move(store)), readIdentity_(std::move(reader)), lockAccess_(std::move(lockAccess)),
      ready_(std::move(ready)), restart_(std::move(restart)) {}

grpc::Status BackupRelay::Check(const BackupIdentity &identity, std::string_view expectedId, RpcWait *wait) const {
  if (restarting_.load()) return InProgress();
  if (!ready_()) return wait ? wait->Unaccepted("业务模块启动或停止中") : Busy();
  if (identity.device_id.empty() || identity.token.empty())
    return {grpc::StatusCode::FAILED_PRECONDITION, "请先在平台备案并配置设备接入身份"};
  if (!expectedId.empty() && expectedId != identity.device_id) return Changed();
  return grpc::Status::OK;
}
bool BackupRelay::IsCurrent(const BackupIdentity &identity) const {
  const auto current = readIdentity_();
  return ready_() && !restarting_.load() && !current.device_id.empty() &&
         current.device_id == identity.device_id && current.token == identity.token;
}

grpc::Status BackupRelay::Capture(const BackupIdentity &identity, Snapshot *snapshot, RpcWait *wait) {
  auto access = lockAccess_();
  if (wait) {
    auto status = wait->Acquire(access, "快照读取接入锁");
    if (!status.ok()) return status;
  } else if (!access.owns_lock()) {
    return Busy();
  }
  if (!IsCurrent(identity)) return Changed();
  auto status = store_.ForDevice(identity.device_id, identity.token).Capture(snapshot);
  if (!status.ok()) return status;
  if (!IsCurrent(identity)) return Changed();
  if (snapshot->payload.empty() || snapshot->payload.size() > kMaxSnapshotBytes || snapshot->sha256.size() != 64)
    return {grpc::StatusCode::RESOURCE_EXHAUSTED, "配置快照无效或超过 64 MiB"};
  return grpc::Status::OK;
}

grpc::Status BackupRelay::Export(const BackupIdentity &identity, const Snapshot &snapshot,
                                  const std::string &base, const FrameSink &write) {
  if (!base.empty() && !HexId(base))
    return {grpc::StatusCode::INVALID_ARGUMENT, "备份版本标识无效"};
  rpc::BackupHeader header;
  header.set_purpose("upload");
  header.set_base_id(base);
  return WriteEncrypted(identity, snapshot, std::move(header), [&](const rpc::BackupFrame &frame) {
    return IsCurrent(identity) && write(frame);
  });
}

grpc::Status BackupRelay::GetBackupStatus(grpc::ServerContext *context, const rpc::BackupProbe *request,
                                           rpc::BackupStatus *result) try {
  RpcWait wait(context, waiting_, restarting_);
  std::unique_lock lock(work_, std::defer_lock);
  auto status = wait.Acquire(lock, "备份状态工作锁");
  if (!status.ok()) return status;
  const auto identity = readIdentity_();
  status = Check(identity, request->device_id(), &wait);
  if (!status.ok()) return Rejected("备份状态身份和启动状态校验", {}, status);
  Snapshot current;
  status = Capture(identity, &current, &wait);
  if (!status.ok()) return Rejected("备份状态读取本机快照", {}, status);
  if (context->IsCancelled()) return Cancelled();
  result->set_device_id(identity.device_id);
  result->set_platform_target(platformagent::kPlatformTarget);
  result->set_schema_version(current.schema_version);
  result->set_address_state(current.address_state);
  result->set_device_state(current.device_state);
  if (!request->prepare_restore() && !current.device_reason.empty()) {
    context->AddInitialMetadata("x-mskdsp-vertical-reason", current.device_reason);
    LOG_DEBUG("本机纵密采集认证暂停，已附加脱敏状态说明");
  }
  result->set_section_count(current.section_count);
  result->set_sha256(current.sha256);
  result->set_byte_count(current.payload.size());
  if (request->prepare_restore()) {
    std::unique_lock changing(confirming_, std::try_to_lock);
    if (!changing.owns_lock()) return Rejected("恢复确认进行中，未替换预演请求", {}, InProgress());
    Preview next;
    status = RandomChallenge(&next.requestId);
    if (!status.ok()) return status;
    next.identity = identity;
    next.currentDigest = current.sha256;
    next.expires = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    result->set_request_id(next.requestId);
    preview_ = std::move(next);
    LOG_INFO("设备已生成一次性恢复预演请求，确认前不写入，请求={}", RequestTag(result->request_id()));
  }
  LOG_DEBUG("收到备份状态查询，返回设备={}，配置项={}，字节={}，请求预演={}",
            identity.device_id, current.section_count, current.payload.size(), request->prepare_restore());
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("下位机备份状态读取异常");
  return {grpc::StatusCode::INTERNAL, "备份状态读取异常"};
}

grpc::Status BackupRelay::ExportBackup(grpc::ServerContext *context, const rpc::BackupExport *request,
                                        grpc::ServerWriter<rpc::BackupFrame> *writer) try {
  if (request->device_id().empty() || request->expected_sha256().size() != 64)
    return {grpc::StatusCode::INVALID_ARGUMENT, "请先读取设备身份与配置版本"};
  RpcWait wait(context, waiting_, restarting_);
  std::unique_lock stream(outgoing_, std::defer_lock);
  auto status = wait.Acquire(stream, "备份发送通道");
  if (!status.ok()) return status;
  std::unique_lock lock(work_, std::defer_lock);
  status = wait.Acquire(lock, "备份导出工作锁");
  if (!status.ok()) return status;
  const auto identity = readIdentity_();
  status = Check(identity, request->device_id(), &wait);
  if (!status.ok()) return status;
  Snapshot current;
  status = Capture(identity, &current, &wait);
  if (!status.ok()) return status;
  if (current.sha256 != request->expected_sha256()) return Changed();
  lock.unlock();
  LOG_INFO("收到设备配置中转请求，设备={}，准备发送密文，配置字节={}", identity.device_id, current.payload.size());
  TransferDeadline timeout(context);
  status = Export(identity, current, request->base_id(), [&](const rpc::BackupFrame &frame) {
    return !context->IsCancelled() && writer->Write(frame);
  });
  LOG_INFO("设备配置密文中转结束，设备={}，状态码={}", identity.device_id, static_cast<int>(status.error_code()));
  return status;
} catch (...) {
  LOG_ERROR("设备配置中转发生异常");
  return {grpc::StatusCode::INTERNAL, "设备配置中转失败"};
}
}  // namespace mskdsp::backup
