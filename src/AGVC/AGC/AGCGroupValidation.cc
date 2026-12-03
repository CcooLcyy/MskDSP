#include "AGCGroupValidation.h"

#include <format>
#include <cmath>
#include <string>
#include <unordered_set>
#include <utility>

#include "AGCDefaultPoints.h"
#include "mskdsp/AgvcControlMode.hpp"
#include "AGCNumeric.hpp"

namespace AGC {
namespace {

grpc::Status makeInvalid(std::string message) {
  return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::move(message));
}

grpc::Status validateNoReservedDefaultTag(const std::string& tag, std::string_view fieldName) {
  if (!tag.empty() && IsReservedDefaultPointTag(tag)) {
    return makeInvalid(std::format("{} 不能使用 AGC 默认点保留 tag: {}", fieldName, tag));
  }
  return grpc::Status::OK;
}

grpc::Status validateSignalDecimal(const AGCProto::SignalSpec &signal,
                                   std::string_view fieldName) {
  auto scale = numeric::Scale(signal);
  if (!scale.has_value()) {
    return makeInvalid(std::format("{}.scale_decimal 非法: {}", fieldName,
                                   mskdsp::numeric::DecimalErrorMessage(scale.error())));
  }
  auto offset = numeric::Offset(signal);
  if (!offset.has_value()) {
    return makeInvalid(std::format("{}.offset_decimal 非法: {}", fieldName,
                                   mskdsp::numeric::DecimalErrorMessage(offset.error())));
  }
  return grpc::Status::OK;
}

}  // namespace

grpc::Status ValidateGroupConfig(const AGCProto::GroupConfig& config) {
  if (config.group_name().empty()) {
    return makeInvalid("group_name 不能为空");
  }
  if (!config.has_p_cmd() || !config.p_cmd().has_signal()) {
    return makeInvalid("p_cmd.signal 不能为空");
  }
  if (config.p_cmd().signal().tag().empty()) {
    return makeInvalid("p_cmd.signal.tag 不能为空");
  }
  auto status = validateNoReservedDefaultTag(config.p_cmd().signal().tag(), "p_cmd.signal.tag");
  if (!status.ok()) {
    return status;
  }
  status = validateSignalDecimal(config.p_cmd().signal(), "p_cmd.signal");
  if (!status.ok()) {
    return status;
  }
  if (!AGCProto::UpperLimitPolicy_IsValid(config.upper_limit_policy())) {
    return makeInvalid("总有功超上限处理策略无效");
  }
  if (config.p_cmd().mode() == AGCProto::VALUE_MODE_DELTA && config.p_cmd().delta_base() == AGCProto::DELTA_BASE_BASE_TAG) {
    status = validateNoReservedDefaultTag(config.p_cmd().base_tag(), "p_cmd.base_tag");
    if (!status.ok()) {
      return status;
    }
  }
  if (config.members_size() <= 0) {
    return makeInvalid("members 不能为空");
  }

  const auto mode = config.control_mode();
  if (mode != AGCProto::CONTROL_MODE_UNSPECIFIED && mode != AGVC::kEventTriggered<AGCProto::ControlMode> &&
      mode != AGVC::kPeriodicAllocation<AGCProto::ControlMode>) {
    return makeInvalid("control_mode 取值无效");
  }
  const auto calc = config.calculation_execution_period_seconds();
  const auto command = config.command_control_period_seconds();
  if (calc != 0.0 && (!std::isfinite(calc) || calc < 1.0 || calc > 15.0)) {
    return makeInvalid("calculation_execution_period_seconds 必须在 1～15 秒范围内");
  }
  if (command != 0.0 && (!std::isfinite(command) || command < 4.0 || command > 30.0)) {
    return makeInvalid("command_control_period_seconds 必须在 4～30 秒范围内");
  }
  if (mode == AGVC::kPeriodicAllocation<AGCProto::ControlMode>) {
    if (!std::isfinite(calc) || calc < 1.0 || calc > 15.0) {
      return makeInvalid("周期分配模式 calculation_execution_period_seconds 必须在 1～15 秒范围内");
    }
    if (!std::isfinite(command) || command < 4.0 || command > 30.0) {
      return makeInvalid("周期分配模式 command_control_period_seconds 必须在 4～30 秒范围内");
    }
  }

  if (config.has_outputs()) {
    const auto& outputs = config.outputs();
    if (outputs.has_p_total_meas()) {
      status = validateNoReservedDefaultTag(outputs.p_total_meas().tag(), "outputs.p_total_meas.tag");
      if (!status.ok()) {
        return status;
      }
      status = validateSignalDecimal(outputs.p_total_meas(), "outputs.p_total_meas");
      if (!status.ok()) {
        return status;
      }
    }
    if (outputs.has_p_total_target()) {
      status = validateNoReservedDefaultTag(outputs.p_total_target().tag(), "outputs.p_total_target.tag");
      if (!status.ok()) {
        return status;
      }
      status = validateSignalDecimal(outputs.p_total_target(), "outputs.p_total_target");
      if (!status.ok()) {
        return status;
      }
    }
    if (outputs.has_p_total_error()) {
      status = validateNoReservedDefaultTag(outputs.p_total_error().tag(), "outputs.p_total_error.tag");
      if (!status.ok()) {
        return status;
      }
      status = validateSignalDecimal(outputs.p_total_error(), "outputs.p_total_error");
      if (!status.ok()) {
        return status;
      }
    }
  }

  // 通信输入只允许独立标签，共用任意业务输入输出会混淆健康语义。
  std::unordered_set<std::string> businessTags{config.p_cmd().signal().tag()};
  if (!config.p_cmd().base_tag().empty()) businessTags.emplace(config.p_cmd().base_tag());
  for (const auto &member : config.members()) {
    businessTags.emplace(member.p_meas().tag());
    businessTags.emplace(member.p_set().signal().tag());
    if (!member.p_set().base_tag().empty()) businessTags.emplace(member.p_set().base_tag());
  }
  if (config.has_outputs()) {
    businessTags.emplace(config.outputs().p_total_meas().tag());
    businessTags.emplace(config.outputs().p_total_target().tag());
    businessTags.emplace(config.outputs().p_total_error().tag());
  }
  for (const auto &member : config.members()) {
    if (member.has_communication_state() && businessTags.contains(member.communication_state().tag())) {
      return makeInvalid("通信状态输入不能与业务输入输出共用标签");
    }
  }

  std::unordered_set<std::string> controlInputOccupiedTags{config.p_cmd().signal().tag()};
  const auto addActiveBaseTag = [&](const AGCProto::ValueSpec &value) {
    if (value.mode() == AGCProto::VALUE_MODE_DELTA && value.delta_base() == AGCProto::DELTA_BASE_BASE_TAG) {
      controlInputOccupiedTags.emplace(value.base_tag());
    }
  };
  addActiveBaseTag(config.p_cmd());
  for (const auto &member : config.members()) {
    controlInputOccupiedTags.emplace(member.p_meas().tag());
    controlInputOccupiedTags.emplace(member.p_set().signal().tag());
    addActiveBaseTag(member.p_set());
    if (member.has_communication_state()) controlInputOccupiedTags.emplace(member.communication_state().tag());
  }
  if (config.has_outputs()) {
    controlInputOccupiedTags.emplace(config.outputs().p_total_meas().tag());
    controlInputOccupiedTags.emplace(config.outputs().p_total_target().tag());
    controlInputOccupiedTags.emplace(config.outputs().p_total_error().tag());
  }
  const auto validateMemberBoolInput = [&](const AGCProto::MemberConfig &member, const AGCProto::SignalSpec &input,
                                           std::string_view name) -> grpc::Status {
    const auto field = std::format("成员 {} {}遥信", member.member_name(), name);
    if (!member.controllable()) return makeInvalid(std::format("{}仅可用于可控成员", field));
    if (input.tag().empty()) return makeInvalid(std::format("{}标签不能为空", field));
    if (auto result = validateNoReservedDefaultTag(input.tag(), field); !result.ok()) return result;
    if (!controlInputOccupiedTags.emplace(input.tag()).second) {
      return makeInvalid(std::format("{}标签与控制组内其他点冲突: {}", field, input.tag()));
    }
    const auto scale = numeric::Scale(input);
    const auto offset = numeric::Offset(input);
    if (!scale || !offset || *scale != numeric::One() || !offset->IsZero()) {
      return makeInvalid(std::format("{}只接受不带换算的 BOOL 点", field));
    }
    return grpc::Status::OK;
  };
  for (const auto &member : config.members()) {
    if (member.has_increase_block_input()) {
      const auto result = validateMemberBoolInput(member, member.increase_block_input(), "禁止增出力");
      if (!result.ok()) return result;
    }
    if (member.has_decrease_block_input()) {
      const auto result = validateMemberBoolInput(member, member.decrease_block_input(), "禁止减出力");
      if (!result.ok()) return result;
    }
    if (member.has_maintenance_status()) {
      const auto result = validateMemberBoolInput(member, member.maintenance_status(), "检修状态");
      if (!result.ok()) return result;
    }
  }

  std::unordered_set<std::string> memberNames;
  memberNames.reserve(static_cast<size_t>(config.members_size()));
  numeric::Decimal installedCapacityKw;
  numeric::Decimal allocationWeightTotal;
  for (const auto& m : config.members()) {
    if (m.member_name().empty()) {
      return makeInvalid("members.member_name 不能为空");
    }
    if (!memberNames.emplace(m.member_name()).second) {
      return makeInvalid(std::format("member_name 重复: {}", m.member_name()));
    }
    if (!m.has_p_meas() || m.p_meas().tag().empty()) {
      return makeInvalid(std::format("members[{}].p_meas.tag 不能为空", m.member_name()));
    }
    auto capacity = numeric::Capacity(m);
    if (!capacity.has_value() || *capacity <= numeric::Zero()) {
      return makeInvalid(std::format("成员 {} 的 capacity_kw 必须是大于 0 的有限数值", m.member_name()));
    }
    auto nextCapacity = installedCapacityKw.Add(*capacity);
    if (!nextCapacity.has_value()) {
      return makeInvalid("所有成员 capacity_kw 之和必须是有限数值");
    }
    installedCapacityKw = *nextCapacity;
    auto weight = numeric::Weight(m);
    auto minimum = numeric::Minimum(m);
    auto maximum = numeric::Maximum(m);
    if (!weight.has_value() || !minimum.has_value() || !maximum.has_value()) {
      return makeInvalid(std::format("成员 {} 的 weight/min_kw/max_kw 十进制配置非法", m.member_name()));
    }
    const auto effectiveMaximum =
        maximum->IsZero() || *maximum > *capacity ? *capacity : *maximum;
    if (*minimum > effectiveMaximum) {
      return makeInvalid(std::format(
          "成员 {} 的 min_kw 不能大于 capacity_kw 与 max_kw 共同确定的有效上限",
          m.member_name()));
    }
    if (m.controllable()) {
      const auto effectiveWeight =
          *weight > numeric::Zero() ? *weight : *capacity;
      auto nextWeight = allocationWeightTotal.Add(effectiveWeight);
      if (!nextWeight.has_value()) {
        return makeInvalid("可控成员的有效分配权重之和超出 Decimal20 范围");
      }
      allocationWeightTotal = *nextWeight;
    }
    if (m.has_communication_state()) {
      if (m.communication_state().tag().empty()) {
        return makeInvalid("通信状态输入 tag 不能为空");
      }
      status = validateNoReservedDefaultTag(m.communication_state().tag(), "成员通信状态");
      if (!status.ok()) return status;
      if (m.communication_state().tag() == m.p_meas().tag() ||
          m.communication_state().tag() == m.p_set().signal().tag() ||
          m.communication_state().tag() == config.p_cmd().signal().tag()) {
        return makeInvalid("通信状态输入不能与量测、设点或总命令共用标签");
      }
    }
    if (m.communication_timeout_ms() != 0 &&
        (m.communication_timeout_ms() < 1000 || m.communication_timeout_ms() > 3600000)) {
      return makeInvalid("通信状态有效期必须为 0 或 1000..3600000 毫秒");
    }
    if (m.measurement_validity_ms() != 0 &&
        (!m.controllable() || m.measurement_validity_ms() < 1000 || m.measurement_validity_ms() > 3600000)) {
      return makeInvalid(std::format("成员 {} 的量测有效期仅用于可控成员，必须为 0 或 1000..3600000 毫秒",
                                     m.member_name()));
    }
    status = validateNoReservedDefaultTag(m.p_meas().tag(), std::format("members[{}].p_meas.tag", m.member_name()));
    if (!status.ok()) {
      return status;
    }
    status = validateSignalDecimal(m.p_meas(), std::format("members[{}].p_meas", m.member_name()));
    if (!status.ok()) {
      return status;
    }
    if (m.controllable()) {
      if (!m.has_p_set() || !m.p_set().has_signal() || m.p_set().signal().tag().empty()) {
        return makeInvalid(std::format("members[{}].p_set.signal.tag 不能为空（可控成员）", m.member_name()));
      }
    }
    if (m.has_p_set() && m.p_set().has_signal()) {
      status = validateNoReservedDefaultTag(
          m.p_set().signal().tag(), std::format("members[{}].p_set.signal.tag", m.member_name()));
      if (!status.ok()) {
        return status;
      }
      status = validateSignalDecimal(
          m.p_set().signal(), std::format("members[{}].p_set.signal", m.member_name()));
      if (!status.ok()) {
        return status;
      }
      if (m.p_set().mode() == AGCProto::VALUE_MODE_DELTA && m.p_set().delta_base() == AGCProto::DELTA_BASE_BASE_TAG) {
        status = validateNoReservedDefaultTag(m.p_set().base_tag(), std::format("members[{}].p_set.base_tag", m.member_name()));
        if (!status.ok()) {
          return status;
        }
      }
    }
  }
  return grpc::Status::OK;
}

grpc::Status ValidateGroupsConfig(const AGCProto::GroupsConfig& config) {
  std::unordered_set<std::string> groupNames;
  if (config.persisted_groups_size() > 0) {
    groupNames.reserve(static_cast<size_t>(config.persisted_groups_size()));
    for (const auto& persisted : config.persisted_groups()) {
      if (!persisted.has_config()) {
        return makeInvalid("persisted_groups.config 不能为空");
      }
      auto status = ValidateGroupConfig(persisted.config());
      if (!status.ok()) {
        return status;
      }
      if (!groupNames.emplace(persisted.config().group_name()).second) {
        return makeInvalid(std::format("persisted_groups 包含重复的 group_name: {}", persisted.config().group_name()));
      }
    }
    return grpc::Status::OK;
  }

  groupNames.reserve(static_cast<size_t>(config.groups_size()));
  for (const auto& group : config.groups()) {
    auto status = ValidateGroupConfig(group);
    if (!status.ok()) {
      return status;
    }
    if (!groupNames.emplace(group.group_name()).second) {
      return makeInvalid(std::format("groups 包含重复的 group_name: {}", group.group_name()));
    }
  }
  return grpc::Status::OK;
}

}  // namespace AGC
