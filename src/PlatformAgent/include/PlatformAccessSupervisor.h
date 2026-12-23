#pragma once

#include <condition_variable>
#include <functional>
#include <mutex>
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
  grpc::Status Set(const ModuleManagerProto::SetPlatformAccessConfigRequest &request, ModuleManagerProto::PlatformAccessStatus *status) override;
  void Run(std::stop_token stop);
  // 凭据只供本进程备份组件使用，不能放入状态 RPC。
  backup::BackupIdentity ReadBackupIdentity() const;
  // 快照只在本地读取期间持锁，网络上传不占用保存通道。标记恢复时必须仍持此锁。
  std::unique_lock<std::timed_mutex> TryLockForBackup() const {
    return std::unique_lock(saveMutex_, std::try_to_lock);
  }
  void MarkRestorePending() { restorePending_ = true; }

private:
  void FillStatus(ModuleManagerProto::PlatformAccessStatus *status) const;
  PlatformAccessStore store_;
  PlatformAccessRunner runner_;
  OrdinaryNetworkApply networkApply_;
  OrdinaryNetworkApply networkCheck_;
  const std::string deviceArchitecture_;
  OrdinaryNetworkResult ApplyNetwork(const OrdinaryNetworkConfig &config) const;
  OrdinaryNetworkResult CheckNetwork(const OrdinaryNetworkConfig &config) const;
  void RecordNetworkResult(const OrdinaryNetworkResult &result);
  mutable std::timed_mutex saveMutex_;
  bool restorePending_{false};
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
