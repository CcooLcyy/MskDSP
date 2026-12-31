#include "ConfigSnapshotInternal.hpp"

#include <algorithm>
#include <compare>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <type_traits>

#include "AGCDefaultPoints.h"
#include "AVCDefaultPoints.h"
#include "Calc.pb.h"
#include "ControlOrchestrator.pb.h"
#include "DLT645.pb.h"
#include "DataCenter.pb.h"
#include "IEC104.pb.h"
#include "Logger.h"
#include "ModbusRTUPowerRead.hpp"
#include "ModbusTCP.pb.h"
#include "mskdsp/CommunicationState.hpp"

namespace mskdsp::backup::detail {
namespace {
namespace dc = DataCenterProto;
namespace co = ControlOrchestratorProto;
using Name = std::string_view;
using Connection = std::pair<Name, Name>;
constexpr Name kCommands = "ControlOrchestrator";
constexpr Name kInternal = "control-orchestrator";

struct Point {
  Name module, connection, tag;
  auto operator<=>(const Point &) const = default;
};

Point Stable(const dc::Endpoint &endpoint) {
  return {endpoint.module_name(), endpoint.conn_name(), endpoint.tag()};
}

[[noreturn]] void Conflict(Point point, Name reason) {
  LOG_WARNING("业务分项恢复引用校验失败，模块={}，原因={}", point.module, reason);
  throw grpc::Status(Code::FAILED_PRECONDITION,
                     std::format("恢复冲突：{}/{}/{} {}", point.module, point.connection, point.tag, reason));
}

// 仅索引受影响的引用。键引用两份数据中心状态或编排配置，协议点表逐个模块读取后即可释放。
enum Use : unsigned { Present = 1, Source = 2, Destination = 4, Feedback = 8, Setpoint = 16, BooleanRead = 32 };
struct References {
  std::map<Point, unsigned> pending;
  // 探查旧配置时，只记录之前能实际满足的能力，不把普通路由的限制当作恢复错误。
  bool probeOnly{};

  void Need(Point point, unsigned use) {
    if (point.module == "IEC104" || point.module == "ModbusRTU" || point.module == "ModbusTCP" ||
        point.module == "DLT645" || point.module == "AGC" || point.module == "AVC" ||
        point.module == "Calc" || point.module == kCommands) {
      pending[point] |= use;
    }
  }

  bool Uses(Name module, Name connection = {}) const {
    const auto it = pending.lower_bound({module, connection, {}});
    return it != pending.end() && it->first.module == module &&
           (connection.empty() || it->first.connection == connection);
  }

  void Found(Point point, unsigned allowed = Source | Destination) {
    const auto it = pending.find(point);
    if (it == pending.end()) return;
    it->second &= ~(allowed | Present);
    if (!it->second) {
      pending.erase(it);
    } else if (!probeOnly) {
      if (it->second & BooleanRead) Conflict(point, "编排遥信确认需要可读的 BOOL 点");
      if (it->second & (Feedback | Setpoint)) Conflict(point, "原有 AGC 写后回读配对将失效，请核对点类型和抄读范围");
      Conflict(point, "点位读写方向不匹配");
    }
  }
};

// 只为需要检查配对或唯一目的的控制端点建双向索引，普通遥测不需要复制整张路由表。
struct ControlRoutes {
  using Points = std::set<Point>;
  using Index = std::map<Point, Points>;
  Index outputs, inputs;
  Points directSources;

  ControlRoutes(const dc::DataCenterState &state, const co::SequencesConfig &sequences) {
    for (const auto &sequence : sequences.configs()) {
      if (sequence.has_trigger()) {
        outputs.try_emplace(Stable(sequence.trigger()));
      } else {
        for (const auto &step : sequence.steps()) {
          const auto source = Stable(step.source());
          outputs.try_emplace(source);
          directSources.insert(source);
        }
      }
    }
    for (const auto &route : state.routes().routes()) {
      const auto from = Stable(route.src()), to = Stable(route.dst());
      if (from.module == "AGC" || from.module == kCommands || outputs.contains(from)) outputs[from].insert(to);
      if (to.module == "AGC" || to.module == kCommands) inputs[to].insert(from);
    }
  }

  static const Points &Get(const Index &index, Point point) {
    static const Points empty;
    const auto it = index.find(point);
    return it == index.end() ? empty : it->second;
  }
  const Points &From(Point point) const { return Get(outputs, point); }
  const Points &To(Point point) const { return Get(inputs, point); }
};

struct RtuPair {
  Point write, read;
};
// 组名和成员名来自临时解析的控制组，必须持有副本。读写端点引用外层持有的数据中心状态。
using PairedMembers = std::map<std::pair<std::string, std::string>, RtuPair>;

std::optional<RtuPair> ResolvePair(const ControlRoutes &routes, Point output, Point input) {
  const auto &writes = routes.From(output), &reads = routes.To(input);
  if (writes.size() != 1 || reads.size() != 1) return std::nullopt;
  const auto write = *writes.begin(), read = *reads.begin();
  if (write.module != "ModbusRTU" || read.module != "ModbusRTU" ||
      write.connection != read.connection || write.tag == read.tag) return std::nullopt;
  return RtuPair{write, read};
}

template <class Groups, class Visit>
void VisitGroups(const Groups &groups, Visit visit) {
  if (groups.persisted_groups_size() > 0) {
    for (const auto &entry : groups.persisted_groups()) visit(entry.config());
  } else if constexpr (requires { groups.groups(); }) {
    for (const auto &group : groups.groups()) visit(group);
  }
}

void CheckGroups(const Image &merged, const PairedMembers &paired, const ControlRoutes &next,
                 RestoreScope scope, References &refs) {
  // 与各模块重载时注册的标签一致，包括旧版分组、默认点和条件启用的增量基准点。
  const auto value = [&](Name module, Name group, const auto &spec) {
    refs.Found({module, group, spec.signal().tag()});
    if (spec.mode() == decltype(spec.mode())::VALUE_MODE_DELTA &&
        spec.delta_base() == decltype(spec.delta_base())::DELTA_BASE_BASE_TAG)
      refs.Found({module, group, spec.base_tag()});
  };
  if (refs.Uses("AGC") || !paired.empty()) {
    VisitGroups(Parse<AGCProto::GroupsConfig>(merged.parts(Agc).value()), [&](const auto &group) {
      const auto tag = [&](Name name) { refs.Found({"AGC", group.group_name(), name}); };
      for (const auto &point : AGC::DefaultPointDefinitions()) tag(point.tag);
      // 回显只能用作来源，不能把它计入下面检查的设点写入路由。
      const auto pending = refs.pending.size();
      for (const auto &echo : AGC::MemberCommandEchoTags(group)) {
        if (!echo.empty()) refs.Found({"AGC", group.group_name(), echo}, Source);
      }
      if (refs.pending.size() != pending)
        LOG_DEBUG("已核对 AGC 单机命令回显来源，控制组={}，点数={}", group.group_name(), pending - refs.pending.size());
      value("AGC", group.group_name(), group.p_cmd());
      tag(group.outputs().p_total_meas().tag());
      tag(group.outputs().p_total_target().tag());
      tag(group.outputs().p_total_error().tag());
      for (const auto &member : group.members()) {
        tag(member.communication_state().tag());
        tag(member.maintenance_status().tag());
        tag(member.increase_block_input().tag());
        tag(member.decrease_block_input().tag());
        tag(member.p_meas().tag());
        value("AGC", group.group_name(), member.p_set());
        if (!member.controllable() || !paired.contains({group.group_name(), member.member_name()})) continue;
        const Point output{"AGC", group.group_name(), member.p_set().signal().tag()};
        const Point input{"AGC", group.group_name(), member.p_meas().tag()};
        // 显式恢复路由可以删除整对绑定，保留单边或改成不配对的跨设备绑定则会影响原有回读。
        if (scope.routes() && next.From(output).empty() && next.To(input).empty()) continue;
        const auto binding = ResolvePair(next, output, input);
        if (!binding) Conflict(output, std::format("与反馈点 {} 的原有 ModbusRTU 写后回读配对将失效", input.tag));
        refs.Need(binding->write, Setpoint);
        refs.Need(binding->read, Feedback);
      }
    });
  }
  if (refs.Uses("AVC")) {
    VisitGroups(Parse<AVCProto::GroupsConfig>(merged.parts(Avc).value()), [&](const auto &group) {
      const auto tag = [&](Name name) { refs.Found({"AVC", group.group_name(), name}); };
      for (const auto &point : AVC::DefaultPointDefinitions()) tag(point.tag);
      tag(group.voltage_meas().tag());
      tag(group.voltage_cmd().tag());
      value("AVC", group.group_name(), group.q_total_cmd());
      for (const auto &member : group.members()) {
        tag(member.q_meas().tag());
        value("AVC", group.group_name(), member.q_set());
      }
    });
  }
  if (refs.Uses("Calc")) {
    VisitGroups(Parse<CalcProto::GroupsConfig>(merged.parts(Calc).value()), [&](const auto &group) {
      const auto tag = [&](Name name) { refs.Found({"Calc", group.group_name(), name}); };
      for (const auto &item : group.items()) {
        tag(item.item_name() + "/result");
        if (item.operands_size() > 0) {
          for (int i = 1; i <= item.operands_size(); ++i) tag(std::format("{}/input_{}", item.item_name(), i));
        } else {
          tag(item.item_name() + "/left_input");
          tag(item.item_name() + "/right_input");
        }
      }
    });
  }
}

void CheckSequences(const co::SequencesConfig &sequences, const dc::DataCenterState &before,
                    const dc::DataCenterState &merged, const ControlRoutes &old, const ControlRoutes &next,
                    RestoreScope scope, References &refs) {
  if (sequences.configs().empty()) return;
  std::map<uint32_t, Connection> original;
  std::map<Connection, uint32_t> current;
  std::map<Connection, const dc::ConnTags *> tables;
  for (const auto &conn : before.connections().conns()) original[conn.conn_id()] = {conn.module_name(), conn.conn_name()};
  for (const auto &conn : merged.connections().conns()) current[{conn.module_name(), conn.conn_name()}] = conn.conn_id();
  for (const auto &table : merged.conn_tags().conn_tags()) tables[{table.module_name(), table.conn_name()}] = &table;
  const bool selected = scope.selects(kCommands);
  const auto check = [&](const dc::Endpoint &endpoint, Use use) {
    Point point = Stable(endpoint);
    if (point.module.empty() || point.connection.empty()) {
      // 保留的旧版遥信确认点只有本机编号，按恢复前的连接解析，以免误认同编号的新连接。
      const auto it = original.find(endpoint.conn_id());
      if (it == original.end()) Conflict(point, "编排确认点缺少原连接");
      point = {it->second.first, it->second.second, endpoint.tag()};
    }
    if (!selected && !scope.selects(point.module)) return;
    const Connection key{point.module, point.connection};
    const auto conn = current.find(key);
    if (conn == current.end() || (endpoint.conn_id() && endpoint.conn_id() != conn->second))
      Conflict(point, "编排引用的连接缺失或编号改变");
    if (const auto it = tables.find(key); it != tables.end()) {
      const auto &tags = it->second->tags();
      if (std::find(tags.begin(), tags.end(), point.tag) == tags.end()) Conflict(point, "编排引用的点未注册");
    }
    if (use == BooleanRead && point.module != "ModbusRTU" && point.module != "ModbusTCP") use = Source;
    refs.Need(point, use);
  };
  for (const auto &sequence : sequences.configs()) {
    if (sequence.has_trigger()) {
      check(sequence.trigger(), Source);
      const Point trigger = Stable(sequence.trigger());
      const auto tag = "trigger:" + sequence.sequence_name();
      const Point internal{kCommands, kInternal, tag};
      if (selected || old.From(trigger) != next.From(trigger) || old.To(internal) != next.To(internal)) {
        if (next.From(trigger) != ControlRoutes::Points{internal} || next.To(internal) != ControlRoutes::Points{trigger})
          Conflict(internal, "编排触发路由与配置不一致");
      }
    }
    for (const auto &step : sequence.steps()) {
      check(step.source(), sequence.has_trigger() ? Destination : Present);
      if (step.has_verification()) check(step.verification().status_source(), BooleanRead);
      const auto target = Stable(step.source());
      if (sequence.has_trigger()) {
        const auto tag = std::format("step:{}:{}", sequence.sequence_name(), step.step_name());
        const Point internal{kCommands, kInternal, tag};
        if ((selected || old.From(internal) != next.From(internal)) && next.From(internal) != ControlRoutes::Points{target})
          Conflict(internal, "编排步骤路由与目标不一致");
      } else if (selected || old.From(target) != next.From(target)) {
        const auto &destinations = next.From(target);
        if (destinations.size() != 1) Conflict(target, "编排命令缺少唯一目的路由");
        refs.Need(*destinations.begin(), Destination);
      }
    }
  }
  // 直接命令可以经另一条编排的触发源进入其内部端点。先收齐所有引用，再按内部标签匹配。
  for (const auto &sequence : sequences.configs()) {
    if (!sequence.has_trigger()) continue;
    refs.Found({kCommands, kInternal, "trigger:" + sequence.sequence_name()}, Destination);
    for (const auto &step : sequence.steps()) {
      refs.Found({kCommands, kInternal, std::format("step:{}:{}", sequence.sequence_name(), step.step_name())}, Source);
    }
  }
}

template <class Links, class Tables>
void CheckProtocol(const Image &image, Slot linkSlot, Slot tableSlot, References &refs) {
  const Name module = kKeys[linkSlot].module;
  if (!refs.Uses(module)) return;
  auto links = Parse<Links>(image.parts(linkSlot).value());
  using Config = std::remove_cvref_t<decltype(links.links(0).config())>;
  std::map<Name, const Config *> configs;
  for (auto &link : *links.mutable_links()) {
    auto &config = *link.mutable_config();
    if constexpr (std::is_same_v<Config, IEC104Proto::LinkConfig>) {
      const Name tag = config.time_sync_tag().empty() ? Name("__time_sync__") : Name(config.time_sync_tag());
      refs.Found({module, config.conn_name(), tag});
    } else if constexpr (std::is_same_v<Config, ModbusRTUProto::LinkConfig>) {
      if (config.transport_type() == ModbusRTUProto::TRANSPORT_UNSPECIFIED)
        config.set_transport_type(ModbusRTUProto::TRANSPORT_SERIAL);
      refs.Found({module, config.conn_name(), communication::kStateTag}, Source);
    }
    configs.emplace(config.conn_name(), &config);
  }
  const auto tables = Parse<Tables>(image.parts(tableSlot).value());
  for (const auto &table : tables.point_tables()) {
    if (!refs.Uses(module, table.conn_name())) continue;
    const auto it = configs.find(table.conn_name());
    if (it == configs.end()) continue;
    if constexpr (std::is_same_v<Config, ModbusRTUProto::LinkConfig> || std::is_same_v<Config, ModbusTCPProto::LinkConfig>) {
      ModbusRTU::PointTable decoded;
      if (!decoded.Upsert(table.points(), true).ok()) {
        if (refs.probeOnly) continue;
        Conflict({module, table.conn_name(), {}}, "协议点表无效");
      }
      if constexpr (std::is_same_v<Config, ModbusRTUProto::LinkConfig>) {
        // RTU 重载时一旦遇到占用通信状态标签的普通点，整张表都无法注册。
        if (decoded.FindByTag(communication::kStateTag)) {
          if (refs.probeOnly) continue;
          Conflict({module, table.conn_name(), communication::kStateTag}, "普通点占用通信状态标签");
        }
      }
      for (const auto &point : decoded.Points()) {
        const Point key{module, table.conn_name(), point.tag};
        const auto need = refs.pending.find(key);
        if (need == refs.pending.end()) continue;
        const bool write = point.function == ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER ||
                           point.function == ModbusRTUProto::FUNCTION_WRITE_MULTIPLE_REGISTERS;
        const bool read = point.function == ModbusRTUProto::FUNCTION_READ_COILS ||
                          point.function == ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS ||
                          point.function == ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS;
        unsigned allowed = read ? Source : Present;
        if (write || point.function == ModbusRTUProto::FUNCTION_WRITE_SINGLE_COIL) allowed |= Destination;
        if (read && point.type == ModbusRTUProto::DATA_TYPE_BOOL) allowed |= BooleanRead;
        if constexpr (std::is_same_v<Config, ModbusRTUProto::LinkConfig>) {
          if (write && point.type != ModbusRTUProto::DATA_TYPE_BOOL) allowed |= Setpoint;
          if ((need->second & Feedback) && ModbusRTU::PowerRead::Resolve(*it->second, point)) allowed |= Feedback;
        }
        refs.Found(key, allowed);
      }
    } else {
      for (const auto &point : table.points()) refs.Found({module, table.conn_name(), point.tag()});
      if constexpr (std::is_same_v<Config, DLT645Proto::LinkConfig>) {
        for (const auto &block : table.blocks())
          for (const auto &item : block.items()) refs.Found({module, table.conn_name(), item.tag()});
      }
    }
  }
}

PairedMembers PreviousPairs(const Image &before, const Image &merged, const ControlRoutes &old, RestoreScope scope) {
  // DataCenter 无法配对时仍会普通转发。整套恢复采用来源的转发方式，混合新旧配置时才保护原有配对。
  if (scope.selects("AGC") && scope.selects("ModbusRTU") && scope.routes()) return {};
  if (!scope.selects("AGC") && !scope.selects("ModbusRTU") && !scope.routes()) return {};
  if (Equal(before.parts(Agc), merged.parts(Agc)) && Equal(before.parts(State), merged.parts(State)) &&
      Equal(before.parts(RtuLinks), merged.parts(RtuLinks)) && Equal(before.parts(RtuPoints), merged.parts(RtuPoints))) return {};
  PairedMembers paired;
  References probe;
  probe.probeOnly = true;
  VisitGroups(Parse<AGCProto::GroupsConfig>(before.parts(Agc).value()), [&](const auto &group) {
    for (const auto &member : group.members()) {
      if (!member.controllable()) continue;
      const auto binding = ResolvePair(old, {"AGC", group.group_name(), member.p_set().signal().tag()},
                                      {"AGC", group.group_name(), member.p_meas().tag()});
      if (!binding) continue;
      paired[{group.group_name(), member.member_name()}] = *binding;
      probe.Need(binding->write, Setpoint);
      probe.Need(binding->read, Feedback);
    }
  });
  // 即使拓扑成对，旧点不是数值寄存器或显式抄读没有覆盖量测时，RTU 仍走普通写。
  CheckProtocol<ModbusRTUProto::LinksConfig, ModbusRTUProto::PointTablesConfig>(before, RtuLinks, RtuPoints, probe);
  const auto missing = [&](Point point, Use use) {
    const auto it = probe.pending.find(point);
    return it != probe.pending.end() && (it->second & use);
  };
  std::erase_if(paired, [&](const auto &entry) {
    return missing(entry.second.write, Setpoint) || missing(entry.second.read, Feedback);
  });
  return paired;
}
}  // namespace

void ValidateSelectedReferences(const Image &before, const Image &merged, RestoreScope scope) {
  if (!scope.detailed()) return;
  const auto previous = Parse<dc::DataCenterState>(before.parts(State).value());
  const auto state = Parse<dc::DataCenterState>(merged.parts(State).value());
  const auto sequences = Parse<co::SequencesConfig>(merged.parts(Sequences).value());
  const ControlRoutes old(previous, sequences), next(state, sequences);
  References refs;
  for (const auto &route : state.routes().routes()) {
    const auto from = Stable(route.src()), to = Stable(route.dst());
    const bool restored = SelectRoute(scope, from.module, to.module);
    // 无触发编排直接以步骤端点执行命令，不依赖协议模块主动发布该点。
    if (restored || scope.selects(from.module)) {
      const bool direct = next.directSources.contains(from) && next.From(from).size() == 1;
      refs.Need(from, direct ? Present : Source);
    }
    if (restored || scope.selects(to.module)) refs.Need(to, Destination);
  }
  CheckSequences(sequences, previous, state, old, next, scope, refs);
  CheckGroups(merged, PreviousPairs(before, merged, old, scope), next, scope, refs);
  CheckProtocol<IEC104Proto::LinksConfig, IEC104Proto::PointTablesConfig>(merged, IecLinks, IecPoints, refs);
  CheckProtocol<ModbusRTUProto::LinksConfig, ModbusRTUProto::PointTablesConfig>(merged, RtuLinks, RtuPoints, refs);
  CheckProtocol<ModbusTCPProto::LinksConfig, ModbusTCPProto::PointTablesConfig>(merged, TcpLinks, TcpPoints, refs);
  CheckProtocol<DLT645Proto::LinksConfig, DLT645Proto::PointTablesConfig>(merged, DltLinks, DltPoints, refs);
  if (!refs.pending.empty()) Conflict(refs.pending.begin()->first, "在恢复后的业务配置中不存在");
}
}  // namespace mskdsp::backup::detail
