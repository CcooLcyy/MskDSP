#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <memory>
#include <pthread.h>
#include <stop_token>
#include <thread>

#include "Logger.h"
#include "ModuleManager.h"
#include "PlatformAccessSupervisor.h"
#include "ThreadUtil.hpp"

namespace {
std::atomic<int> stopSignal{0};
static_assert(std::atomic<int>::is_always_lock_free);

void RecordStopSignal(int signal) {
  stopSignal.store(signal, std::memory_order_relaxed);
}
}  // namespace

int main() {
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

  ModuleManager::ModuleManager moduleManager;
  // 控制器仅加载持久配置；损坏配置关闭接入，不影响现场业务模块。
  auto platformAccess = std::make_shared<mskdsp::platformagent::PlatformAccessSupervisor>("./conf/platform_access.json");
  moduleManager.SetPlatformAccessControl(platformAccess);
  auto platformThread = ModuleManager::StartModuleThread("PlatformAgent", [platformAccess](std::stop_token stop) {
    platformAccess->Run(stop);
  });

  std::stop_source stopSource;
  std::jthread signalThread([&](std::stop_token stop) {
    while (!stop.stop_requested()) {
      const int signal = stopSignal.load(std::memory_order_relaxed);
      if (signal != 0) {
        LOG_INFO("收到停止信号 {}，开始清理进程", signal);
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
  platformThread.request_stop();
  platformThread.join();
  LOG_INFO("模块与平台接入线程均已停止，进程退出");
}
