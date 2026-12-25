#pragma once

#include <grpcpp/grpcpp.h>

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <semaphore>
#include <stop_token>
#include <string_view>
#include <thread>

#include "VerticalMaintenance.grpc.pb.h"

namespace mskdsp::platformagent {
struct VerticalHold;

// 直连通知和平台真实隧道共用宿主机的两把文件锁。任何前台都不能主动释放其他会话。
class VerticalMaintenanceService final : public maintenance::v1::VerticalMaintenance::Service {
public:
  using Hold = std::shared_ptr<const VerticalHold>;
  using Cancelled = std::function<bool()>;
  explicit VerticalMaintenanceService(std::filesystem::path directory);

  static bool IsMaintenancePeer(std::string_view peer);
  grpc::Status Protect(grpc::ServerContext *context, const maintenance::v1::ProtectRequest *,
                       maintenance::v1::ProtectReply *reply) override;
  grpc::Status ProtectPeer(std::string_view peer, const Cancelled &cancelled, maintenance::v1::ProtectReply *reply,
                           std::chrono::milliseconds wait = std::chrono::seconds(8));
  Hold Acquire(const Cancelled &cancelled, std::chrono::milliseconds wait = std::chrono::seconds(8));
  void KeepFor(Hold hold, std::chrono::milliseconds duration);

private:
  Hold AcquireFor(const Cancelled &cancelled, std::chrono::milliseconds wait, bool direct, bool &busy);
  void Expire(std::stop_token stop);

  const std::filesystem::path directory_;
  std::counting_semaphore<8> waiting_{8};
  std::mutex direct_;
  std::mutex mutex_;
  std::condition_variable_any changed_;
  Hold tail_;
  std::chrono::steady_clock::time_point expires_{};
  // 最后构造，析构时先取消等待并回收线程，再释放剩余占用。
  std::jthread expiry_;
};

std::shared_ptr<VerticalMaintenanceService> LocalVerticalMaintenance();
}  // namespace mskdsp::platformagent
