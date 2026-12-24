#include "BackupRelay.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

#include "BackupInternal.h"
#include "Logger.h"
#include "PlatformAccessStore.h"

namespace mskdsp::backup {
namespace {
using namespace std::chrono_literals;
void Authorize(grpc::ClientContext *context, const BackupIdentity &identity, std::chrono::seconds timeout) {
  context->AddMetadata("authorization", "Bearer " + identity.token);
  context->AddMetadata("x-mskdsp-backup-mode", "direct");
  context->set_deadline(std::chrono::system_clock::now() + timeout);
}
}  // namespace

grpc::Status BackupRelay::SyncOnce(rpc::BackupService::StubInterface &client, std::stop_token stop) {
  const auto id = readIdentity_();
  const auto checked = Check(id, {});
  if (!checked.ok()) return checked;
  if (!id.online || stop.stop_requested())
    return {grpc::StatusCode::UNAVAILABLE, "设备暂未连接平台"};
  rpc::BackupHead head;
  {
    grpc::ClientContext context;
    Authorize(&context, id, 10s);
    std::stop_callback cancel(stop, [&context] { context.TryCancel(); });
    rpc::BackupTarget target;
    target.set_device_id(id.device_id);
    auto status = client.GetBackupHead(&context, target, &head);
    if (!status.ok()) return status;
  }
  if (head.has_latest() && (head.latest().device_id() != id.device_id ||
      !HexId(head.latest().snapshot_id()) || (head.latest().schema_version() != 1 && head.latest().schema_version() != 2) ||
      head.latest().byte_count() == 0 || head.latest().byte_count() > kMaxSnapshotBytes ||
      head.latest().sha256().size() != 64 || !std::all_of(head.latest().sha256().begin(), head.latest().sha256().end(),
          [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); })))
    return {grpc::StatusCode::DATA_LOSS, "平台返回的备份版本头与设备不一致"};

  Snapshot current;
  {
    if (waiting_.load() != 0 || stop.stop_requested()) return Busy();
    std::unique_lock lock(work_, std::try_to_lock);
    if (!lock.owns_lock() || waiting_.load() != 0) return Busy();
    auto status = Capture(id, &current);
    if (!status.ok()) return status;
  }
  if (head.has_latest() && head.latest().sha256() == current.sha256) {
    if (head.latest().byte_count() != current.payload.size() || head.latest().section_count() != current.section_count ||
        head.latest().schema_version() != current.schema_version || head.latest().address_state() != current.address_state ||
        head.latest().device_state() != current.device_state)
      return {grpc::StatusCode::DATA_LOSS, "平台已有配置的大小、项目数、版本或采集状态不一致"};
    LOG_DEBUG("平台已有设备当前配置，跳过重复备份，设备={}", id.device_id);
    return grpc::Status::OK;
  }
  if (stop.stop_requested() || !IsCurrent(id)) return Changed();
  grpc::ClientContext context;
  Authorize(&context, id, 180s);
  std::stop_callback cancel(stop, [&context] { context.TryCancel(); });
  rpc::BackupRecord record;
  auto writer = client.UploadBackup(&context, &record);
  if (!writer) return {grpc::StatusCode::UNAVAILABLE, "平台备份通道暂不可用"};
  LOG_INFO("开始向平台发送完整配置密文，设备={}，首次备份={}，明文字节={}",
           id.device_id, !head.has_latest(), current.payload.size());
  auto exported = Export(id, current, head.latest().snapshot_id(), [&](const rpc::BackupFrame &frame) {
    return !stop.stop_requested() && writer->Write(frame);
  });
  if (!exported.ok()) context.TryCancel();
  const bool written = exported.ok() && writer->WritesDone();
  auto status = writer->Finish();
  if (!exported.ok()) return exported;
  if (!status.ok()) return status;
  if (!written || record.device_id() != id.device_id || !HexId(record.snapshot_id()) ||
      record.sha256() != current.sha256 || record.byte_count() != current.payload.size() ||
      record.schema_version() != current.schema_version || record.section_count() != current.section_count ||
      record.address_state() != current.address_state || record.device_state() != current.device_state)
    return {grpc::StatusCode::DATA_LOSS, "备份回执不完整，稍后重新核对平台版本"};
  LOG_INFO("平台已确认设备配置备份，设备={}，版本={}，专网地址={}，纵密装置={}", id.device_id,
           record.snapshot_id(), record.address_state(), record.device_state());
  return grpc::Status::OK;
}

void BackupRelay::Run(std::stop_token stop) {
  using Clock = std::chrono::steady_clock;
  std::condition_variable_any timer;
  std::mutex mutex;
  std::unique_lock lock(mutex);
  std::unique_ptr<rpc::BackupService::Stub> client;
  std::string lastDevice;
  Clock::time_point due{};
  auto backoff = 2s;
  while (!stop.stop_requested()) {
    try {
      ExpirePreview();
      const auto id = readIdentity_();
      if (!ready_() || !id.online || restarting_.load()) {
        client.reset();
        lastDevice.clear();
        backoff = 2s;
      } else if (id.device_id != lastDevice || Clock::now() >= due) {
        if (!client || id.device_id != lastDevice) {
          lastDevice = id.device_id;
          client = rpc::BackupService::NewStub(grpc::CreateChannel(
              platformagent::kPlatformTarget, grpc::InsecureChannelCredentials()));
        }
        const auto status = SyncOnce(*client, stop);
        if (status.ok()) {
          due = Clock::now() + 30s;
          backoff = 2s;
        } else if (!stop.stop_requested()) {
          // 平台升级前不支持备份也应保持设备原有控制通道和业务运行。
          LOG_WARNING("配置自动备份暂未确认，设备={}，状态码={}，将在 {} 秒后复核",
                      id.device_id, static_cast<int>(status.error_code()), backoff.count());
          due = Clock::now() + backoff;
          backoff = std::min(60s, backoff * 2);
        }
      }
    } catch (...) {
      LOG_ERROR("配置自动备份任务异常，稍后重新检查，不影响模块运行");
      due = Clock::now() + 30s;
    }
    timer.wait_for(lock, stop, 1s, [] { return false; });
  }
  LOG_INFO("配置自动备份任务已停止");
}
}  // namespace mskdsp::backup
