#pragma once

#include <optional>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "AGC.pb.h"
#include "AGCNumeric.hpp"
#include "AgvcStrategy.h"
#include "DataCenter.pb.h"

namespace AGC {

using Decimal = numeric::Decimal;

struct MemberDirectionConstraint {
  bool increaseBlocked{false};
  bool decreaseBlocked{false};
  std::optional<Decimal> publishedTargetKw;
  std::optional<Decimal> validMeasurementRaw;
};

struct ControlInput {
  bool hasCmdRaw{false};
  Decimal cmdRaw;
  std::unordered_map<std::string, Decimal> baseRawByTag;
  std::vector<bool> hasMemberMeasRaw;
  std::vector<Decimal> memberMeasRaw;
  std::vector<bool> memberMeasurementGood;
  // 周期分配的同一条绝对目标命令沿用首次确认的分配基准。
  // 未设置表示待确认，空向量表示按绝对总目标分配，非空表示按该实测基准分摊减量。
  std::optional<std::vector<Decimal>> periodicReductionBaselineKw;
  // 空向量沿用未配置参与条件的旧组口径；非空时仅 true 的可控成员参与分配。
  // 缺少索引按不可用处理，不能把掉线成员的最后量测当作被动出力。
  std::vector<bool> memberAvailable;
  // 检修限制独立于通信和量测资格，不移除仍然有效的有功量测。
  std::vector<bool> memberMaintenanceBlocked;
  // 未配置通信状态时，仍按原口径汇总不可控成员的出力。
  bool includePassiveMembersWithAvailability{false};
  // 成员外部方向闭锁：最近成功下发绝对值优先，首次使用有效量测。
  std::vector<MemberDirectionConstraint> memberDirectionConstraints;

  bool hasLastDesiredTotalKw{false};
  Decimal lastDesiredTotalKw;

  std::vector<bool> hasLastMemberTargetKw;
  std::vector<Decimal> lastMemberTargetKw;

  // 已确认的成员固定控制参数；缺少某个成员时沿用原始分配结果。
  AGCProto::GroupControlProfile controlProfile;
  std::vector<Decimal> integralMemoryKw;
  double controlPeriodSeconds{1.0};
  // 仅事件触发模式启用固定参数修正；周期分配模式保持纯分配。
  bool enableFeedbackCorrection{true};
  bool integralEnabled{true};
  bool hasDesiredTotalOverride{false};
  Decimal desiredTotalOverrideKw;
};

struct ControlOutput {
  Decimal totalMeasKw;
  Decimal desiredTotalKw;
  Decimal actualTargetKw;
  Decimal totalErrorKw;

  Decimal passiveKw;
  Decimal targetControllableKw;
  Decimal unallocatedKw;

  bool publishTotalMeas{false};
  bool publishTotalTarget{false};
  bool publishTotalError{false};

  std::vector<Decimal> memberTargetKw;
  std::vector<bool> memberPublish;
  std::vector<Decimal> memberPublishKw;
  std::optional<std::vector<Decimal>> periodicReductionBaselineKw;

  bool hasLastDesiredTotalKw{false};
  Decimal nextLastDesiredTotalKw;

  std::vector<bool> hasLastMemberTargetKw;
  std::vector<Decimal> nextLastMemberTargetKw;

  std::vector<Decimal> nextIntegralMemoryKw;

  // 只在整组写点和约束核对通过时用于发布和写后观察。
  uint64_t writePointRevision{0};
  std::optional<Decimal> detectedStepKw;
  std::optional<size_t> nextStepIndex;
};

struct DefaultPointOutput {
  Decimal theoreticalLowerKw;
  Decimal theoreticalUpperKw;
  Decimal dynamicLowerKw;
  Decimal dynamicUpperKw;
  DataCenterProto::Quality dynamicQuality{DataCenterProto::QUALITY_GOOD};
  size_t uncontrollableMemberCount{0};
  size_t missingUncontrollableMemberCount{0};
};

// 最近接受的绝对总目标与当前可调限值比较，缺目标或限值无效时状态未知。
struct DirectionBlockOutput {
  bool increaseBlocked{false};
  bool decreaseBlocked{false};
  DataCenterProto::Quality quality{DataCenterProto::QUALITY_BAD};
};

DirectionBlockOutput ComputeDirectionBlockOutput(
    const std::optional<Decimal> &acceptedTotalKw, const DefaultPointOutput &limits);

std::optional<Decimal> ComputeTotalMeasKw(
    const AGCProto::GroupConfig& config,
    const ControlInput& input,
    Decimal* totalMeasKwOut = nullptr);
DefaultPointOutput ComputeDefaultPointOutput(const AGCProto::GroupConfig& config, const ControlInput& input);
std::optional<ControlOutput> ComputeControlOutput(
    const AGCProto::GroupConfig& config,
    const ControlInput& input,
    const AGVC::WeightedStrategy& strategy);

}  // namespace AGC
