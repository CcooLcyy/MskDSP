#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "IEC104.pb.h"

namespace IEC104 {

// 每条链路的采集入口同时服务旧单连接订阅与模块共享的全连接订阅。
// 两种环均在首次订阅时分配，读取进度彼此独立，收发线程不获取订阅锁。
class FrameCapture : public std::enable_shared_from_this<FrameCapture> {
public:
  static constexpr std::size_t kQueueCapacity = 256;
  static constexpr std::size_t kAllQueueCapacity = 2048;
  static constexpr auto kResumeWindow = std::chrono::seconds(12);

  FrameCapture();
  explicit FrameCapture(std::chrono::milliseconds resumeWindow);
  FrameCapture(std::shared_ptr<FrameCapture> aggregate, uint32_t connId, std::string connName);

  class Subscription {
  public:
    ~Subscription();
    Subscription(const Subscription&) = delete;
    Subscription& operator=(const Subscription&) = delete;

    IEC104Proto::FrameEvent Ready() const;
    std::optional<IEC104Proto::FrameEvent> Read(const std::function<bool()>& stopWaiting);

  private:
    friend class FrameCapture;
    explicit Subscription(std::shared_ptr<FrameCapture> capture);

    std::shared_ptr<FrameCapture> capture_;
    uint64_t cursor_ = 0;
  };

  std::unique_ptr<Subscription> Subscribe(std::string_view captureId = {}, uint64_t afterSequence = 0);
  bool HasSubscribers() const noexcept;
  void Publish(IEC104Proto::FrameEventKind kind, std::span<const uint8_t> apdu = {},
               std::string_view detail = {}) noexcept;
  void Close();
  static int64_t TimestampMs();

private:
  friend class FrameCaptureTestPeer;
  struct Record {
    uint64_t sequence = 0;
    int64_t timestampMs = 0;
    uint32_t connId = 0;
    std::shared_ptr<const std::string> connName;
    IEC104Proto::FrameEventKind kind = IEC104Proto::FRAME_EVENT_KIND_UNSPECIFIED;
    // 匹配器按单字节长度加起始和长度两个字节取帧，诊断事件复用同一空间。
    std::array<uint8_t, 257> payload{};
    uint16_t size = 0;
  };

  struct Slot {
    // 读者只在复制期间占用一份记录，写者可直接写另一份。这里的原子握手
    // 采用顺序一致性，保证写者看到读者占用，或读者看到写入中并放弃本次复制。
    std::atomic_flag writing{};
    std::atomic_int reading{-1};
    std::atomic_int current{0};
    std::atomic_uint64_t missed{0};
    Record records[2];

    bool copy(uint64_t sequence, Record& out) noexcept;
    void markMissed(uint64_t sequence) noexcept;
    void write(uint64_t sequence, const FrameCapture& source, IEC104Proto::FrameEventKind kind,
               std::span<const uint8_t> apdu, std::string_view detail) noexcept;
  };

  bool active() const noexcept;
  void commit(uint64_t sequence, const FrameCapture& source, IEC104Proto::FrameEventKind kind,
              std::span<const uint8_t> apdu, std::string_view detail) noexcept;

  const std::shared_ptr<FrameCapture> aggregate_;
  const uint32_t connId_ = 0;
  const std::shared_ptr<const std::string> connName_;
  const std::size_t capacity_ = kQueueCapacity;
  // 只有模块级全连接流提供续传。
  const std::optional<std::chrono::milliseconds> resumeWindow_;
  // 全量环在短时断开后仍可续传。单连接环在最后一个读者退出时由订阅线程回收。
  std::unique_ptr<Slot[]> slots_;
  std::atomic_size_t singleWriters_{0};
  std::atomic_int64_t activeUntilMs_{0};
  std::atomic_uint64_t latest_{0};
  std::atomic_bool closed_{false};

  std::mutex mutex_;
  std::condition_variable changed_;
  std::size_t subscriberCount_ = 0;
  std::string captureId_;
  uint64_t instanceStart_ = 0;
};

}  // namespace IEC104
