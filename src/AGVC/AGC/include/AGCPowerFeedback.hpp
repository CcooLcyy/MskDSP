#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "AGCControl.h"

namespace AGC {

// 与 RTU 后续关联轮询的窗口一致。源时标判断样本先后，单调时钟为等待兜底。
inline constexpr auto kPowerObservationWindow = std::chrono::seconds(30);
// 总实测允许跨一轮慢速抄读。此窗口不延长调节证据、关联标识或控制轮次。
inline constexpr auto kPowerTotalWindow = std::chrono::seconds(120);

inline bool WithinPowerWindow(int64_t timestampMs, int64_t nowMs, uint32_t validityMs,
                              std::chrono::seconds window) {
  return timestampMs > 0 && timestampMs <= nowMs &&
         (validityMs == 0 || nowMs - timestampMs < validityMs) &&
         std::chrono::milliseconds(nowMs - timestampMs) < window;
}

inline bool FreshPowerSample(int64_t timestampMs, int64_t nowMs, uint32_t validityMs = 0) {
  return WithinPowerWindow(timestampMs, nowMs, validityMs, kPowerObservationWindow);
}

inline bool FreshPowerTotalSample(int64_t timestampMs, int64_t nowMs, uint32_t validityMs = 0) {
  return WithinPowerWindow(timestampMs, nowMs, validityMs, kPowerTotalWindow);
}

struct PowerWriteGrid {
  Decimal stepKw;
  Decimal originalEncodedKw;
  uint32_t increaseSteps{0};
  uint32_t decreaseSteps{0};
};

struct PowerObservation {
  std::string token;
  int64_t sentAtMs{0};
  Decimal originalKw;
  // 同一轮补偿和回撤保持首次整数写入的基准及首次补偿幅度，不能按新标识清空。
  std::optional<PowerWriteGrid> writeGrid;
  bool invalidWriteGrid{false};
  std::optional<Decimal> firstAdjustedKw;

  void RecordWriteGrid(const DataCenterProto::AgcPowerFeedback &feedback, const Decimal &requestedKw);

  const Decimal &OriginalEncodedKw() const {
    return writeGrid ? writeGrid->originalEncodedKw : originalKw;
  }

  const Decimal &EncodedKw(const Decimal &publishedKw) const {
    return publishedKw == originalKw ? OriginalEncodedKw() : publishedKw;
  }
  // 只把同一量测源最近实际达到过的功率作为调节余量证据。
  int64_t beforeAtMs{0};
  Decimal beforeKw;
  uint32_t sourceConnId{0};
  std::string sourceTag;
  uint64_t routeRevision{0};
  int64_t observedAtMs{0};
  Decimal observedKw;
  bool stationary{false};
  bool interrupted{false};
  bool adjustmentConfirmed{false};

  // 本轮没有改写的成员必须有轮次开始后的实测，不能拿上一轮缓存凑出整组偏差。
  bool ObserveUnchanged(const Decimal &measured, int64_t timestampMs, int64_t nowMs) {
    if (!token.empty() || sentAtMs <= 0 || timestampMs <= sentAtMs ||
        timestampMs <= observedAtMs || !FreshPowerSample(timestampMs, nowMs)) return false;
    stationary = measured == originalKw || (!interrupted && observedAtMs > 0 && measured == observedKw);
    interrupted = false;
    observedAtMs = timestampMs;
    observedKw = measured;
    return true;
  }

  bool Accept(const DataCenterProto::PointUpdate &update, uint32_t groupId,
              const Decimal &measured, int64_t nowMs) {
    if (!update.has_agc_feedback() || update.dst_conn_id() != groupId ||
        update.quality() != DataCenterProto::QUALITY_GOOD ||
        (update.has_quality_flags() && update.quality_flags() != 0) ||
        update.src_conn_id() == 0 || update.src_tag().empty() ||
        !FreshPowerSample(sentAtMs, nowMs) || update.ts_ms() > nowMs ||
        update.ts_ms() < sentAtMs || update.ts_ms() <= observedAtMs ||
        update.ts_ms() <= beforeAtMs) {
      return false;
    }
    const auto &feedback = update.agc_feedback();
    if (token.empty() || feedback.token() != token || feedback.group_conn_id() != groupId ||
        feedback.measurement_tag() != update.dst_tag() || feedback.route_revision() == 0) {
      return false;
    }
    const bool sameSource = sourceConnId == update.src_conn_id() && sourceTag == update.src_tag();
    if (routeRevision != 0 && (routeRevision != feedback.route_revision() || !sameSource)) {
      return false;
    }
    if (!sameSource) beforeAtMs = 0;
    routeRevision = feedback.route_revision();
    sourceConnId = update.src_conn_id();
    sourceTag = update.src_tag();
    stationary = !interrupted && observedAtMs > 0 && measured == observedKw;
    interrupted = false;
    observedAtMs = update.ts_ms();
    observedKw = measured;
    return true;
  }
};

struct PowerFeedbackRound {
  uint64_t revision{0};
  Decimal desiredTotalKw;
  Decimal programmedTotalKw;
  std::chrono::steady_clock::time_point startedAt{};
  std::vector<PowerObservation> members;
  size_t published{0};
  size_t received{0};
  bool previouslyLinked{false};
  bool incomplete{false};
  bool adjustmentUsed{false};
  bool outstanding{false};
  bool closed{false};

  // 旧路由未验证过写后反馈，保持原路径。已验证的组换目标后不等首笔回读就保护新轮次。
  bool Tracking(uint64_t controlRevision) const {
    return revision == controlRevision && (previouslyLinked || received != 0 || adjustmentUsed);
  }
  bool Expired() const {
    return closed || std::chrono::steady_clock::now() - startedAt >= kPowerObservationWindow;
  }
  bool CanAdjust() const {
    return adjustmentUsed ? outstanding : (!incomplete && published != 0 && received == published);
  }
  bool HasConfirmedAdjustment() const {
    return outstanding && std::ranges::any_of(members, &PowerObservation::adjustmentConfirmed);
  }
};

struct PowerAdjustment {
  std::vector<bool> publish;
  std::vector<Decimal> targetsKw;
  std::optional<size_t> nextAllocationIndex;
};

std::optional<Decimal> MeasureGroupPowerKw(const AGCProto::GroupConfig &config,
                                           const ControlInput &input);

// 仅首次补偿允许扩大原目标。之后只允许将临时变化撤回至原目标。
std::optional<PowerAdjustment> PlanPowerAdjustment(
    const AGCProto::GroupConfig &config, const ControlInput &input,
    const PowerFeedbackRound &round, const std::vector<Decimal> &publishedKw,
    const Decimal &totalMeasuredKw, int64_t nowMs, const AGVC::WeightedStrategy &strategy,
    size_t firstAllocationIndex = 0);

}  // namespace AGC
