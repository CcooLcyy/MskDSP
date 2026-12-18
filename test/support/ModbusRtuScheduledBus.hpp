#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ModbusRTUScheduledBus.h"
#include "ModbusRTUSerialBus.h"

namespace ModbusRTU {

struct ScheduledBusTestAccess {
  // 统计只计入真正提交的事务，包含设备超时，不包含排队撤销。
  static uint64_t Submitted(ScheduledBus &bus, BusPriority priority) {
    std::lock_guard lock(bus.mu_);
    return bus.countersFor(priority).submitted;
  }

  // 只在测试等待超时后使用，避免丢失通知时异步任务在析构阶段继续阻塞。
  static void WakeIdleBusAfterTimeout(ScheduledBus &bus) {
    std::lock_guard lock(bus.mu_);
    if (bus.inFlight_) return;
    if (bus.granted_) {
      bus.granted_->notify_one();
    } else {
      bus.wakeNextLocked();
    }
  }

  // 仅测试侧观察真实排队状态，生产线程不需要为观测额外唤醒。
  static bool WaitForQueue(ScheduledBus &bus, const auto &ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
      {
        std::lock_guard lock(bus.mu_);
        if (ready()) return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }

  static bool WaitForWaiters(ScheduledBus &bus, size_t reads, size_t writes) {
    return WaitForQueue(bus, [&] { return bus.waitingReads_ == reads && bus.waitingWrites_ == writes; });
  }

  static bool WaitForPriorityWaiters(ScheduledBus &bus, size_t controls, size_t feedback, size_t normal) {
    return WaitForQueue(bus, [&] {
      size_t queuedReads = 0;
      for (const auto &stage : bus.feedbackStages_) queuedReads += stage.waiters.size();
      return bus.controlWaiters_.size() + bus.retryWaiters_.size() == controls &&
             queuedReads == feedback && bus.normalWaiters_.size() == normal;
    });
  }

  static bool WaitForNoAgcTask(ScheduledBus &bus) {
    return WaitForQueue(bus, [&] {
      return !bus.activeWrites_ && std::none_of(bus.feedbackStages_.begin(), bus.feedbackStages_.end(),
                                                [](const auto &stage) { return stage.active != 0; });
    });
  }

  static std::vector<uint8_t> RtuReply(std::vector<uint8_t> frame, const std::vector<uint16_t> &registers = {}) {
    // 单写回显；线圈及未指定的寄存器返回 1，写多个寄存器回显地址和数量。
    const auto function = frame[1];
    if (function == 1) {
      frame = {frame[0], function, 1, 1};
      SerialBus::appendCrc(&frame);
    } else if (function == 3 || function == 4) {
      const size_t quantity = (frame[4] << 8) | frame[5];
      frame = {frame[0], function, static_cast<uint8_t>(quantity * 2)};
      for (size_t i = 0; i < quantity; ++i) {
        const auto value = i < registers.size() ? registers[i] : 1u;
        frame.push_back(static_cast<uint8_t>(value >> 8));
        frame.push_back(static_cast<uint8_t>(value));
      }
      SerialBus::appendCrc(&frame);
    } else if (function == 0x10) {
      frame.resize(6);
      SerialBus::appendCrc(&frame);
    }
    return frame;
  }
};

// 两种传输共用同一处请求记录和应答闸门。先记录真实帧，测试观察入队状态后再放行。
class BlockingRtu {
public:
  bool WaitForCalls(size_t count, std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
    std::unique_lock lock(mu_);
    return cv_.wait_for(lock, timeout, [&] { return frames_.size() >= count; });
  }

  void Release(size_t count = 1) {
    std::lock_guard lock(mu_);
    released_ += count;
    cv_.notify_all();
  }

  void ReleaseAll() {
    std::lock_guard lock(mu_);
    releasedAll_ = true;
    cv_.notify_all();
  }

  // 重新指定模拟超时区间，从下一笔新提交的请求开始连续超时。
  void TimeoutNext(size_t count = 1) {
    std::lock_guard lock(mu_);
    timeoutIndex_ = frames_.size() + 1;
    timeoutCount_ = count;
  }

  // 在放行前设置读回值，后续应答沿用，直到下一次修改。
  void SetReadRegisters(std::vector<uint16_t> registers) {
    std::lock_guard lock(mu_);
    registers_ = std::move(registers);
  }

  std::vector<std::vector<uint8_t>> Frames(const std::string &port = {}) const {
    std::lock_guard lock(mu_);
    std::vector<std::vector<uint8_t>> frames;
    for (const auto &[source, frame] : frames_) {
      if (port.empty() || source == port) frames.push_back(frame);
    }
    return frames;
  }

  size_t PeakInFlight() const {
    std::lock_guard lock(mu_);
    return peak_;
  }

  size_t PeakInFlightPerPort() const {
    std::lock_guard lock(mu_);
    return peakPerPort_;
  }

protected:
  struct Reply {
    bool released;
    bool timeout;
    std::vector<uint8_t> request;
    std::vector<uint16_t> registers;
  };

  size_t Record(const std::string &port, std::vector<uint8_t> frame) {
    std::lock_guard lock(mu_);
    frames_.emplace_back(port, std::move(frame));
    peak_ = std::max(peak_, ++active_);
    peakPerPort_ = std::max(peakPerPort_, ++activeByPort_[port]);
    cv_.notify_all();
    return frames_.size();
  }

  Reply AwaitReply(size_t index) {
    std::unique_lock lock(mu_);
    const bool ready = cv_.wait_for(lock, std::chrono::seconds(5), [&] {
      return releasedAll_ || index <= released_;
    });
    const auto &[port, request] = frames_.at(index - 1);
    --active_;
    --activeByPort_[port];
    const bool timeout = index >= timeoutIndex_ && index - timeoutIndex_ < timeoutCount_;
    return {ready, timeout, request, registers_};
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::pair<std::string, std::vector<uint8_t>>> frames_;
  std::vector<uint16_t> registers_;
  std::map<std::string, size_t> activeByPort_;
  size_t active_ = 0;
  size_t peak_ = 0;
  size_t peakPerPort_ = 0;
  size_t released_ = 0;
  size_t timeoutIndex_ = 0;
  size_t timeoutCount_ = 0;
  bool releasedAll_ = false;
};

}  // ModbusRTU 命名空间结束
