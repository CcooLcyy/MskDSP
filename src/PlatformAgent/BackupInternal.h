#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string_view>
#include <thread>

#include <grpcpp/grpcpp.h>

namespace mskdsp::backup {
inline grpc::Status Busy() {
  return {grpc::StatusCode::UNAVAILABLE, "设备配置正在初始化、备份或下发，请稍后重试"};
}
inline grpc::Status Changed() {
  return {grpc::StatusCode::ABORTED, "设备身份或配置已变化，请重新读取"};
}
inline bool HexId(std::string_view value) {
  return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}
// 防止未设置期限的对端占住流式接口。析构时先唤醒并回收线程，再返回 RPC。
class TransferDeadline {
public:
  explicit TransferDeadline(grpc::ServerContext *context)
      : timer_([context](std::stop_token stop) {
          std::condition_variable_any event;
          std::mutex mutex;
          std::unique_lock lock(mutex);
          event.wait_for(lock, stop, std::chrono::minutes(3), [] { return false; });
          if (!stop.stop_requested()) context->TryCancel();
        }) {}

private:
  std::jthread timer_;
};
}  // namespace mskdsp::backup
