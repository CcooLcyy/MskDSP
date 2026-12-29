#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace IEC104 {

// 累计确认始终相对真实确认基线计算，追加发送不改变基线。
inline constexpr uint16_t seqDistance(uint16_t from, uint16_t to) {
  return static_cast<uint16_t>((to + 32768 - from) % 32768);
}

// 每个 TCP 会话独立维护一次确认停滞的处理进度。仅由会话线程推进，不持有报文或定时器。
class T1Recovery {
public:
  using Clock = std::chrono::steady_clock;
  enum class Phase { Idle, Probe, Extra, Draining };

  Phase phase() const { return phase_; }
  Clock::time_point deadline() const { return deadline_; }
  uint64_t modeEpoch() const { return modeEpoch_; }
  bool confirmed() const { return confirmed_; }

  void begin(Clock::time_point now, std::chrono::seconds t1, uint64_t modeEpoch) {
    using namespace std::chrono;
    phase_ = Phase::Probe;
    modeEpoch_ = modeEpoch;
    confirmed_ = false;
    deadline_ = now + std::min(duration_cast<milliseconds>(t1) / 2, milliseconds{30000});
    finalDeadline_ = deadline_ + t1;
  }

  bool confirmProbe(Clock::time_point now) {
    if (phase_ != Phase::Probe || confirmed_ || now >= deadline_) {
      return false;
    }
    confirmed_ = true;
    return true;
  }

  // 两批在途帧必须少于一整圈序号，避免基线和全部确认使用同一个 N(R)。
  bool openWindow(Clock::time_point now, std::size_t k, std::size_t unacked, bool telemetryOnly) {
    if (phase_ != Phase::Probe || !confirmed_ || now < deadline_ || now >= finalDeadline_ ||
        k == 0 || k >= 16384 || unacked != k || !telemetryOnly) {
      return false;
    }
    phase_ = Phase::Extra;
    interval_ = (finalDeadline_ - deadline_) / static_cast<Clock::duration::rep>(k);
    nextSend_ = now;
    deadline_ = finalDeadline_;
    limit_ = 2 * k;
    return true;
  }

  bool canSendExtra(Clock::time_point now, std::size_t unacked) const {
    return phase_ == Phase::Extra && now >= nextSend_ && now < deadline_ && unacked < limit_;
  }

  // 积压再多也逐帧放行。下次唤醒只用于尝试发送，不能推迟最终截止时间。
  Clock::time_point afterExtraWrite(Clock::time_point now) {
    nextSend_ = std::min(now + interval_, deadline_);
    return nextSend_;
  }

  bool finalExpired(Clock::time_point now) const {
    return (phase_ == Phase::Probe || phase_ == Phase::Extra) && now >= finalDeadline_;
  }

  bool exhausted(std::size_t unacked) const {
    return phase_ == Phase::Extra && unacked >= limit_;
  }

  // 只在有效确认推进时调用。部分确认后若仍满窗，必须先等剩余在途帧降到 K 以下。
  void acknowledge(std::size_t remaining, std::size_t k) {
    reset();
    if (remaining >= k) {
      phase_ = Phase::Draining;
    }
  }

  void reset() { *this = T1Recovery{}; }

private:
  Phase phase_ = Phase::Idle;
  Clock::time_point deadline_{};
  Clock::time_point finalDeadline_{};
  Clock::time_point nextSend_{};
  Clock::duration interval_{};
  uint64_t modeEpoch_ = 0;
  std::size_t limit_ = 0;
  bool confirmed_ = false;
};

}  // 命名空间结束
