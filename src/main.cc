#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <memory>
#include <pthread.h>
#include <stop_token>
#include <thread>
#include <unistd.h>

#include "BackupRelay.h"
#include "FieldRelay.h"
#include "Logger.h"
#include "ModuleManager.h"
#include "PlatformAccessSupervisor.h"
#include "ThreadUtil.hpp"
#include "VerticalMaintenance.h"

namespace {
std::atomic<int> stopSignal{0};
static_assert(std::atomic<int>::is_always_lock_free);

void RecordStopSignal(int signal) {
  stopSignal.store(signal, std::memory_order_relaxed);
}
}  // namespace

int main(int, char **argv) {
  // 容器主进程显式注册信号处理器，处理器仅记录信号。
  struct sigaction action {};
  action.sa_handler = RecordStopSignal;
  action.sa_flags = SA_RESTART;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGTERM, &action, nullptr) != 0 || sigaction(SIGINT, &action, nullptr) != 0) {
    std::perror("安装进程停机信号处理器失败");
    return 1;
  }
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGINT);
  const int signalMaskError = pthread_sigmask(SIG_UNBLOCK, &signals, nullptr);
  if (signalMaskError != 0) {
    std::fprintf(stderr, "解除进程停机信号屏蔽失败，错误码 %d\n", signalMaskError);
    return 1;
  }

  // 先处理上次中断或已确认的恢复，不能让业务模块读取半份新配置。
  mskdsp::backup::SnapshotStore snapshots;
  const auto recovered = snapshots.RecoverPending();
  if (!recovered.ok()) {
    std::fprintf(stderr, "设备配置恢复无法安全完成，请检查本地回退记录及磁盘，已停止加载业务模块\n");
    return 1;
  }
  std::atomic_bool restartRequested{false};
  ModuleManager::ModuleManager moduleManager;
  // 控制器仅加载持久配置；损坏配置关闭接入，不影响现场业务模块。
  auto platformAccess = std::make_shared<mskdsp::platformagent::PlatformAccessSupervisor>("./conf/platform_access.json");
  moduleManager.SetPlatformAccessControl(platformAccess);
  moduleManager.SetFieldRelay(std::make_shared<mskdsp::platformagent::FieldRelayService>(
      [platformAccess](auto &access, auto &verifier) { return platformAccess->ReadFieldRelayAccess(access, verifier); },
      [platformAccess](uint64_t revision) { return platformAccess->FieldRelayCurrent(revision); }));
  auto backup = std::make_shared<mskdsp::backup::BackupRelay>(
      snapshots, [platformAccess] { return platformAccess->ReadBackupIdentity(); },
      [platformAccess] { return platformAccess->TryLockForBackup(); },
      [&moduleManager] { return moduleManager.CanCaptureConfiguration(); },
      [platformAccess, &restartRequested] {
        platformAccess->MarkRestorePending();
        restartRequested.store(true);
      });
  moduleManager.SetBackupRelay(backup);
  moduleManager.SetVerticalMaintenance(mskdsp::platformagent::LocalVerticalMaintenance());
  auto backupThread = ModuleManager::StartModuleThread("PlatformAgent", [backup](std::stop_token stop) {
    backup->Run(stop);
  });
  auto platformThread = ModuleManager::StartModuleThread("PlatformAgent", [platformAccess](std::stop_token stop) {
    platformAccess->Run(stop);
  });

  std::stop_source stopSource;
  std::jthread signalThread([&](std::stop_token stop) {
    while (!stop.stop_requested()) {
      const int signal = stopSignal.load(std::memory_order_relaxed);
      if (signal != 0 || restartRequested.load()) {
        if (signal != 0) {
          LOG_INFO("收到停止信号 {}，开始清理进程", signal);
        } else {
          LOG_INFO("设备恢复任务已暂存，等待发送回执后有序停止业务模块");
          std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        backupThread.request_stop();
        stopSource.request_stop();
        platformThread.request_stop();
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
  });
  moduleManager.start(stopSource.get_token());
  signalThread.request_stop();
  signalThread.join();
  backupThread.request_stop();
  backupThread.join();
  platformThread.request_stop();
  platformThread.join();
  if (restartRequested.load() && stopSignal.load(std::memory_order_relaxed) == 0) {
    LOG_INFO("业务模块与平台任务已停止，重新执行当前程序以应用已确认的配置");
    ::execv("/proc/self/exe", argv);
    std::perror("无法重新执行设备程序，恢复任务将在下次进程启动前处理");
    return 1;
  }
  LOG_INFO("模块与平台接入线程均已停止，进程退出");
}
