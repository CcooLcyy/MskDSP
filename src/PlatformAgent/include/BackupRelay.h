#pragma once

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>

#include <grpcpp/grpcpp.h>

#include "BackupCipher.h"

namespace mskdsp::backup {
class RpcWait;
// 同一实例处理两条备份通道。只有被平台许可且与本机预演一致的请求能安排重启。
class BackupRelay final : public rpc::BackupRelayService::Service {
public:
  using IdentityReader = std::function<BackupIdentity()>;
  using LockAccess = std::function<std::unique_lock<std::timed_mutex>()>;
  using Ready = std::function<bool()>;
  using Restart = std::function<void()>;
  BackupRelay(SnapshotStore store, IdentityReader reader, LockAccess lockAccess, Ready ready, Restart restart);
  void Run(std::stop_token stop);
  grpc::Status SyncOnce(rpc::BackupService::StubInterface &client, std::stop_token stop);

  grpc::Status GetBackupStatus(grpc::ServerContext *, const rpc::BackupProbe *, rpc::BackupStatus *) override;
  grpc::Status ExportBackup(grpc::ServerContext *, const rpc::BackupExport *,
                            grpc::ServerWriter<rpc::BackupFrame> *) override;
  grpc::Status PreviewRestore(grpc::ServerContext *, grpc::ServerReader<rpc::BackupFrame> *,
                              rpc::RestorePreview *) override;
  grpc::Status ApplyRestore(grpc::ServerContext *, const rpc::RestorePermit *, rpc::RestoreResult *) override;
  grpc::Status GetRestoreResult(grpc::ServerContext *, const rpc::RestoreLookup *, rpc::RestoreResult *) override;

private:
  struct Preview {
    std::string requestId;
    std::string currentDigest;
    BackupIdentity identity;
    std::chrono::steady_clock::time_point expires;
    rpc::RestorePreview details;
    std::string payload;
    bool loopback{};
  };
  grpc::Status Capture(const BackupIdentity &identity, Snapshot *snapshot, RpcWait *wait = nullptr);
  grpc::Status Check(const BackupIdentity &identity, std::string_view expectedId, RpcWait *wait = nullptr) const;
  bool IsCurrent(const BackupIdentity &identity) const;
  grpc::Status Export(const BackupIdentity &identity, const Snapshot &snapshot,
                      const std::string &base, const FrameSink &write);
  bool ValidChallenge(const BackupIdentity &identity) const;
  void ExpirePreview();

  SnapshotStore store_;
  const IdentityReader readIdentity_;
  const LockAccess lockAccess_;
  const Ready ready_;
  const Restart restart_;
  // 收发各限制一个长流。工作锁只保护本地快照与预演状态，不跨网络传输。
  std::timed_mutex incoming_, outgoing_, work_;
  std::atomic_uint waiting_{0};
  // 预演可持任一锁读取，修改须同时持有两把锁。确认先独占确认锁，再限时等待工作锁；
  // 已持工作锁的发布和清理只能尝试确认锁，绝不反向等待。重复确认只能查询。
  std::mutex confirming_;
  std::optional<Preview> preview_;
  std::atomic_bool restarting_{false};
};
}  // namespace mskdsp::backup
