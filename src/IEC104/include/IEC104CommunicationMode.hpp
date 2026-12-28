#pragma once

#include <chrono>
#include <cstdint>
#include <limits>
#include <mutex>
#include <optional>
#include <utility>

#include "IEC104.pb.h"

namespace IEC104 {

// 一条链路在不同 TCP 会话间共享人工配置和诊断历史。锁内只维护模式数据，不回调链路或管理器。
class CommunicationModeState {
public:
  explicit CommunicationModeState(IEC104Proto::CommunicationMode configured,
                                  IEC104Proto::CommunicationModeStatus history = {}) :
    configured_(configured), status_(std::move(history)) {
    clearActiveMode();
  }

  IEC104Proto::CommunicationModeStatus ApplyConfiguredMode(IEC104Proto::CommunicationMode mode) {
    std::lock_guard lock(mu_);
    // 在同一把锁内取切换前的实际模式及来源，避免并发自动切换使日志与本次操作错位。
    auto previous = status_;
    if (retired_) {
      return previous;
    }
    // 人工切回原配置也必须立即退出自动兼容。传输层的容错资格不随切换改变。
    configured_ = mode;
    if (status_.has_active_mode()) {
      status_.set_active_mode(mode);
      status_.set_automatic(false);
    }
    return previous;
  }

  // 管理器摘除传输对象时一次性冻结统计。旧监听或重连任务即使随后才完成，也不能再发布状态。
  IEC104Proto::CommunicationModeStatus Retire() {
    std::lock_guard lock(mu_);
    retired_ = true;
    clearActiveMode();
    return status_;
  }

  IEC104Proto::CommunicationModeStatus Snapshot() const {
    std::lock_guard lock(mu_);
    return status_;
  }

private:
  friend class TcpSession;

  struct CompatibilityUse {
    bool switched;
    int64_t switchUnixMs;
    uint64_t count;
  };

  void clearActiveMode() {
    status_.clear_active_mode();
    status_.set_automatic(false);
  }

  uint64_t beginSession() {
    std::lock_guard lock(mu_);
    if (retired_) {
      return 0;
    }
    status_.set_active_mode(configured_);
    status_.set_automatic(false);
    return ++generation_;
  }

  void endSession(uint64_t generation) {
    std::lock_guard lock(mu_);
    if (!retired_ && generation == generation_) {
      clearActiveMode();
    }
  }

  // 调用方已确定本次异常可以容错。切换和计数一次完成，迟到的旧会话不能污染新会话。
  std::optional<CompatibilityUse> useCompatibility(uint64_t generation, const char *reason) {
    std::lock_guard lock(mu_);
    if (retired_ || generation != generation_ || !status_.has_active_mode()) {
      return std::nullopt;
    }
    const bool switched = status_.active_mode() == IEC104Proto::COMMUNICATION_MODE_STANDARD;
    if (switched) {
      status_.set_active_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
      status_.set_automatic(true);
      status_.set_last_auto_switch_unix_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch()).count());
      status_.set_last_auto_switch_reason(reason);
    }
    IEC104Proto::CompatibilityCount *count = nullptr;
    for (auto &item : *status_.mutable_counts()) {
      if (item.reason() == reason) {
        count = &item;
        break;
      }
    }
    if (!count) {
      count = status_.add_counts();
      count->set_reason(reason);
    }
    if (count->count() < std::numeric_limits<uint64_t>::max()) {
      count->set_count(count->count() + 1);
    }
    return CompatibilityUse{switched, status_.last_auto_switch_unix_ms(), count->count()};
  }

  mutable std::mutex mu_;
  IEC104Proto::CommunicationMode configured_;
  IEC104Proto::CommunicationModeStatus status_;
  uint64_t generation_ = 0;
  bool retired_ = false;
};

}  // namespace IEC104
