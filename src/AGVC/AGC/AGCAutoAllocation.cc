#include "AGCAutoAllocation.hpp"

#include <algorithm>
#include <utility>

#include "AGCStepAllocation.hpp"
#include "Logger.h"

namespace AGC {
namespace {

bool hasFixedCorrection(const AGCProto::GroupControlProfile &profile) {
  if (profile.version() || profile.confirmed_at_ms()) return true;
  for (const auto &member : profile.members()) {
    for (const auto &value : {numeric::UpPGain(member), numeric::UpIGain(member), numeric::DownPGain(member),
                              numeric::DownIGain(member), numeric::UpBias(member), numeric::DownBias(member),
                              numeric::IntegralLimit(member), numeric::MaximumStep(member), numeric::MaximumRamp(member)}) {
      if (!value || !value->IsZero()) return true;
    }
  }
  return false;
}

}  // namespace

void WriteStepCursor::Published(const ControlOutput &output) {
  if (lastTargetKw == output.desiredTotalKw) return;
  lastTargetKw = output.desiredTotalKw;
  firstIndex = nextIndex;
  if (output.nextStepIndex) nextIndex = *output.nextStepIndex;
}

void ApplyAutomaticSteps(uint32_t connId, const AGCProto::GroupConfig &config, const ControlInput &input,
                         const WriteStepCursor &cursor, ControlOutput &output) {
  const auto count = static_cast<size_t>(config.members_size());
  if (config.control_mode() != AGCProto::CONTROL_MODE_PI_EVENT || !input.enableFeedbackCorrection ||
      config.p_cmd().mode() != AGCProto::VALUE_MODE_ABSOLUTE || count < 2 ||
      output.memberPublish.size() != count || !std::ranges::all_of(output.memberPublish, [](bool v) { return v; }) ||
      hasFixedCorrection(input.controlProfile)) return;

  std::vector<mskdsp::agc::WritePointQuery> queries;
  queries.reserve(count);
  for (const auto &member : config.members()) {
    const auto &signal = member.p_set().signal();
    const auto scale = numeric::Scale(signal);
    const auto offset = numeric::Offset(signal);
    if (signal.unit() != "kW" || !scale || *scale != numeric::One() || !offset || !offset->IsZero() ||
        member.p_set().mode() != AGCProto::VALUE_MODE_ABSOLUTE) {
      LOG_DEBUG("AGC 沿用原分配，成员设点不是直接的绝对千瓦值: group_name={}, member_name={}",
                config.group_name(), member.member_name());
      return;
    }
    queries.push_back({signal.tag(), member.p_meas().tag()});
  }
  const auto snapshot = mskdsp::agc::ResolveWritePoints(connId, queries);
  if (!snapshot) {
    LOG_DEBUG("AGC 沿用原分配，未能唯一匹配整组整数写点: group_name={}", config.group_name());
    return;
  }
  const auto first = cursor.lastTargetKw == output.desiredTotalKw ? cursor.firstIndex : cursor.nextIndex;
  auto plan = AllocateWriteSteps(config, input, output, snapshot->points, first, &output.detectedStepKw);
  if (!output.detectedStepKw) return;
  output.writePointRevision = snapshot->revision;
  if (!plan) return;

  // 请求值、越限判断和实测偏差仍以原始指令为准，设点和记忆使用可编码的值。
  output.actualTargetKw = plan->totalKw;
  output.memberTargetKw = std::move(plan->targetsKw);
  output.memberPublishKw = output.memberTargetKw;
  output.nextLastMemberTargetKw = output.memberTargetKw;
  output.nextStepIndex = plan->nextIndex;
  if (cursor.lastTargetKw != output.desiredTotalKw || cursor.writePointRevision != output.writePointRevision) {
    LOG_INFO("AGC 自动分档: group_name={}, 目标_kw={}, 步长_kw={}, 设点合计_kw={}, 成员数={}, 起点={}",
             config.group_name(), output.desiredTotalKw.ToString(), output.detectedStepKw->ToString(),
             output.actualTargetKw.ToString(), count, first);
  }
}

}  // namespace AGC
