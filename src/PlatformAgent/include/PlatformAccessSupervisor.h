#pragma once

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <stop_token>
#include <string_view>

#include "OrdinaryNetworkRuntime.h"
#include "PlatformAccessControl.h"
#include "PlatformAccessStore.h"

namespace mskdsp::backup { struct BackupIdentity; }
namespace mskdsp::platformagent {
// 仅归一化已知架构别名；未知探测值原样保留，空值返回 unknown。
std::string NormalizePlatformDeviceArchitecture(std::string_view machine);
using PlatformAccessRunner = std::function<void(const Config &, std::stop_token, PlatformStatusObserver)>;
// 单个控制线程拥有连接任务；RPC仅在持久化成功后通知，不持锁回收线程。
class PlatformAccessSupervisor : public ModuleManager::PlatformAccessControl {
public:
  explicit PlatformAccessSupervisor(std::filesystem::path path, PlatformAccessRunner runner = {}, OrdinaryNetworkApply networkApply = {}, OrdinaryNetworkApply networkCheck = {});
  grpc::Status Get(ModuleManagerProto::PlatformAccessStatus *status) const override;
  grpc::Status GetIdentity(ModuleManagerProto::PlatformAccessStatus *status) const override;
  grpc::Status Set(const ModuleManagerProto::SetPlatformAccessConfigRequest &request, ModuleManagerProto::PlatformAccessStatus *status) override;
  void Run(std::stop_token stop);
  // 凭据只供本进程备份组件使用，不能放入状态 RPC。
  backup::BackupIdentity ReadBackupIdentity() const;
  // 仅供本进程现场中继使用。返回受控目标及派生所需摘要，不返回令牌。
  bool ReadFieldRelayAccess(StoredPlatformAccess &access, std::string &verifier) const;
  bool FieldRelayCurrent(uint64_t revision) const;
  // 快照只在本地读取期间持锁，网络上传不占用保存通道。标记恢复时必须仍持此锁。
  std::unique_lock<std::timed_mutex> TryLockForBackup() const {
    return std::unique_lock(saveMutex_, std::try_to_lock);
  }
  void MarkRestorePending() { restorePending_ = true; }

private:
  bool HasBackupIdentityLocked() const { return persisted_ && !paused_; }
  bool CanRelayLocked() const;
  void FillIdentity(ModuleManagerProto::PlatformAccessStatus *status) const;
  void FillStatus(ModuleManagerProto::PlatformAccessStatus *status) const;
  PlatformAccessStore store_;
  PlatformAccessRunner runner_;
  OrdinaryNetworkApply networkApply_;
  OrdinaryNetworkApply networkCheck_;
  const std::string deviceArchitecture_;
  OrdinaryNetworkResult ApplyNetwork(const OrdinaryNetworkConfig &config) const;
  OrdinaryNetworkResult CheckNetwork(const OrdinaryNetworkConfig &config) const;
  void RecordNetworkResult(const OrdinaryNetworkResult &result);
  // 保存按 networkMutex_ → saveMutex_ → mutex_ 的顺序取得锁。网络维护不改身份，
  // 快照不调用网络执行器，两者只在短暂读取状态时共享 mutex_。
  mutable std::timed_mutex networkMutex_;
  mutable std::timed_mutex saveMutex_;
  std::atomic_bool restorePending_{false};
  mutable std::mutex mutex_;
  std::condition_variable_any event_;
  StoredPlatformAccess saved_;
  uint64_t generation_{0};
  bool online_{false};
  bool persisted_{false};
  bool paused_{false};
  std::string lastError_;
  bool networkApplied_{true};
  std::string networkError_;
  std::string networkSourceAddress_;
};
}  // namespace mskdsp::platformagent
