#include "AVCGroupManager.h"

#include <algorithm>
#include <ctime>
#include <utility>

#include "AVCControl.h"
#include "Logger.h"

namespace AVC {
namespace {

using namespace std::chrono_literals;
using namespace AVCProto;

constexpr auto kFeedbackTimeout = 30s;
constexpr auto kDefaultCommandInterval = 4s;

uint32_t localMinute() {
  const auto now = std::time(nullptr);
  std::tm calendar{};
#ifdef _WIN32
  localtime_s(&calendar, &now);
#else
  localtime_r(&now, &calendar);
#endif
  return static_cast<uint32_t>(calendar.tm_hour * 60 + calendar.tm_min);
}

grpc::Status notFound() {
  return {grpc::StatusCode::NOT_FOUND, "未找到 AVC 控制组"};
}

}  // namespace

int64_t GroupManager::wallClockMillis() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

std::shared_ptr<std::mutex> GroupManager::findOutputMutex(const std::string& groupName) const {
  std::lock_guard lock(mu_);
  const auto it = groupsByName_.find(groupName);
  return it == groupsByName_.end() ? nullptr : it->second.outputMutex;
}

void GroupManager::resetControlSourceLocked(GroupRuntime* group) {
  ++group->sourceRevision;
  ++group->commandRevision;
  group->hasVoltageCmdRaw = false;
  group->hasQTotalCmdRaw = false;
  group->hasDirectResolvedDesiredTotalQKvar = false;
  group->hasLastDesiredTotalQKvar = false;
  std::fill(group->hasLastMemberTargetQKvar.begin(), group->hasLastMemberTargetQKvar.end(), false);
  group->localEvaluator.Reset();
  group->localStatus.Clear();
}

void GroupManager::fillLocalPolicyInfoLocked(const GroupRuntime& group, AVCProto::LocalVoltagePolicyInfo* out) {
  out->CopyFrom(group.localStatus);
  if (group.config.has_local_voltage_policy()) {
    out->mutable_policy()->CopyFrom(group.config.local_voltage_policy());
  }
  if (group.state != GROUP_STATE_RUNNING || group.remoteEnabled || !group.config.has_local_voltage_policy()) {
    out->set_state(LOCAL_VOLTAGE_POLICY_STATE_DISABLED);
    out->set_detail(group.state != GROUP_STATE_RUNNING ? "控制组未运行" :
                    group.remoteEnabled ? "当前处于远方模式" : "尚未应用就地策略");
    return;
  }
  if (group.localPolicy && !out->has_active_band_index()) {
    const auto index = group.localPolicy->BandIndex(localMinute());
    const auto& band = group.localPolicy->bands[index];
    out->set_active_band_index(index);
    out->set_margin(band.margin.ToString());
    out->set_low_stop_voltage(band.lowStop.ToString());
    out->set_high_stop_voltage(band.highStop.ToString());
  }
  if (out->state() == LOCAL_VOLTAGE_POLICY_STATE_UNSPECIFIED) {
    out->set_state(LOCAL_VOLTAGE_POLICY_STATE_PAUSED);
    out->set_detail(!group.localPolicy ? "生效策略无效" :
                    !group.functionEnabled ? "AVC 功能未投入" : "等待首次有效量测");
  }
}

grpc::Status GroupManager::GetLocalVoltagePolicy(const std::string& groupName, AVCProto::LocalVoltagePolicyInfo* out) const {
  if (!out) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "响应为空"};
  }
  if (const auto status = validateGroupName(groupName); !status.ok()) {
    return status;
  }
  std::lock_guard lock(mu_);
  const auto it = groupsByName_.find(groupName);
  if (it == groupsByName_.end()) {
    return notFound();
  }
  fillLocalPolicyInfoLocked(it->second, out);
  return grpc::Status::OK;
}

grpc::Status GroupManager::ApplyLocalVoltagePolicy(
    const AVCProto::ApplyLocalVoltagePolicyRequest& request, AVCProto::LocalVoltagePolicyInfo* out) {
  if (!out || !request.has_policy()) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "就地策略或响应为空"};
  }
  const auto& groupName = request.group_name();
  if (const auto status = validateGroupName(groupName); !status.ok()) {
    return status;
  }
  const auto outputMutex = findOutputMutex(groupName);
  if (!outputMutex) {
    return notFound();
  }
  auto parsed = ParseLocalVoltagePolicy(request.policy());
  if (!parsed) {
    return {grpc::StatusCode::INVALID_ARGUMENT, parsed.error()};
  }
  std::lock_guard publishLock(*outputMutex);
  std::lock_guard lock(mu_);
  const auto it = groupsByName_.find(groupName);
  if (it == groupsByName_.end() || it->second.outputMutex != outputMutex) {
    return notFound();
  }
  auto& group = it->second;
  if (group.state != GROUP_STATE_RUNNING || group.remoteEnabled) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "仅在运行中的就地控制组允许应用策略"};
  }
  if (group.voltageMeasTag.empty()) {
    return {grpc::StatusCode::FAILED_PRECONDITION, "应用就地策略前必须绑定主电压量测点"};
  }
  AVCProto::LocalVoltagePolicy replacement = request.policy();
  auto previous = std::unique_ptr<AVCProto::LocalVoltagePolicy>(group.config.release_local_voltage_policy());
  group.config.mutable_local_voltage_policy()->Swap(&replacement);
  const auto status = saveGroupsLocked();
  if (!status.ok()) {
    group.config.set_allocated_local_voltage_policy(previous.release());
    return status;
  }
  group.localPolicy = std::move(*parsed);
  resetControlSourceLocked(&group);
  requestControlLocked(groupName, &group, "应用就地分时电压策略", "");
  fillLocalPolicyInfoLocked(group, out);
  LOG_INFO("AVC 已应用就地分时电压策略: group_name={}, 时段数={}", groupName, group.localPolicy->bands.size());
  return grpc::Status::OK;
}

void GroupManager::localControlTick(const std::string& groupName, const std::shared_ptr<ControlTrigger>& trigger) {
  std::shared_ptr<std::mutex> outputMutex;
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.controlTrigger != trigger ||
        it->second.remoteEnabled || !it->second.localPolicy) {
      return;
    }
    outputMutex = it->second.outputMutex;
  }
  std::lock_guard publishLock(*outputMutex);
  AVCProto::GroupConfig config;
  std::optional<ControlOutput> output;
  uint32_t connId = 0;
  bool limited = false;
  {
    std::lock_guard lock(mu_);
    const auto it = groupsByName_.find(groupName);
    if (it == groupsByName_.end() || it->second.controlTrigger != trigger ||
        it->second.state != GROUP_STATE_RUNNING || it->second.remoteEnabled || !it->second.localPolicy) {
      return;
    }
    auto& group = it->second;
    const auto& policy = *group.localPolicy;
    const auto minute = localMinute();
    const auto index = policy.BandIndex(minute);
    group.localEvaluator.SelectBand(policy, minute);
    const auto& band = policy.bands[index];
    auto& info = group.localStatus;
    info.set_active_band_index(index);
    info.set_margin(band.margin.ToString());
    info.set_low_stop_voltage(band.lowStop.ToString());
    info.set_high_stop_voltage(band.highStop.ToString());
    info.clear_measured_voltage();
    const auto setState = [&](LocalVoltagePolicyState state, std::string_view detail) {
      if (info.state() != state || info.detail() != detail) {
        LOG_DEBUG("AVC 就地分时电压策略状态变化: group_name={}, 状态={}, 原因={}", groupName, static_cast<int>(state), detail);
      }
      info.set_state(state);
      info.set_detail(std::string(detail));
    };
    if (!group.functionEnabled) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_PAUSED, "AVC 功能未投入");
      return;
    }

    const auto now = wallClockMillis();
    const auto steadyNow = std::chrono::steady_clock::now();
    const auto maxAgeMs = std::chrono::duration_cast<std::chrono::milliseconds>(kFeedbackTimeout).count();
    const auto sampleAfter = [&](const std::string& tag, int64_t threshold) {
      const auto stamp = group.measurementStamps.find(tag);
      return stamp != group.measurementStamps.end() && stamp->second.valid &&
          stamp->second.timestampMs > threshold && stamp->second.timestampMs <= now &&
          stamp->second.timestampMs >= now - maxAgeMs;
    };
    const auto hasFeedback = [&](int64_t threshold) {
      if (!sampleAfter(group.voltageMeasTag, threshold)) {
        return false;
      }
      return std::ranges::all_of(group.config.members(), [&](const auto& member) {
        if (!sampleAfter(member.q_meas().tag(), threshold)) {
          return false;
        }
        const auto& setpoint = member.q_set();
        return !member.controllable() || setpoint.mode() != VALUE_MODE_DELTA ||
            setpoint.delta_base() != DELTA_BASE_BASE_TAG || sampleAfter(setpoint.base_tag(), threshold);
      });
    };
    const bool recentWrite = group.lastPowerWriteMs > 0 && steadyNow - group.lastPowerWriteAt < kFeedbackTimeout;
    const auto missingFeedback = [&] {
      setState(recentWrite ? LOCAL_VOLTAGE_POLICY_STATE_WAITING_FEEDBACK : LOCAL_VOLTAGE_POLICY_STATE_PAUSED,
               recentWrite ? "等待本次下发后的电压与无功反馈" : "电压或无功反馈缺失、超时或品质无效");
    };
    if (!sampleAfter(group.voltageMeasTag, group.measurementStartMs)) {
      missingFeedback();
      return;
    }
    ControlInput input;
    input.hasVoltageMeasRaw = group.hasVoltageMeasRaw;
    input.voltageMeasRaw = group.voltageMeasRaw;
    input.baseRawByTag = group.baseRawByTag;
    input.hasMemberQMeasRaw = group.hasMemberQMeasRaw;
    input.memberQMeasRaw = group.memberQMeasRaw;
    input.lastMemberTargetQKvar = group.publishedMemberTargetQKvar;
    input.hasLastMemberTargetQKvar = group.hasPublishedMemberTargetQKvar;
    input.useMeasuredAsMissingLastMemberTarget = true;

    const auto measuredV = ComputeVoltageMeas(group.config, input);
    if (!measuredV) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_PAUSED, "主电压量测换算失败");
      return;
    }
    info.set_measured_voltage(measuredV->ToString());
    const auto feedbackAfter = std::max(group.measurementStartMs, group.lastPowerWriteMs);
    if (!sampleAfter(group.voltageMeasTag, feedbackAfter)) {
      missingFeedback();
      return;
    }
    const auto threshold = group.localEvaluator.TargetVoltage(policy, minute, *measuredV);
    if (!hasFeedback(feedbackAfter)) {
      missingFeedback();
      return;
    }
    if (!threshold) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_IN_BAND, "电压在允许范围内，无需追加纠偏");
      return;
    }
    const auto qMeasured = ComputeTotalQMeasKvar(group.config, input);
    const auto error = threshold->Subtract(*measuredV);
    const auto adjustment = error ? policy.kp.Multiply(*error) : std::expected<Decimal, numeric::DecimalError>(std::unexpected(error.error()));
    if (!qMeasured || !adjustment) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_PAUSED, "计算纠偏无功失败");
      return;
    }
    const auto target = qMeasured->Add(*adjustment);
    if (!target) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_PAUSED, "纠偏无功目标超出计算范围");
      return;
    }
    input.hasDesiredTotalOverride = true;
    input.desiredTotalOverrideQKvar = *target;
    output = ComputeControlOutput(group.config, input, weightedStrategy_);
    if (!output) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_PAUSED, "无法分配纠偏无功目标");
      return;
    }
    info.set_target_q_kvar(output->actualTargetQKvar.ToString());
    limited = output->actualTargetQKvar != *target;
    if ((*threshold > *measuredV && output->actualTargetQKvar <= *qMeasured) ||
        (*threshold < *measuredV && output->actualTargetQKvar >= *qMeasured)) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_LIMITED, "无功目标限幅后无法沿纠偏方向调节");
      return;
    }
    for (size_t memberIndex = 0; memberIndex < output->memberPublish.size(); ++memberIndex) {
      const auto& setpoint = group.config.members(static_cast<int>(memberIndex)).q_set();
      const bool unchanged = group.hasPublishedMemberTargetQKvar[memberIndex] &&
          group.publishedMemberTargetQKvar[memberIndex] == output->memberTargetQKvar[memberIndex];
      const bool zeroDelta = setpoint.mode() == VALUE_MODE_DELTA && output->memberPublishKvar[memberIndex].IsZero();
      if (unchanged || zeroDelta) {
        output->memberPublish[memberIndex] = false;
      }
    }
    if (std::ranges::none_of(output->memberPublish, [](bool publish) { return publish; })) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_LIMITED, limited ? "已达无功能力限值" : "无新的有效成员设点");
      return;
    }
    const auto configuredInterval = group.config.command_control_period_seconds();
    const auto interval = configuredInterval > 0.0 ? std::chrono::duration<double>(configuredInterval) : kDefaultCommandInterval;
    if (group.lastPowerWriteMs > 0 && steadyNow - group.lastPowerWriteAt < interval) {
      setState(LOCAL_VOLTAGE_POLICY_STATE_CORRECTING, "等待最小指令间隔");
      return;
    }
    setState(LOCAL_VOLTAGE_POLICY_STATE_CORRECTING, "正在下发纠偏无功目标");
    config = group.config;
    connId = group.connId;
  }

  bool allApplied = false;
  const bool applied = publishMemberSetpoints(groupName, trigger, connId, config, *output, "就地分时电压纠偏", &allApplied);
  std::lock_guard lock(mu_);
  const auto it = groupsByName_.find(groupName);
  if (it == groupsByName_.end() || it->second.controlTrigger != trigger) {
    return;
  }
  auto& info = it->second.localStatus;
  if (!applied || !allApplied) {
    info.set_state(LOCAL_VOLTAGE_POLICY_STATE_PAUSED);
    info.set_detail("成员无功设点下发失败或未全部成功，等待有效反馈");
  } else {
    info.set_state(LOCAL_VOLTAGE_POLICY_STATE_WAITING_FEEDBACK);
    info.set_detail(limited ? "无功目标已限幅，等待本次下发后的反馈" : "等待本次下发后的电压与无功反馈");
    LOG_INFO("AVC 就地分时电压纠偏已下发: group_name={}, 无功目标={}, 已限幅={}",
             groupName, output->actualTargetQKvar.ToString(), limited);
  }
}

}  // namespace AVC
