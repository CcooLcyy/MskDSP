#include "AGCDefaultPoints.h"

#include <array>
#include <unordered_map>
#include <unordered_set>

namespace AGC {
namespace {

constexpr std::array<DefaultPointDefinition, 10> kDefaultPoints{{
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_THEORETICAL_LOWER,
        .tag = "理论可调有功下限",
        .name = "理论可调有功下限",
        .description = "仅由可控成员最小出力约束汇总得到的理论总目标下限",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_THEORETICAL_UPPER,
        .tag = "理论可调有功上限",
        .name = "理论可调有功上限",
        .description = "仅由可控成员最大出力约束汇总得到的理论总目标上限",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_DYNAMIC_LOWER,
        .tag = "当前可调有功下限",
        .name = "当前可调有功下限",
        .description = "按当前已采到的不可控实际出力修正后的总目标下限；缺测的不可控成员按 0 处理",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_DYNAMIC_UPPER,
        .tag = "当前可调有功上限",
        .name = "当前可调有功上限",
        .description = "按当前已采到的不可控实际出力修正后的总目标上限；缺测的不可控成员按 0 处理",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_COMMAND_ECHO,
        .tag = "调节返回值",
        .name = "调节返回值",
        .description = "对主站下发到 AGC 总设定点的工程量、质量与时间戳做回显",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_INSTALLED_CAPACITY,
        .tag = "AGC装机容量",
        .name = "AGC装机容量",
        .description = "当前控制组所有成员额定容量之和，单位为 kW",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_FUNCTION_ENABLE,
        .tag = "AGC功能投入",
        .name = "AGC功能投入",
        .description = "AGC 自动有功控制功能投入状态；BOOL，true 表示投入",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_REMOTE_OPERATION,
        .tag = "AGC远方操作",
        .name = "AGC远方操作",
        .description = "AGC 是否允许远方控制状态；BOOL，true 表示允许",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_INCREASE_BLOCK,
        .tag = "AGC增闭锁",
        .name = "AGC增闭锁",
        .description = "只读 BOOL 遥信，最近接受的总有功目标达到或超过当前可调上限时置位，目标未知或限值无效时质量为 BAD",
    },
    {
        .kind = AGCProto::DEFAULT_POINT_KIND_DECREASE_BLOCK,
        .tag = "AGC减闭锁",
        .name = "AGC减闭锁",
        .description = "只读 BOOL 遥信，最近接受的总有功目标达到或低于当前可调下限时置位，目标未知或限值无效时质量为 BAD",
    },
}};

}  // namespace

std::span<const DefaultPointDefinition> DefaultPointDefinitions() {
  return kDefaultPoints;
}

bool IsReservedDefaultPointTag(std::string_view tag) {
  for (const auto &point : kDefaultPoints) {
    if (point.tag == tag) {
      return true;
    }
  }
  return false;
}

void FillDefaultPointInfos(google::protobuf::RepeatedPtrField<AGCProto::DefaultPointInfo> *out) {
  if (out == nullptr) {
    return;
  }
  out->Clear();
  for (const auto &point : kDefaultPoints) {
    auto *info = out->Add();
    info->set_kind(point.kind);
    info->set_tag(point.tag.data(), static_cast<int>(point.tag.size()));
    info->set_name(point.name.data(), static_cast<int>(point.name.size()));
    info->set_description(point.description.data(), static_cast<int>(point.description.size()));
  }
}

std::vector<std::string> MemberCommandEchoTags(const AGCProto::GroupConfig &config) {
  // 连未启用的基准标签也保留给原配置，避免切换模式时复用同一业务名称。
  std::unordered_set<std::string_view> occupied{
      config.p_cmd().signal().tag(), config.p_cmd().base_tag(), config.outputs().p_total_meas().tag(),
      config.outputs().p_total_target().tag(), config.outputs().p_total_error().tag()};
  for (const auto &point : DefaultPointDefinitions()) occupied.emplace(point.tag);
  std::unordered_map<std::string_view, size_t> setpointCounts;
  for (const auto &member : config.members()) {
    ++setpointCounts[member.p_set().signal().tag()];
    occupied.emplace(member.p_set().signal().tag());
    occupied.emplace(member.p_set().base_tag());
    occupied.emplace(member.p_meas().tag());
    occupied.emplace(member.communication_state().tag());
    occupied.emplace(member.maintenance_status().tag());
    occupied.emplace(member.increase_block_input().tag());
    occupied.emplace(member.decrease_block_input().tag());
  }

  std::vector<std::string> tags(static_cast<size_t>(config.members_size()));
  for (int i = 0; i < config.members_size(); ++i) {
    const auto &member = config.members(i);
    const auto &setpoint = member.p_set().signal().tag();
    if (!member.controllable() || setpoint.empty() || setpointCounts.at(setpoint) != 1) continue;
    const auto echo = "AGC单机命令回显/" + setpoint;
    if (!occupied.contains(echo)) tags[static_cast<size_t>(i)] = echo;
  }
  return tags;
}

mskdsp::numeric::Decimal20 ComputeInstalledCapacityKw(const AGCProto::GroupConfig &config) {
  mskdsp::numeric::Decimal20 total;
  for (const auto &member : config.members()) {
    auto capacity = mskdsp::numeric::ParseConfiguredDecimal(
        member.capacity_kw_decimal(), member.capacity_kw());
    if (!capacity.has_value()) {
      continue;
    }
    auto next = total.Add(*capacity);
    if (next.has_value()) {
      total = *next;
    }
  }
  return total;
}

}  // namespace AGC
