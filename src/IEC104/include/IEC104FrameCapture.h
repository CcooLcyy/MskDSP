#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string_view>

#include "IEC104.pb.h"

namespace IEC104 {

// 一个配置连接共享一条有界报文队列，每个订阅独立记录读取进度。
class FrameCapture : public std::enable_shared_from_this<FrameCapture> {
public:
  static constexpr std::size_t kQueueCapacity = 256;

  class Subscription {
  public:
    ~Subscription();
    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;

    std::optional<IEC104Proto::FrameEvent> Read(const std::function<bool()>& stopWaiting);

  private:
    friend class FrameCapture;
    explicit Subscription(std::shared_ptr<FrameCapture> capture);

    std::shared_ptr<FrameCapture> capture_;
    uint64_t nextSequence_;
    uint64_t observedMisses_;
  };

  std::unique_ptr<Subscription> Subscribe();
  bool HasSubscribers() const noexcept { return subscriberCount_.load(std::memory_order_relaxed) != 0; }
  void Publish(IEC104Proto::FrameEventKind kind, std::span<const uint8_t> apdu = {},
               std::string_view detail = {}) noexcept;
  void Close();
  static int64_t TimestampMs();

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  std::atomic_size_t subscriberCount_{0};
  std::atomic_uint64_t missedPublications_{0};
  uint64_t nextSequence_ = 0;
  bool closed_ = false;
  std::deque<IEC104Proto::FrameEvent> events_;
};

}  // namespace IEC104
