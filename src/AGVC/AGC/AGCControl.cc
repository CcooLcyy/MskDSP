#include "AGCControl.h"

#include <algorithm>
#include <cmath>
#include <expected>
#include <limits>
#include <string_view>

#include "AGCPowerFeedback.hpp"
#include "Logger.h"
#include "mskdsp/AgvcControlMode.hpp"

namespace AGC {
namespace {

using Error = numeric::DecimalError;

bool memberAvailable(const ControlInput &input, size_t index) {
  return input.memberAvailable.empty() ||
         (index < input.memberAvailable.size() && input.memberAvailable[index]);
}

bool memberMaintenanceBlocked(const ControlInput &input, size_t index) {
  return index < input.memberMaintenanceBlocked.size() && input.memberMaintenanceBlocked[index];
}

bool memberParticipates(const AGCProto::GroupConfig &config,
                        const ControlInput &input, size_t index) {
  return config.members(static_cast<int>(index)).controllable() &&
         memberAvailable(input, index) && !memberMaintenanceBlocked(input, index);
}

bool includePassiveMembers(const ControlInput &input) {
  return input.memberAvailable.empty() || input.includePassiveMembersWithAvailability;
}

bool hasValidMemberMeasurement(const ControlInput &input, size_t index) {
  return index < input.memberMeasurementGood.size() && input.memberMeasurementGood[index] &&
         index < input.hasMemberMeasRaw.size() && input.hasMemberMeasRaw[index] &&
         index < input.memberMeasRaw.size();
}

bool memberContributesMeasurement(const AGCProto::GroupConfig &config,
                                  const ControlInput &input, size_t index) {
  if (!config.members(static_cast<int>(index)).controllable()) return includePassiveMembers(input);
  return memberAvailable(input, index) &&
         (!memberMaintenanceBlocked(input, index) || hasValidMemberMeasurement(input, index));
}

std::expected<Decimal, Error> toPhysicalAbs(
    const AGCProto::SignalSpec &signal, const Decimal &raw) {
  auto scale = numeric::Scale(signal);
  if (!scale.has_value()) {
    return std::unexpected(scale.error());
  }
  auto offset = numeric::Offset(signal);
  if (!offset.has_value()) {
    return std::unexpected(offset.error());
  }
  return mskdsp::numeric::ApplyEngineering(raw, *scale, *offset);
}

std::expected<Decimal, Error> toPhysicalDelta(
    const AGCProto::SignalSpec &signal, const Decimal &rawDelta) {
  auto scale = numeric::Scale(signal);
  if (!scale.has_value()) {
    return std::unexpected(scale.error());
  }
  return rawDelta.Multiply(*scale);
}

std::expected<Decimal, Error> effectiveMemberMaxKw(
    const AGCProto::MemberConfig &member) {
  auto maximum = numeric::Maximum(member);
  if (!maximum.has_value()) {
    return std::unexpected(maximum.error());
  }
  auto capacity = numeric::Capacity(member);
  if (!capacity.has_value()) {
    return std::unexpected(capacity.error());
  }
  if (!maximum->IsZero()) {
    if (*capacity > numeric::Zero() && *maximum > *capacity) {
      return *capacity;
    }
    return *maximum;
  }
  return *capacity > numeric::Zero() ? *capacity : numeric::Zero();
}

const AGCProto::MemberControlProfile *findControlProfile(
    const AGCProto::GroupControlProfile &profile,
    const std::string &memberName) {
  for (const auto &member : profile.members()) {
    if (member.member_name() == memberName) {
      return &member;
    }
  }
  return nullptr;
}

std::expected<Decimal, Error> clampToMemberLimits(
    const AGCProto::MemberConfig &member, const Decimal &value) {
  auto minimum = numeric::Minimum(member);
  if (!minimum.has_value()) {
    return std::unexpected(minimum.error());
  }
  auto maximum = effectiveMemberMaxKw(member);
  if (!maximum.has_value()) {
    return std::unexpected(maximum.error());
  }
  auto result = value;
  if (result > *maximum) {
    result = *maximum;
  }
  if (result < *minimum) {
    result = *minimum;
  }
  return result;
}

std::expected<Decimal, Error> computeTotalMeasKw(
    const AGCProto::GroupConfig &config, const ControlInput &input) {
  Decimal total;
  const auto memberCount = static_cast<size_t>(config.members_size());
  for (size_t index = 0; index < memberCount; ++index) {
    if (!memberContributesMeasurement(config, input, index)) {
      continue;
    }
    if (index >= input.memberMeasRaw.size() ||
        index >= input.hasMemberMeasRaw.size() ||
        !input.hasMemberMeasRaw[index]) {
      continue;
    }
    auto measured = toPhysicalAbs(
        config.members(static_cast<int>(index)).p_meas(),
        input.memberMeasRaw[index]);
    if (!measured.has_value()) {
      return std::unexpected(measured.error());
    }
    auto next = total.Add(*measured);
    if (!next.has_value()) {
      return std::unexpected(next.error());
    }
    total = *next;
  }
  return total;
}

void logCalculationError(const AGCProto::GroupConfig &config,
                         std::string_view stage, Error error) {
  LOG_ERROR("AGC 十进制控制计算失败: group_name={}, 阶段={}, 原因={}",
            config.group_name(), stage,
            mskdsp::numeric::DecimalErrorMessage(error));
}

// 先将基准值限制在成员范围内，再按剩余调节空间分摊与总目标的差额。
std::expected<void, Error> rebalanceAllocationWithinBounds(
    const Decimal &target, const AGVC::WeightedStrategy &strategy,
    const std::vector<AGVC::DecimalAllocationMember> &bounds,
    AGVC::DecimalAllocationOutput *allocation) {
  Decimal assigned;
  for (size_t i = 0; i < bounds.size(); ++i) {
    auto &value = allocation->values[i];
    value = std::clamp(value, bounds[i].min, bounds[i].max);
    auto next = assigned.Add(value);
    if (!next) return std::unexpected(next.error());
    assigned = *next;
  }
  auto remaining = target.Subtract(assigned);
  if (!remaining) return std::unexpected(remaining.error());
  allocation->unallocated = *remaining;
  if (remaining->IsZero()) return {};

  const bool increasing = *remaining > numeric::Zero();
  const auto magnitude = increasing ? remaining : numeric::Negate(*remaining);
  if (!magnitude) return std::unexpected(magnitude.error());
  std::vector<AGVC::DecimalAllocationMember> headroom;
  headroom.reserve(bounds.size());
  for (size_t i = 0; i < bounds.size(); ++i) {
    const auto space = increasing ? bounds[i].max.Subtract(allocation->values[i])
                                  : allocation->values[i].Subtract(bounds[i].min);
    if (!space) return std::unexpected(space.error());
    headroom.push_back({.weight = bounds[i].weight, .min = Decimal{}, .max = *space});
  }
  const auto adjustment = strategy.AllocateDecimal(*magnitude, headroom);
  if (!adjustment) return std::unexpected(adjustment.error());
  for (size_t i = 0; i < bounds.size(); ++i) {
    const auto next = increasing ? allocation->values[i].Add(adjustment->values[i])
                                 : allocation->values[i].Subtract(adjustment->values[i]);
    if (!next) return std::unexpected(next.error());
    allocation->values[i] = *next;
  }
  const auto unallocated = increasing ? std::expected<Decimal, Error>(adjustment->unallocated)
                                      : numeric::Negate(adjustment->unallocated);
  if (!unallocated) return std::unexpected(unallocated.error());
  allocation->unallocated = *unallocated;
  return {};
}

std::expected<AGVC::DecimalAllocationOutput, Error> allocateFromMeasurements(
    const Decimal &target, const AGVC::WeightedStrategy &strategy,
    const std::vector<AGVC::DecimalAllocationMember> &bounds,
    const std::vector<size_t> &memberIndexes, const std::vector<Decimal> &baselineKw) {
  AGVC::DecimalAllocationOutput allocation;
  allocation.values.reserve(memberIndexes.size());
  for (const auto index : memberIndexes) {
    allocation.values.push_back(baselineKw[index]);
  }
  // 分配器按同一权重分摊减量，每个成员最多减到自身下限。
  const auto result = rebalanceAllocationWithinBounds(target, strategy, bounds, &allocation);
  if (!result) return std::unexpected(result.error());
  return allocation;
}

}  // namespace

DirectionBlockOutput ComputeDirectionBlockOutput(
    const std::optional<Decimal> &acceptedTotalKw, const DefaultPointOutput &limits) {
  if (!acceptedTotalKw || limits.dynamicQuality != DataCenterProto::QUALITY_GOOD) {
    return {};
  }
  return {
      .increaseBlocked = *acceptedTotalKw >= limits.dynamicUpperKw,
      .decreaseBlocked = *acceptedTotalKw <= limits.dynamicLowerKw,
      .quality = DataCenterProto::QUALITY_GOOD,
  };
}

std::optional<Decimal> ComputeTotalMeasKw(
    const AGCProto::GroupConfig &config, const ControlInput &input,
    Decimal *totalMeasKwOut) {
  if (!config.has_outputs() || !config.outputs().has_p_total_meas() ||
      config.outputs().p_total_meas().tag().empty()) {
    return std::nullopt;
  }
  auto total = MeasureGroupPowerKw(config, input);
  if (total && totalMeasKwOut != nullptr) *totalMeasKwOut = *total;
  return total;
}

std::optional<Decimal> MeasureGroupPowerKw(
    const AGCProto::GroupConfig &config, const ControlInput &input) {
  const auto total = computeTotalMeasKw(config, input);
  if (!total.has_value()) {
    logCalculationError(config, "汇总成员量测", total.error());
    return std::nullopt;
  }
  return *total;
}

void PowerObservation::RecordWriteGrid(const DataCenterProto::AgcPowerFeedback &feedback,
                                       const Decimal &requestedKw) {
  if (invalidWriteGrid) return;
  if (!feedback.has_write_grid()) {
    // 旧链路无步长，已有整数写点的轮次不能在中途改用连续分配。
    invalidWriteGrid = writeGrid.has_value();
    return;
  }
  const auto &grid = feedback.write_grid();
  const auto step = Decimal::Parse(grid.step_decimal());
  const auto encoded = Decimal::Parse(grid.setpoint_decimal());
  const uint64_t span = static_cast<uint64_t>(grid.increase_steps()) + grid.decrease_steps();
  invalidWriteGrid = true;
  if (!step || *step <= Decimal{} || !encoded ||
      (span != std::numeric_limits<uint16_t>::max() && span != std::numeric_limits<uint32_t>::max())) return;
  const auto difference = encoded->AbsoluteDifference(requestedKw);
  if (!difference) return;
  const auto twice = difference->Add(*difference);
  if (!twice || *twice > *step) return;

  if (!writeGrid) {
    if (firstAdjustedKw || requestedKw != originalKw) return;
    writeGrid = PowerWriteGrid{*step, *encoded, grid.increase_steps(), grid.decrease_steps()};
  } else {
    // 从原始码的可减步数推回本次设点，拒绝同一路由下倍率、偏移或位宽的变化。
    if (writeGrid->stepKw != *step ||
        static_cast<uint64_t>(writeGrid->increaseSteps) + writeGrid->decreaseSteps != span) return;
    const auto moved = Decimal::FromInt64(static_cast<int64_t>(grid.decrease_steps()) - writeGrid->decreaseSteps);
    if (!moved) return;
    const auto delta = step->Multiply(*moved);
    if (!delta) return;
    const auto expected = writeGrid->originalEncodedKw.Add(*delta);
    if (!expected || *expected != *encoded) return;
  }
  invalidWriteGrid = false;
}

namespace {

// 对差值放大后再比较，避免对很小的写点步长做除法时舍入放宽判据。
std::optional<Decimal> tenfoldDifference(const Decimal &a, const Decimal &b) {
  const auto difference = a.AbsoluteDifference(b);
  const auto ten = Decimal::FromInt64(10);
  if (!difference || !ten) return std::nullopt;
  const auto scaled = difference->Multiply(*ten);
  if (!scaled) return std::nullopt;
  return *scaled;
}

bool insideEncodedStep(const Decimal &value, const PowerWriteGrid &grid) {
  const auto distance = value.AbsoluteDifference(grid.originalEncodedKw);
  if (!distance) return false;
  const auto twice = distance->Add(*distance);
  return twice && *twice < grid.stepKw;
}

// 仅在本轮整组写后确认与预识别完全一致时，允许用同档小幅波动代替精确到位。
// 任一台缺乏证据时，整组仍按原有稳定和候选规则处理。
bool useNearSteadyFeedback(const AGCProto::GroupConfig &config, const ControlInput &input,
                           const PowerFeedbackRound &round, const std::vector<Decimal> &publishedKw,
                           int64_t nowMs) {
  if (!round.writePointRevision || !round.detectedStepKw || *round.detectedStepKw <= Decimal{} ||
      round.adjustmentUsed || round.closed || round.published != round.members.size() ||
      round.received != round.published || config.control_mode() != AGCProto::CONTROL_MODE_PI_EVENT ||
      config.p_cmd().mode() != AGCProto::VALUE_MODE_ABSOLUTE) return false;
  bool needsTolerance = false;
  for (size_t i = 0; i < round.members.size(); ++i) {
    const auto &member = config.members(static_cast<int>(i));
    const auto &sample = round.members[i];
    if (!memberParticipates(config, input, i) || member.p_set().mode() != AGCProto::VALUE_MODE_ABSOLUTE ||
        sample.token.empty() || !sample.routeRevision || !sample.writeGrid || sample.invalidWriteGrid ||
        sample.writeGrid->stepKw != *round.detectedStepKw || sample.originalKw != publishedKw[i] ||
        !insideEncodedStep(publishedKw[i], *sample.writeGrid)) {
      return false;
    }
    // 原分配已经最优时仍可能发布连续值，实际到位按 RTU 确认的整数码判断。
    if (sample.stationary && sample.observedKw == sample.OriginalEncodedKw()) continue;
    if (!FreshPowerSample(sample.previousObservedAtMs, nowMs, member.measurement_validity_ms()) ||
        !insideEncodedStep(sample.previousObservedKw, *sample.writeGrid) ||
        !insideEncodedStep(sample.observedKw, *sample.writeGrid)) return false;
    const auto movement = tenfoldDifference(sample.observedKw, sample.previousObservedKw);
    if (!movement || *movement > *round.detectedStepKw) return false;
    needsTolerance = true;
  }
  return needsTolerance;
}

// 量值、步长均为非负工程量。除法末位可能四舍五入到下一整数，乘回后须严格不超额。
std::optional<Decimal> wholeSteps(const Decimal &amount, const Decimal &step) {
  if (amount < step) return Decimal{};
  const auto ratio = amount.Divide(step);
  if (!ratio) return std::nullopt;
  const auto count = ratio->Quantize(0, mskdsp::numeric::RoundingMode::kTowardZero);
  if (!count) return std::nullopt;
  auto result = step.Multiply(*count);
  if (!result) return std::nullopt;
  if (*result > amount) result = result->Subtract(step);
  if (!result) return std::nullopt;
  return *result;
}

// 先保留各成员权重份额的整数步，再按不足一步的比例从大到小分配余量。
// 处理 32 位寄存器时也只按成员遍历，不逐个枚举可写整数码。
bool distributeWholeSteps(const PowerFeedbackRound &round,
                          const std::vector<AGVC::DecimalAllocationMember> &bounds,
                          size_t firstIndex, std::vector<Decimal> &amounts,
                          std::optional<size_t> &nextIndex) {
  struct Share {
    size_t index;
    Decimal fraction;
  };
  std::vector<Share> shares;
  Decimal remainder;
  for (size_t n = 0; n < amounts.size(); ++n) {
    const size_t i = (firstIndex + n) % amounts.size();
    if (bounds[i].max.IsZero() || !round.members[i].writeGrid) continue;
    const auto &step = round.members[i].writeGrid->stepKw;
    const auto whole = wholeSteps(amounts[i], step);
    if (!whole) return false;
    const auto tail = amounts[i].Subtract(*whole);
    if (!tail) return false;
    const auto sum = remainder.Add(*tail);
    const auto fraction = tail->Divide(step);
    if (!sum || !fraction) return false;
    remainder = *sum;
    amounts[i] = *whole;
    if (*whole < bounds[i].max) shares.push_back({i, *fraction});
  }
  if (remainder.IsZero()) return true;
  std::stable_sort(shares.begin(), shares.end(), [](const Share &a, const Share &b) {
    return a.fraction > b.fraction;
  });
  // 混合步长时，粗步长成员用不掉的余量可继续分给细步长成员。
  for (bool fill : {false, true}) {
    for (const auto &share : shares) {
      const auto i = share.index;
      const auto &step = round.members[i].writeGrid->stepKw;
      if (remainder < step) continue;
      const auto room = bounds[i].max.Subtract(amounts[i]);
      if (!room) return false;
      if (*room < step) continue;
      const auto extra = wholeSteps(fill ? std::min(*room, remainder) : step, step);
      if (!extra) return false;
      const auto amount = amounts[i].Add(*extra);
      const auto left = remainder.Subtract(*extra);
      if (!amount || !left) return false;
      amounts[i] = *amount;
      remainder = *left;
      nextIndex = (i + 1) % amounts.size();
      if (remainder.IsZero()) return true;
    }
  }
  return true;
}

}  // namespace

bool PowerObservation::ConfirmsAdjustment(const Decimal &encoded, const Decimal &measured) const {
  const auto &base = OriginalEncodedKw();
  const auto &prior = AdjustmentBaselineKw();
  if (!((encoded > base && measured > std::max(base, prior)) ||
        (encoded < base && measured < std::min(base, prior)))) return false;
  if (prior == base) return true;
  // 近稳时不能把补偿前已有的静差或同等幅度的测量抖动算作补偿生效。
  const auto change = tenfoldDifference(measured, prior);
  return writeGrid && !invalidWriteGrid && change && *change > writeGrid->stepKw;
}

std::optional<PowerAdjustment> PlanPowerAdjustment(
    const AGCProto::GroupConfig &config, const ControlInput &input,
    const PowerFeedbackRound &round, const std::vector<Decimal> &publishedKw,
    const Decimal &totalMeasuredKw, int64_t nowMs, const AGVC::WeightedStrategy &strategy,
    size_t firstAllocationIndex) {
  const auto count = static_cast<size_t>(config.members_size());
  if (round.members.size() != count || publishedKw.size() != count ||
      (!round.adjustmentUsed && round.incomplete)) return std::nullopt;
  auto gap = round.desiredTotalKw.Subtract(totalMeasuredKw);
  if (!gap) return std::nullopt;
  const bool nearSteady = useNearSteadyFeedback(config, input, round, publishedKw, nowMs);
  for (size_t index = 0; index < count; ++index) {
    if (!memberParticipates(config, input, index)) continue;
    const auto &sample = round.members[index];
    if (!hasValidMemberMeasurement(input, index)) return std::nullopt;
    const auto &member = config.members(static_cast<int>(index));
    const auto measured = toPhysicalAbs(member.p_meas(), input.memberMeasRaw[index]);
    if (!measured) return std::nullopt;
    if (!round.adjustmentUsed) {
      // 量测仍在跟随、缺少本轮样本或其后收到不同的普通量测时，继续观察。
      if ((!sample.stationary && !nearSteady) || sample.interrupted || *measured != sample.observedKw ||
          !FreshPowerSample(sample.observedAtMs, nowMs, member.measurement_validity_ms())) {
        return std::nullopt;
      }
      continue;
    }
    // 估计临时补偿尚未体现在实测中的部分。原来落后的设备恢复时，
    // 即使补偿设备尚在爬坡也可以提前撤回，不等总实测超过目标。
    if ((round.closed && !sample.adjustmentConfirmed) ||
        (!sample.firstAdjustedKw && publishedKw[index] == sample.originalKw)) continue;
    const auto &base = sample.OriginalEncodedKw();
    const auto &current = sample.EncodedKw(publishedKw[index]);
    const auto applied = current.Subtract(base);
    const auto initial = sample.firstAdjustedKw.value_or(current).Subtract(base);
    const auto measuredChange = measured->Subtract(sample.AdjustmentBaselineKw());
    if (!applied || !initial || !measuredChange) return std::nullopt;
    // 用首次补偿幅度作为可见量的边界。回撤已发、出力仍滞后时 pending 可与补偿反向，
    // 即使该台已经回到原设点，也须抵扣这部分尚未反映在总实测中的回撤。
    const auto visible = std::clamp(*measuredChange, std::min(*initial, numeric::Zero()),
                                    std::max(*initial, numeric::Zero()));
    const auto pending = applied->Subtract(visible);
    if (!pending) return std::nullopt;
    // 超时不再推定补偿仍会继续爬坡，但要保留已确认补偿中尚未回填的反向撤回。
    if (round.closed && ((*initial > Decimal{} && *pending >= Decimal{}) ||
                         (*initial < Decimal{} && *pending <= Decimal{}))) continue;
    gap = gap->Subtract(*pending);
    if (!gap) return std::nullopt;
  }
  if (gap->IsZero()) return std::nullopt;
  const bool up = *gap > numeric::Zero();
  const auto magnitude = numeric::Absolute(*gap);
  const auto seconds = Decimal::FromDouble(input.controlPeriodSeconds);
  if (!magnitude || !seconds || *seconds < numeric::Zero()) return std::nullopt;
  if (nearSteady && *magnitude < *round.detectedStepKw) return std::nullopt;

  const bool requireGrid = std::ranges::any_of(round.members, [](const PowerObservation &sample) {
    return sample.writeGrid.has_value() || sample.invalidWriteGrid;
  });
  std::vector<AGVC::DecimalAllocationMember> bounds(count);
  for (size_t index = 0; index < count; ++index) {
    const auto &member = config.members(static_cast<int>(index));
    const auto &sample = round.members[index];
    const auto &current = sample.EncodedKw(publishedKw[index]);
    if (sample.token.empty() || !memberParticipates(config, input, index) || !member.has_p_set() ||
        member.p_set().mode() == AGCProto::VALUE_MODE_DELTA) continue;
    if (requireGrid && (!sample.writeGrid || sample.invalidWriteGrid)) continue;
    if (round.closed && !sample.adjustmentConfirmed) continue;
    if (!round.adjustmentUsed &&
        ((!nearSteady && sample.observedKw != current) ||
         !FreshPowerSample(sample.beforeAtMs, nowMs, member.measurement_validity_ms()))) continue;
    if (index < input.memberDirectionConstraints.size()) {
      const auto &constraint = input.memberDirectionConstraints[index];
      if (up ? constraint.increaseBlocked : constraint.decreaseBlocked) continue;
    }
    // 按最近实际可达功率限制补偿；撤回只能到最初设定，不能反向追加。
    const auto limit = clampToMemberLimits(member, round.adjustmentUsed ? sample.OriginalEncodedKw() : sample.beforeKw);
    if (!limit) return std::nullopt;
    auto room = up ? limit->Subtract(current) : current.Subtract(*limit);
    if (!room || *room <= numeric::Zero()) continue;
    if (const auto *profile = findControlProfile(input.controlProfile, member.member_name())) {
      const auto step = numeric::MaximumStep(*profile);
      const auto ramp = numeric::MaximumRamp(*profile);
      if (!step || !ramp) return std::nullopt;
      if (*step > numeric::Zero()) *room = std::min(*room, *step);
      if (*ramp > numeric::Zero()) {
        const auto delta = ramp->Multiply(*seconds);
        if (!delta) return std::nullopt;
        *room = std::min(*room, *delta);
      }
    }
    if (sample.writeGrid) {
      const auto &grid = *sample.writeGrid;
      if (!round.adjustmentUsed) {
        const auto steps = Decimal::FromInt64(up ? grid.increaseSteps : grid.decreaseSteps);
        if (!steps) return std::nullopt;
        const auto range = grid.stepKw.Multiply(*steps);
        if (!range) return std::nullopt;
        *room = std::min(*room, *range);
        if (nearSteady) *room = std::min(*room, grid.stepKw);
      }
      const auto usable = wholeSteps(*room, grid.stepKw);
      if (!usable) return std::nullopt;
      if (usable->IsZero()) continue;
      *room = *usable;
    }
    const auto weight = numeric::Weight(member);
    const auto capacity = numeric::Capacity(member);
    if (!weight || !capacity) return std::nullopt;
    bounds[index] = {.weight = *weight > numeric::Zero() ? *weight : *capacity,
                     .min = Decimal{}, .max = *room};
  }
  auto allocation = strategy.AllocateDecimal(*magnitude, bounds);
  if (!allocation || allocation->unallocated == *magnitude) return std::nullopt;
  PowerAdjustment plan{.publish = std::vector<bool>(count, false), .targetsKw = publishedKw};
  if (requireGrid && !distributeWholeSteps(round, bounds, firstAllocationIndex, allocation->values,
                                           plan.nextAllocationIndex)) return std::nullopt;
  bool changed = false;
  for (size_t index = 0; index < count; ++index) {
    const auto &amount = allocation->values[index];
    if (amount.IsZero()) continue;
    const auto &sample = round.members[index];
    const auto &current = sample.EncodedKw(publishedKw[index]);
    const auto target = up ? current.Add(amount) : current.Subtract(amount);
    if (!target) return std::nullopt;
    // 回到初始整数码时恢复原工程目标，保留初次舍入前的命令语义和设点判重基准。
    plan.targetsKw[index] = *target == sample.OriginalEncodedKw() ? sample.originalKw : *target;
    plan.publish[index] = true;
    changed = true;
  }
  if (!changed) return std::nullopt;
  if (nearSteady) {
    LOG_INFO("AGC 按整组同档连续实测生成单档补偿: group_name={}, 写点版本={}, 步长_kw={}, 偏差_kw={}",
             config.group_name(), round.writePointRevision, round.detectedStepKw->ToFixedString(), gap->ToFixedString());
  }
  return plan;
}

DefaultPointOutput ComputeDefaultPointOutput(
    const AGCProto::GroupConfig &config, const ControlInput &input) {
  DefaultPointOutput out;
  const auto memberCount = static_cast<size_t>(config.members_size());
  const bool hasParticipationInputs = !input.memberAvailable.empty() || !input.memberMaintenanceBlocked.empty();
  for (size_t index = 0; index < memberCount; ++index) {
    const auto &member = config.members(static_cast<int>(index));
    const bool maintenanceFixed = member.controllable() && memberMaintenanceBlocked(input, index) &&
                                  memberAvailable(input, index);
    if (member.controllable()) {
      auto minimum = numeric::Minimum(member);
      auto maximum = effectiveMemberMaxKw(member);
      if (!minimum.has_value() || !maximum.has_value()) {
        logCalculationError(config, "计算默认上下限",
                            !minimum.has_value() ? minimum.error()
                                                 : maximum.error());
        out.dynamicQuality = DataCenterProto::QUALITY_BAD;
        continue;
      }
      auto lower = out.theoreticalLowerKw.Add(*minimum);
      auto upper = out.theoreticalUpperKw.Add(*maximum);
      if (!lower.has_value() || !upper.has_value()) {
        logCalculationError(config, "汇总默认上下限",
                            !lower.has_value() ? lower.error()
                                               : upper.error());
        out.dynamicQuality = DataCenterProto::QUALITY_BAD;
        continue;
      }
      out.theoreticalLowerKw = *lower;
      out.theoreticalUpperKw = *upper;
      if (hasParticipationInputs && memberParticipates(config, input, index)) {
        auto dynamicLower = out.dynamicLowerKw.Add(*minimum);
        auto dynamicUpper = out.dynamicUpperKw.Add(*maximum);
        if (dynamicLower.has_value() && dynamicUpper.has_value()) {
          out.dynamicLowerKw = *dynamicLower;
          out.dynamicUpperKw = *dynamicUpper;
        } else {
          out.dynamicQuality = DataCenterProto::QUALITY_BAD;
        }
      }
      if (!maintenanceFixed) continue;
    } else if (!includePassiveMembers(input)) {
      continue;
    }
    ++out.uncontrollableMemberCount;
    if ((!maintenanceFixed || hasValidMemberMeasurement(input, index)) &&
        index < input.memberMeasRaw.size() &&
        index < input.hasMemberMeasRaw.size() &&
        input.hasMemberMeasRaw[index]) {
      auto measured = toPhysicalAbs(member.p_meas(),
                                    input.memberMeasRaw[index]);
      if (measured.has_value()) {
        auto lower = out.dynamicLowerKw.Add(*measured);
        auto upper = out.dynamicUpperKw.Add(*measured);
        if (lower.has_value() && upper.has_value()) {
          out.dynamicLowerKw = *lower;
          out.dynamicUpperKw = *upper;
          continue;
        }
      }
    }
    ++out.missingUncontrollableMemberCount;
  }

  // 旧组叠加固定可控容量；配置参与条件的组逐成员汇总当前可用容量。
  auto lower = out.dynamicLowerKw.Add(hasParticipationInputs ? Decimal{} : out.theoreticalLowerKw);
  auto upper = out.dynamicUpperKw.Add(hasParticipationInputs ? Decimal{} : out.theoreticalUpperKw);
  if (lower.has_value() && upper.has_value()) {
    out.dynamicLowerKw = *lower;
    out.dynamicUpperKw = *upper;
  } else {
    out.dynamicQuality = DataCenterProto::QUALITY_BAD;
  }
  if (out.dynamicQuality != DataCenterProto::QUALITY_BAD) {
    out.dynamicQuality = out.missingUncontrollableMemberCount == 0
                             ? DataCenterProto::QUALITY_GOOD
                             : DataCenterProto::QUALITY_BAD;
  }
  return out;
}

std::optional<ControlOutput> ComputeControlOutput(
    const AGCProto::GroupConfig &config, const ControlInput &input,
    const AGVC::WeightedStrategy &strategy) {
  if (!config.has_p_cmd() || !config.p_cmd().has_signal()) {
    LOG_DEBUG("AGC 控制计算跳过: group_name={}, 原因=缺少总设定点配置",
              config.group_name());
    return std::nullopt;
  }
  if (!input.hasCmdRaw && !input.hasDesiredTotalOverride) {
    LOG_DEBUG("AGC 控制计算跳过: group_name={}, 原因=尚未收到总设定输入",
              config.group_name());
    return std::nullopt;
  }

  const auto memberCount = static_cast<size_t>(config.members_size());
  if (memberCount == 0) {
    LOG_WARNING("AGC 控制计算跳过: group_name={}, 原因=成员列表为空",
                config.group_name());
    return std::nullopt;
  }

  ControlOutput out;
  out.memberTargetKw.assign(memberCount, Decimal{});
  out.memberPublish.assign(memberCount, false);
  out.memberPublishKw.assign(memberCount, Decimal{});

  std::vector<Decimal> measuredKw(memberCount);
  for (size_t index = 0; index < memberCount; ++index) {
    if (!memberContributesMeasurement(config, input, index)) {
      continue;
    }
    if (index >= input.memberMeasRaw.size() ||
        index >= input.hasMemberMeasRaw.size() ||
        !input.hasMemberMeasRaw[index]) {
      continue;
    }
    auto measured = toPhysicalAbs(
        config.members(static_cast<int>(index)).p_meas(),
        input.memberMeasRaw[index]);
    if (!measured.has_value()) {
      logCalculationError(config, "换算成员量测", measured.error());
      return std::nullopt;
    }
    measuredKw[index] = *measured;
  }

  auto totalMeasured = computeTotalMeasKw(config, input);
  if (!totalMeasured.has_value()) {
    logCalculationError(config, "汇总成员量测", totalMeasured.error());
    return std::nullopt;
  }
  out.totalMeasKw = *totalMeasured;

  const auto &command = config.p_cmd();
  auto commandKw = command.mode() == AGCProto::VALUE_MODE_DELTA
                       ? toPhysicalDelta(command.signal(), input.cmdRaw)
                       : toPhysicalAbs(command.signal(), input.cmdRaw);
  if (!commandKw.has_value()) {
    logCalculationError(config, "换算总设定输入", commandKw.error());
    return std::nullopt;
  }

  auto desiredTotalKw = *commandKw;
  if (command.mode() == AGCProto::VALUE_MODE_DELTA) {
    auto baseKw = out.totalMeasKw;
    switch (command.delta_base()) {
      case AGCProto::DELTA_BASE_LAST_TARGET:
        if (input.hasLastDesiredTotalKw) {
          baseKw = input.lastDesiredTotalKw;
        }
        break;
      case AGCProto::DELTA_BASE_BASE_TAG: {
        const auto iterator = input.baseRawByTag.find(command.base_tag());
        if (iterator != input.baseRawByTag.end()) {
          auto converted = toPhysicalAbs(command.signal(), iterator->second);
          if (!converted.has_value()) {
            logCalculationError(config, "换算增量基准", converted.error());
            return std::nullopt;
          }
          baseKw = *converted;
        }
        break;
      }
      case AGCProto::DELTA_BASE_CURRENT_MEAS:
      case AGCProto::DELTA_BASE_UNSPECIFIED:
      default:
        break;
    }
    auto combined = baseKw.Add(*commandKw);
    if (!combined.has_value()) {
      logCalculationError(config, "叠加增量目标", combined.error());
      return std::nullopt;
    }
    desiredTotalKw = *combined;
  }
  if (input.hasDesiredTotalOverride) {
    desiredTotalKw = input.desiredTotalOverrideKw;
  }
  out.desiredTotalKw = desiredTotalKw;
  auto totalError = desiredTotalKw.Subtract(out.totalMeasKw);
  if (!totalError.has_value()) {
    logCalculationError(config, "计算总偏差", totalError.error());
    return std::nullopt;
  }
  out.totalErrorKw = *totalError;

  if (config.has_outputs() && config.outputs().has_p_total_meas() &&
      !config.outputs().p_total_meas().tag().empty()) {
    out.publishTotalMeas = true;
  }

  for (size_t index = 0; index < memberCount; ++index) {
    if (!memberContributesMeasurement(config, input, index)) continue;
    if (config.members(static_cast<int>(index)).controllable() && !memberMaintenanceBlocked(input, index)) {
      continue;
    }
    auto next = out.passiveKw.Add(measuredKw[index]);
    if (!next.has_value()) {
      logCalculationError(config, "汇总不可控出力", next.error());
      return std::nullopt;
    }
    out.passiveKw = *next;
  }
  std::vector<size_t> controllableIndexes;
  std::vector<AGVC::DecimalAllocationMember> allocationMembers;
  std::vector<AGVC::DecimalAllocationMember> directionBounds;
  const bool hasDirectionInputs = !input.memberDirectionConstraints.empty();
  std::vector<std::optional<AGVC::DecimalAllocationMember>> constrainedBounds(hasDirectionInputs ? memberCount : 0);
  bool hasDirectionLimits = false;
  controllableIndexes.reserve(memberCount);
  allocationMembers.reserve(memberCount);
  if (hasDirectionInputs) directionBounds.reserve(memberCount);
  for (size_t index = 0; index < memberCount; ++index) {
    const auto &member = config.members(static_cast<int>(index));
    if (!memberParticipates(config, input, index)) {
      continue;
    }
    auto weight = numeric::Weight(member);
    auto capacity = numeric::Capacity(member);
    auto minimum = numeric::Minimum(member);
    auto maximum = effectiveMemberMaxKw(member);
    if (!weight.has_value() || !capacity.has_value() ||
        !minimum.has_value() || !maximum.has_value()) {
      const auto error = !weight.has_value() ? weight.error()
                         : !capacity.has_value() ? capacity.error()
                         : !minimum.has_value() ? minimum.error()
                                                : maximum.error();
      logCalculationError(config, "读取成员分配参数", error);
      return std::nullopt;
    }
    const AGVC::DecimalAllocationMember ordinaryBounds{
        .weight = *weight > numeric::Zero()
                      ? *weight
                      : (*capacity > numeric::Zero() ? *capacity
                                                     : numeric::One()),
        .min = *minimum,
        .max = *maximum,
    };
    auto effectiveBounds = ordinaryBounds;
    if (index < input.memberDirectionConstraints.size()) {
      const auto &constraint = input.memberDirectionConstraints[index];
      if (constraint.increaseBlocked || constraint.decreaseBlocked) {
        auto anchor = constraint.publishedTargetKw;
        if (!anchor && constraint.validMeasurementRaw) {
          const auto measured = toPhysicalAbs(member.p_meas(), *constraint.validMeasurementRaw);
          if (!measured) {
            logCalculationError(config, "换算成员方向闭锁量测边界", measured.error());
            return std::nullopt;
          }
          anchor = *measured;
        }
        if (anchor) {
          if (constraint.increaseBlocked) effectiveBounds.max = std::min(effectiveBounds.max, *anchor);
          if (constraint.decreaseBlocked) effectiveBounds.min = std::max(effectiveBounds.min, *anchor);
        }
        if (!anchor || effectiveBounds.min > effectiveBounds.max) {
          LOG_DEBUG("AGC 暂不下发方向闭锁成员设点: group_name={}, member_name={}, 原因={}",
                    config.group_name(), member.member_name(), anchor ? "方向边界与静态范围冲突" : "缺少有效量测或成功下发值");
          if (anchor) {
            const auto fixedOutput = out.passiveKw.Add(*anchor);
            if (!fixedOutput) {
              logCalculationError(config, "汇总方向闭锁成员固定出力", fixedOutput.error());
              return std::nullopt;
            }
            out.passiveKw = *fixedOutput;
          }
          continue;
        }
        constrainedBounds[index] = effectiveBounds;
        hasDirectionLimits = true;
      }
    }
    controllableIndexes.emplace_back(index);
    allocationMembers.push_back(ordinaryBounds);
    if (hasDirectionInputs) directionBounds.push_back(effectiveBounds);
  }

  const auto controllableTarget = desiredTotalKw.Subtract(out.passiveKw);
  if (!controllableTarget) {
    logCalculationError(config, "计算可控目标", controllableTarget.error());
    return std::nullopt;
  }
  out.targetControllableKw = *controllableTarget;
  if (config.control_mode() == AGVC::kPeriodicAllocation<AGCProto::ControlMode> &&
      command.mode() != AGCProto::VALUE_MODE_DELTA && !input.hasDesiredTotalOverride) {
    out.periodicReductionBaselineKw = input.periodicReductionBaselineKw;
    if (!out.periodicReductionBaselineKw && !controllableIndexes.empty()) {
      bool hasValidMeasurements = true;
      for (size_t index = 0; index < memberCount; ++index) {
        if (memberContributesMeasurement(config, input, index) && !hasValidMemberMeasurement(input, index)) {
          hasValidMeasurements = false;
          break;
        }
      }
      if (hasValidMeasurements) {
        out.periodicReductionBaselineKw.emplace();
        if (out.totalErrorKw < numeric::Zero()) {
          *out.periodicReductionBaselineKw = measuredKw;
          LOG_DEBUG("AGC 周期分配按实测分摊减量: group_name={}, 实测总功率_kw={}, 目标总功率_kw={}",
                    config.group_name(), out.totalMeasKw.ToFixedString(), desiredTotalKw.ToFixedString());
        }
      }
    }
  }
  const auto &baseline = out.periodicReductionBaselineKw;
  auto allocation = baseline && !baseline->empty()
                        ? allocateFromMeasurements(out.targetControllableKw, strategy, allocationMembers,
                                                   controllableIndexes, *baseline)
                        : strategy.AllocateDecimal(out.targetControllableKw, allocationMembers);
  if (!input.memberAvailable.empty() || !input.memberMaintenanceBlocked.empty()) {
    LOG_DEBUG("AGC 按成员参与条件分配: group_name={}, 参与成员数={}, 配置成员数={}, 可控目标_kw={}",
              config.group_name(), controllableIndexes.size(), memberCount,
              out.targetControllableKw.ToFixedString());
  }
  if (!allocation.has_value()) {
    logCalculationError(config, "执行加权分配", allocation.error());
    return std::nullopt;
  }
  if (hasDirectionLimits) {
    const auto redistribution = rebalanceAllocationWithinBounds(
        out.targetControllableKw, strategy, directionBounds, &*allocation);
    if (!redistribution) {
      logCalculationError(config, "执行成员方向闭锁重分配", redistribution.error());
      return std::nullopt;
    }
  }
  out.unallocatedKw = allocation->unallocated;
  for (size_t index = 0;
       index < controllableIndexes.size() &&
       index < allocation->values.size();
       ++index) {
    out.memberTargetKw[controllableIndexes[index]] = allocation->values[index];
  }

  out.nextIntegralMemoryKw.assign(memberCount, Decimal{});
  const auto periodSeconds =
      std::isfinite(input.controlPeriodSeconds) && input.controlPeriodSeconds > 0.0
          ? input.controlPeriodSeconds
          : 1.0;
  auto decimalPeriod = Decimal::FromDouble(periodSeconds);
  if (!decimalPeriod.has_value()) {
    logCalculationError(config, "转换控制周期", decimalPeriod.error());
    return std::nullopt;
  }
  for (const auto index : controllableIndexes) {
    const auto &member = config.members(static_cast<int>(index));
    const auto *profile =
        findControlProfile(input.controlProfile, member.member_name());
    const auto previousIntegral = index < input.integralMemoryKw.size()
                                      ? input.integralMemoryKw[index]
                                      : Decimal{};
    out.nextIntegralMemoryKw[index] = previousIntegral;
    if (!input.enableFeedbackCorrection || profile == nullptr) {
      continue;
    }

    auto memberError = out.memberTargetKw[index].Subtract(measuredKw[index]);
    if (!memberError.has_value()) {
      logCalculationError(config, "计算成员偏差", memberError.error());
      return std::nullopt;
    }
    auto errorByPeriod = memberError->Multiply(*decimalPeriod);
    if (!errorByPeriod.has_value()) {
      logCalculationError(config, "计算成员积分增量", errorByPeriod.error());
      return std::nullopt;
    }
    auto integral = input.integralEnabled
                        ? previousIntegral.Add(*errorByPeriod)
                        : std::expected<Decimal, Error>(previousIntegral);
    auto integralLimit = numeric::IntegralLimit(*profile);
    if (!integral.has_value() || !integralLimit.has_value()) {
      logCalculationError(config, "计算成员积分",
                          !integral.has_value() ? integral.error()
                                                : integralLimit.error());
      return std::nullopt;
    }
    if (*integralLimit > numeric::Zero()) {
      auto negativeLimit = numeric::Negate(*integralLimit);
      auto limited = negativeLimit.has_value()
                         ? mskdsp::numeric::Clamp(*integral, *negativeLimit,
                                                 *integralLimit)
                         : std::expected<Decimal, Error>(
                               std::unexpected(negativeLimit.error()));
      if (!limited.has_value()) {
        logCalculationError(config, "执行积分限幅", limited.error());
        return std::nullopt;
      }
      integral = *limited;
    }
    out.nextIntegralMemoryKw[index] = *integral;

    auto pGain = *memberError >= numeric::Zero()
                     ? numeric::UpPGain(*profile)
                     : numeric::DownPGain(*profile);
    auto iGain = *memberError >= numeric::Zero()
                     ? numeric::UpIGain(*profile)
                     : numeric::DownIGain(*profile);
    auto bias = *memberError >= numeric::Zero()
                    ? numeric::UpBias(*profile)
                    : numeric::DownBias(*profile);
    if (!pGain.has_value() || !iGain.has_value() || !bias.has_value()) {
      const auto error = !pGain.has_value() ? pGain.error()
                         : !iGain.has_value() ? iGain.error()
                                              : bias.error();
      logCalculationError(config, "读取成员比例积分参数", error);
      return std::nullopt;
    }
    auto pCorrection = pGain->Multiply(*memberError);
    auto iCorrection = input.integralEnabled
                           ? iGain->Multiply(*integral)
                           : std::expected<Decimal, Error>(Decimal{});
    if (!pCorrection.has_value() || !iCorrection.has_value()) {
      logCalculationError(config, "计算成员比例积分修正",
                          !pCorrection.has_value() ? pCorrection.error()
                                                   : iCorrection.error());
      return std::nullopt;
    }
    auto correction = pCorrection->Add(*iCorrection);
    if (correction.has_value()) {
      correction = *memberError >= numeric::Zero()
                       ? correction->Add(*bias)
                       : correction->Subtract(*bias);
    }
    auto maximumStep = numeric::MaximumStep(*profile);
    if (!correction.has_value() || !maximumStep.has_value()) {
      logCalculationError(config, "计算成员偏置修正",
                          !correction.has_value() ? correction.error()
                                                  : maximumStep.error());
      return std::nullopt;
    }
    if (*maximumStep > numeric::Zero()) {
      auto negativeStep = numeric::Negate(*maximumStep);
      auto limited = negativeStep.has_value()
                         ? mskdsp::numeric::Clamp(*correction, *negativeStep,
                                                 *maximumStep)
                         : std::expected<Decimal, Error>(
                               std::unexpected(negativeStep.error()));
      if (!limited.has_value()) {
        logCalculationError(config, "执行单步限幅", limited.error());
        return std::nullopt;
      }
      correction = *limited;
    }
    auto correctedTarget = out.memberTargetKw[index].Add(*correction);
    auto maximumRamp = numeric::MaximumRamp(*profile);
    if (!correctedTarget.has_value() || !maximumRamp.has_value()) {
      logCalculationError(config, "计算成员修正目标",
                          !correctedTarget.has_value() ? correctedTarget.error()
                                                       : maximumRamp.error());
      return std::nullopt;
    }
    if (*maximumRamp > numeric::Zero() &&
        index < input.hasLastMemberTargetKw.size() &&
        index < input.lastMemberTargetKw.size() &&
        input.hasLastMemberTargetKw[index]) {
      auto maximumDelta = maximumRamp->Multiply(*decimalPeriod);
      if (!maximumDelta.has_value()) {
        logCalculationError(config, "计算成员爬坡幅度", maximumDelta.error());
        return std::nullopt;
      }
      auto lower = input.lastMemberTargetKw[index].Subtract(*maximumDelta);
      auto upper = input.lastMemberTargetKw[index].Add(*maximumDelta);
      if (!lower.has_value() || !upper.has_value()) {
        logCalculationError(config, "计算成员爬坡边界",
                            !lower.has_value() ? lower.error() : upper.error());
        return std::nullopt;
      }
      auto limited =
          mskdsp::numeric::Clamp(*correctedTarget, *lower, *upper);
      if (!limited.has_value()) {
        logCalculationError(config, "执行成员爬坡限幅", limited.error());
        return std::nullopt;
      }
      correctedTarget = *limited;
    }
    auto clamped = clampToMemberLimits(member, *correctedTarget);
    if (!clamped.has_value()) {
      logCalculationError(config, "执行成员出力限幅", clamped.error());
      return std::nullopt;
    }
    out.memberTargetKw[index] = *clamped;
    if (index < constrainedBounds.size() && constrainedBounds[index]) {
      const auto &bounds = constrainedBounds[index];
      const auto directionClamped = std::clamp(*clamped, bounds->min, bounds->max);
      if (directionClamped != *clamped) {
        out.nextIntegralMemoryKw[index] = previousIntegral;
      }
      out.memberTargetKw[index] = directionClamped;
    }
  }

  out.actualTargetKw = out.passiveKw;
  for (const auto index : controllableIndexes) {
    auto next = out.actualTargetKw.Add(out.memberTargetKw[index]);
    if (!next.has_value()) {
      logCalculationError(config, "汇总实际目标", next.error());
      return std::nullopt;
    }
    out.actualTargetKw = *next;
  }

  LOG_DEBUG(
      "AGC 控制计算完成: group_name={}, total_meas_kw={}, desired_total_kw={}, target_controllable_kw={}, passive_kw={}, actual_target_kw={}, unallocated_kw={}",
      config.group_name(), out.totalMeasKw.ToFixedString(),
      out.desiredTotalKw.ToFixedString(),
      out.targetControllableKw.ToFixedString(), out.passiveKw.ToFixedString(),
      out.actualTargetKw.ToFixedString(), out.unallocatedKw.ToFixedString());

  if (config.has_outputs()) {
    const auto &outputs = config.outputs();
    out.publishTotalTarget = outputs.has_p_total_target() &&
                             !outputs.p_total_target().tag().empty();
    out.publishTotalError = outputs.has_p_total_error() &&
                            !outputs.p_total_error().tag().empty();
  }

  for (const auto index : controllableIndexes) {
    const auto &member = config.members(static_cast<int>(index));
    if (!member.has_p_set() ||
        !member.p_set().has_signal() ||
        member.p_set().signal().tag().empty()) {
      continue;
    }
    auto publishKw = std::expected<Decimal, Error>(out.memberTargetKw[index]);
    if (member.p_set().mode() == AGCProto::VALUE_MODE_DELTA) {
      auto baseKw = Decimal{};
      switch (member.p_set().delta_base()) {
        case AGCProto::DELTA_BASE_LAST_TARGET:
          if (index < input.lastMemberTargetKw.size() &&
              index < input.hasLastMemberTargetKw.size() &&
              input.hasLastMemberTargetKw[index]) {
            baseKw = input.lastMemberTargetKw[index];
          }
          break;
        case AGCProto::DELTA_BASE_CURRENT_MEAS:
          baseKw = measuredKw[index];
          break;
        case AGCProto::DELTA_BASE_BASE_TAG: {
          const auto iterator =
              input.baseRawByTag.find(member.p_set().base_tag());
          if (iterator != input.baseRawByTag.end()) {
            auto converted =
                toPhysicalAbs(member.p_set().signal(), iterator->second);
            if (!converted.has_value()) {
              logCalculationError(config, "换算成员增量基准",
                                  converted.error());
              return std::nullopt;
            }
            baseKw = *converted;
          } else {
            baseKw = measuredKw[index];
          }
          break;
        }
        case AGCProto::DELTA_BASE_UNSPECIFIED:
        default:
          baseKw = measuredKw[index];
          break;
      }
      publishKw = out.memberTargetKw[index].Subtract(baseKw);
    }
    if (!publishKw.has_value()) {
      logCalculationError(config, "计算成员发布值", publishKw.error());
      return std::nullopt;
    }
    out.memberPublish[index] = true;
    out.memberPublishKw[index] = *publishKw;
  }

  out.hasLastDesiredTotalKw = true;
  out.nextLastDesiredTotalKw = desiredTotalKw;
  out.hasLastMemberTargetKw.assign(memberCount, false);
  out.nextLastMemberTargetKw.assign(memberCount, Decimal{});
  for (const auto index : controllableIndexes) {
    out.hasLastMemberTargetKw[index] = true;
    out.nextLastMemberTargetKw[index] = out.memberTargetKw[index];
  }
  return out;
}

}  // namespace AGC
