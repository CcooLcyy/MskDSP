#include "BackupRelay.h"

#include <utility>

#include "BackupInternal.h"
#include "Logger.h"
#include "PlatformAccessStore.h"

namespace mskdsp::backup {
BackupRelay::BackupRelay(SnapshotStore store, IdentityReader reader, LockAccess lockAccess, Ready ready, Restart restart)
    : store_(std::move(store)), readIdentity_(std::move(reader)), lockAccess_(std::move(lockAccess)),
      ready_(std::move(ready)), restart_(std::move(restart)) {}

grpc::Status BackupRelay::Check(const BackupIdentity &identity, std::string_view expectedId) const {
  if (!ready_() || restarting_.load()) return Busy();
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

grpc::Status BackupRelay::Capture(const BackupIdentity &identity, Snapshot *snapshot) {
  auto access = lockAccess_();
  if (!access.owns_lock()) return Busy();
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

grpc::Status BackupRelay::GetBackupStatus(grpc::ServerContext *, const rpc::BackupProbe *request,
                                           rpc::BackupStatus *result) try {
  std::unique_lock lock(work_, std::try_to_lock);
  if (!lock.owns_lock()) return Busy();
  const auto identity = readIdentity_();
  auto status = Check(identity, request->device_id());
  if (!status.ok()) return status;
  Snapshot current;
  status = Capture(identity, &current);
  if (!status.ok()) return status;
  result->set_device_id(identity.device_id);
  result->set_platform_target(platformagent::kPlatformTarget);
  result->set_schema_version(1);
  result->set_section_count(current.section_count);
  result->set_sha256(current.sha256);
  result->set_byte_count(current.payload.size());
  if (request->prepare_restore()) {
    Preview next;
    status = RandomChallenge(&next.requestId);
    if (!status.ok()) return status;
    next.identity = identity;
    next.currentDigest = current.sha256;
    next.expires = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    result->set_request_id(next.requestId);
    preview_ = std::move(next);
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
  std::unique_lock lock(work_, std::try_to_lock);
  if (!lock.owns_lock()) return Busy();
  if (request->device_id().empty() || request->expected_sha256().size() != 64)
    return {grpc::StatusCode::INVALID_ARGUMENT, "请先读取设备身份与配置版本"};
  const auto identity = readIdentity_();
  auto status = Check(identity, request->device_id());
  if (!status.ok()) return status;
  Snapshot current;
  status = Capture(identity, &current);
  if (!status.ok()) return status;
  if (current.sha256 != request->expected_sha256()) return Changed();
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
