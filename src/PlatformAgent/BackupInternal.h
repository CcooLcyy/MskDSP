#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stop_token>
#include <string_view>
#include <thread>

#include <grpcpp/grpcpp.h>

namespace mskdsp::backup {
inline grpc::Status Busy() {
  return {grpc::StatusCode::RESOURCE_EXHAUSTED, "设备配置正在初始化、备份或下发，本次请求尚未受理"};
}
inline grpc::Status InProgress() {
  return {grpc::StatusCode::ALREADY_EXISTS, "恢复确认正在处理或已登记，请按原请求编号查询结果"};
}
inline grpc::Status Cancelled() {
  return {grpc::StatusCode::CANCELLED, "配置备份或恢复请求已取消"};
}
inline grpc::Status Changed() {
  return {grpc::StatusCode::ABORTED, "设备身份或配置已变化，请重新读取"};
}
inline bool HexId(std::string_view value) {
  return value.size() == 32 && std::all_of(value.begin(), value.end(), [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}
inline std::string_view RequestTag(std::string_view id) {
  return HexId(id) ? id.substr(0, 8) : "-";
}
grpc::Status Rejected(std::string_view stage, std::string_view id, grpc::Status status);

// 同一前台请求共用一段等待预算。只累计等锁耗时，传输和业务处理使用调用方的期限。
class RpcWait {
public:
  RpcWait(grpc::ServerContext *context, std::atomic_uint &waiting, const std::atomic_bool &restarting)
      : context_(context), waiting_(waiting), restarting_(restarting) {}
  grpc::Status Acquire(std::unique_lock<std::timed_mutex> &lock, std::string_view stage, std::string_view id = {});
  grpc::Status Unaccepted(std::string_view stage, std::string_view id = {}) const;

private:
  grpc::ServerContext *context_;
  std::atomic_uint &waiting_;
  const std::atomic_bool &restarting_;
  std::chrono::steady_clock::duration remaining_{std::chrono::milliseconds(1500)};
};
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
