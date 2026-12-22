#include "AGCStepAllocation.hpp"

#include <algorithm>
#include <cstdint>
#include <string_view>

#include "Logger.h"

namespace AGC {
namespace {

using mskdsp::agc::WritePointSpec;
using mskdsp::numeric::RoundingMode;

struct Share {
  size_t index;
  Decimal remainder;
  Decimal upper;
};

std::optional<Decimal> codeValue(const WritePointSpec &point, int64_t code) {
  const auto raw = Decimal::FromInt64(code);
  if (!raw) return std::nullopt;
  const auto value = mskdsp::numeric::ApplyEngineering(*raw, point.stepKw, point.offsetKw);
  if (!value) return std::nullopt;
  return *value;
}

bool blocked(const ControlInput &input, size_t i) {
  if (!input.memberAvailable.empty() &&
      (i >= input.memberAvailable.size() || !input.memberAvailable[i])) return true;
  if (i < input.memberMaintenanceBlocked.size() && input.memberMaintenanceBlocked[i]) return true;
  if (i >= input.memberDirectionConstraints.size()) return false;
  const auto &limits = input.memberDirectionConstraints[i];
  return limits.increaseBlocked || limits.decreaseBlocked;
}

}  // namespace

std::optional<StepAllocation> AllocateWriteSteps(
    const AGCProto::GroupConfig &config, const ControlInput &input, const ControlOutput &output,
    const std::vector<WritePointSpec> &points, size_t firstIndex, std::optional<Decimal> *detectedStepKw) {
  if (detectedStepKw) detectedStepKw->reset();
  const auto unchanged = [&](std::string_view reason) -> std::optional<StepAllocation> {
    LOG_DEBUG("AGC 首轮沿用原分配: group_name={}, 原因={}", config.group_name(), reason);
    return std::nullopt;
  };
  const auto count = static_cast<size_t>(config.members_size());
  if (count < 2 || points.size() != count || output.memberTargetKw.size() != count ||
      config.p_cmd().mode() != AGCProto::VALUE_MODE_ABSOLUTE || output.desiredTotalKw.IsZero() ||
      !output.unallocatedKw.IsZero() || !output.passiveKw.IsZero()) {
    return unchanged("成员或目标不满足整组分档条件");
  }
  const auto &step = points.front().stepKw;
  if (step <= Decimal{}) return unchanged("写点步长非正");
  firstIndex %= count;
  StepAllocation plan{std::vector<Decimal>(count), firstIndex};
  std::vector<Share> shares;
  shares.reserve(count);
  Decimal continuousTotal, encodedTotal, plannedTotal;
  bool allAtMaximum = true;
  bool allAtMinimum = true;
  for (size_t n = 0; n < count; ++n) {
    const size_t i = (firstIndex + n) % count;
    const auto &member = config.members(static_cast<int>(i));
    const auto &point = points[i];
    const auto &target = output.memberTargetKw[i];
    if (!member.controllable() || member.p_set().mode() != AGCProto::VALUE_MODE_ABSOLUTE ||
        blocked(input, i) || point.stepKw != step) {
      return unchanged("成员退出、闭锁、非绝对设点或步长不一致");
    }
    const auto capacity = numeric::Capacity(member);
    const auto minimum = numeric::Minimum(member);
    const auto maximum = numeric::Maximum(member);
    if (!capacity || !minimum || !maximum || *capacity <= Decimal{}) return unchanged("成员限值无效");
    const auto limit = maximum->IsZero() ? *capacity : std::min(*capacity, *maximum);
    if (target < *minimum || target > limit) return unchanged("连续设点越界");
    allAtMaximum = allAtMaximum && target == limit;
    allAtMinimum = allAtMinimum && target == *minimum;

    // 先复现协议端逐台取整，再用编码值与原目标比较，兼容负码、非零偏移和除法尾差。
    const auto raw = mskdsp::numeric::ReverseEngineering(target, step, point.offsetKw);
    if (!raw) return unchanged("写点反算失败");
    const auto code = raw->ToInteger<int64_t>(RoundingMode::kHalfAwayFromZero);
    if (!code || *code < point.minCode || *code > point.maxCode) return unchanged("写点编码越界");
    const auto encoded = codeValue(point, *code);
    if (!encoded || *encoded < *minimum || *encoded > limit) return unchanged("取整后超出成员限值");
    auto &base = plan.targetsKw[i];
    base = *encoded;
    if ((*encoded < target && *code < point.maxCode) || (*encoded > target && *code > point.minCode)) {
      const auto other = codeValue(point, *code + (*encoded < target ? 1 : -1));
      if (!other) return unchanged("相邻档位换算失败");
      if (*other >= *minimum && *other <= limit) {
        base = std::min(*encoded, *other);
        const auto tail = target.Subtract(base);
        if (!tail || *tail <= Decimal{} || *tail >= step) return unchanged("相邻档位余量无效");
        shares.push_back({i, *tail, std::max(*encoded, *other)});
      }
    }
    const auto continuous = continuousTotal.Add(target);
    const auto original = encodedTotal.Add(*encoded);
    const auto planned = plannedTotal.Add(base);
    if (!continuous || !original || !planned) return unchanged("成员合计溢出");
    continuousTotal = *continuous;
    encodedTotal = *original;
    plannedTotal = *planned;
  }
  // 原加权分配将除法尾差分给最后一台，完整分配时允许严格核对合计。
  if (allAtMaximum || allAtMinimum || continuousTotal != output.desiredTotalKw) {
    return unchanged("目标已达边界或存在额外修正");
  }
  if (encodedTotal == continuousTotal) {
    if (detectedStepKw) *detectedStepKw = step;
    return unchanged("原编码合计已达到目标");
  }

  // 相同步长只需按余量排序，每台至多提高一档。半档等距时保留较低值。
  std::stable_sort(shares.begin(), shares.end(), [](const Share &a, const Share &b) {
    return a.remainder > b.remainder;
  });
  for (const auto &share : shares) {
    const auto raised = plannedTotal.Add(step);
    if (!raised) return unchanged("分配余量溢出");
    const auto before = plannedTotal.AbsoluteDifference(continuousTotal);
    const auto after = raised->AbsoluteDifference(continuousTotal);
    if (!before || !after) return unchanged("无法计算余量偏差");
    if (*after >= *before) break;
    plan.targetsKw[share.index] = share.upper;
    plan.nextIndex = (share.index + 1) % count;
    plannedTotal = *raised;
  }
  const auto oldError = encodedTotal.AbsoluteDifference(continuousTotal);
  const auto newError = plannedTotal.AbsoluteDifference(continuousTotal);
  if (!oldError || !newError) return unchanged("无法计算合计误差");
  if (detectedStepKw) *detectedStepKw = step;
  if (*newError >= *oldError) return unchanged("合计误差未减小");
  plan.totalKw = plannedTotal;
  LOG_DEBUG("AGC 首轮按写点步长分档: group_name={}, 步长_kw={}, 分档前编码合计_kw={}, 分档后合计_kw={}",
            config.group_name(), step.ToString(), encodedTotal.ToString(), plannedTotal.ToString());
  return plan;
}

}  // namespace AGC
