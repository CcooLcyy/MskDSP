#include "ConfigSnapshotInternal.hpp"

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/io/zero_copy_stream_impl_lite.h>
#include <openssl/sha.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>

#include <boost/asio/ip/address.hpp>

#include "../CellularDialer/include/DialPolicy.hpp"
#include "AGCControlProfileStore.h"
#include "AGCGroupValidation.h"
#include "AVCGroupValidation.h"
#include "CalcValidation.h"
#include "ControlOrchestratorStore.h"
#include "DLT645PointTable.h"
#include "DataCenter.pb.h"
#include "IEC104PointTable.h"
#include "ModbusRTUPointTable.h"
#include "ModbusTCP.pb.h"
#include "ModuleManager.pb.h"
#include "mskdsp/ModbusTemplateBindings.hpp"

namespace mskdsp::backup::detail {
namespace {
namespace dc = DataCenterProto;
namespace co = ControlOrchestratorProto;
using Key = std::pair<std::string, std::string>;

Key Stable(const auto &entry) {
  return {entry.module_name(), entry.conn_name()};
}

uint64_t NextRevision(uint64_t previous) {
  Require(previous != std::numeric_limits<uint64_t>::max(), "目标机配置修订号已耗尽", Code::FAILED_PRECONDITION);
  return previous + 1;
}

// 分配器以目标机现存连接为起点。新连接在目标机单调递增，导出时则使用固定次序的临时编号。
struct Connections {
  std::map<Key, uint32_t> ids;
  uint64_t next = 1;

  explicit Connections(const dc::DataCenterState &state = {}) {
    std::set<uint32_t> assigned;
    next = std::max<uint64_t>(1, state.connections().next_conn_id());
    for (const auto &item : state.connections().conns()) {
      Require(item.conn_id() && !item.module_name().empty() && !item.conn_name().empty() &&
                  ids.emplace(Stable(item), item.conn_id()).second && assigned.insert(item.conn_id()).second,
              "数据中心连接主键或编号无效");
      next = std::max(next, static_cast<uint64_t>(item.conn_id()) + 1);
    }
  }

  uint32_t Resolve(const Key &key) {
    if (const auto it = ids.find(key); it != ids.end()) return it->second;
    Require(next < std::numeric_limits<uint32_t>::max(), "目标机数据中心连接编号已耗尽", Code::RESOURCE_EXHAUSTED);
    return ids.emplace(key, static_cast<uint32_t>(next++)).first->second;
  }
};

void CheckState(const dc::DataCenterState &source, const Connections &registry) {
  Require(source.schema_version() <= 1, "数据中心配置版本不受支持");
  std::map<Key, std::set<std::string>> tags;
  for (const auto &entry : source.conn_tags().conn_tags()) {
    const auto key = Stable(entry);
    Require(registry.ids.contains(key) && !tags.contains(key), "连接标签缺少对应的唯一连接");
    auto &items = tags[key];
    for (const auto &tag : entry.tags())
      Require(!tag.empty() && items.insert(tag).second, "连接标签无效或重复");
  }
  for (const auto &route : source.routes().routes()) {
    for (const auto *endpoint : {&route.src(), &route.dst()}) {
      const auto key = Stable(*endpoint);
      Require(!endpoint->tag().empty() && registry.ids.contains(key) &&
                  (!tags.contains(key) || tags.at(key).contains(endpoint->tag())),
              "合并后的路由缺少对应连接或标签，请核对目标机保留的路由", Code::FAILED_PRECONDITION);
    }
  }
}

bool Managed(const dc::Route &route) {
  return Included(route.src().module_name()) && Included(route.dst().module_name());
}

dc::DataCenterState Center(const Part &part) {
  const auto source = Parse<dc::DataCenterState>(part.value());
  const Connections registry(source);
  CheckState(source, registry);
  dc::DataCenterState result;
  result.set_schema_version(1);
  uint32_t id = 0;
  for (const auto &[key, original] : registry.ids) {
    if (!Included(key.first)) continue;
    auto *item = result.mutable_connections()->add_conns();
    item->set_module_name(key.first);
    item->set_conn_name(key.second);
    item->set_conn_id(++id);
  }
  for (const auto &entry : source.conn_tags().conn_tags()) {
    if (!Included(entry.module_name())) continue;
    auto *copy = result.mutable_conn_tags()->add_conn_tags();
    *copy = entry;
    copy->clear_conn_id();
    std::sort(copy->mutable_tags()->begin(), copy->mutable_tags()->end());
  }
  for (const auto &route : source.routes().routes()) {
    if (!Managed(route)) continue;
    auto *copy = result.mutable_routes()->add_routes();
    *copy = route;
    copy->mutable_src()->clear_conn_id();
    copy->mutable_dst()->clear_conn_id();
  }
  if (result.has_conn_tags()) {
    auto *tables = result.mutable_conn_tags()->mutable_conn_tags();
    std::sort(tables->begin(), tables->end(), [](const auto &a, const auto &b) { return Stable(a) < Stable(b); });
  }
  if (result.has_routes()) {
    const auto order = [](const dc::Route &r) {
      return std::tie(r.src().module_name(), r.src().conn_name(), r.src().tag(),
                      r.dst().module_name(), r.dst().conn_name(), r.dst().tag());
    };
    auto *routes = result.mutable_routes()->mutable_routes();
    std::sort(routes->begin(), routes->end(), [&](const auto &a, const auto &b) { return order(a) < order(b); });
  }
  return result;
}

void MergeCenter(const Part &source, Part *target, Connections *registry) {
  const auto previous = Parse<dc::DataCenterState>(target->value());
  auto result = Parse<dc::DataCenterState>(source.value());
  result.set_schema_version(1);
  for (auto &item : *result.mutable_connections()->mutable_conns()) item.set_conn_id(registry->Resolve(Stable(item)));
  for (const auto &item : previous.connections().conns())
    if (!Included(item.module_name())) *result.mutable_connections()->add_conns() = item;
  for (const auto &table : previous.conn_tags().conn_tags())
    if (!Included(table.module_name())) *result.mutable_conn_tags()->add_conn_tags() = table;
  for (const auto &route : previous.routes().routes())
    if (!Managed(route)) *result.mutable_routes()->add_routes() = route;
  Require(registry->next <= std::numeric_limits<uint32_t>::max(), "数据中心连接编号超出范围");
  result.mutable_connections()->set_next_conn_id(static_cast<uint32_t>(registry->next));
  CheckState(result, Connections(result));
  if (!source.has_value() && !result.connections().conns_size()) target->clear_value();
  else target->set_value(Encode(result));
}

void CheckIecLink(const IEC104Proto::LinkConfig &config) {
  Require(IEC104Proto::CommunicationMode_IsValid(config.communication_mode()), "IEC104 通信模式无效");
  const auto bytes = config.point_max_asdu_bytes();
  Require(IEC104Proto::StationRole_IsValid(config.station_role()) && config.ca() <= 65535 && config.oa() <= 255 &&
              (!bytes || (bytes >= 21 && bytes <= 249)), "IEC104 链路站址或报文参数无效");
  if (config.role() == IEC104Proto::ROLE_SERVER) {
    Require(config.local().port() > 0 && config.local().port() <= 65535, "IEC104 链路监听端口无效");
    if (!config.remote().ip().empty()) {
      boost::system::error_code error;
      (void)boost::asio::ip::make_address(config.remote().ip(), error);
      Require(!error, "IEC104 允许接入的主站地址无效");
    }
  } else {
    Require(config.role() == IEC104Proto::ROLE_CLIENT && !config.remote().ip().empty() &&
                config.remote().port() > 0 && config.remote().port() <= 65535, "IEC104 远程端点无效");
  }
}

template <class T>
void Links(Part *part, int slot, Connections *registry) {
  auto data = Parse<T>(part->value());
  std::set<std::string> names;
  std::set<uint32_t> ids;
  // 模块落盘时可能遍历无序映射，按链路稳定键排序，点位与编排步骤顺序不动。
  auto *links = data.mutable_links();
  std::sort(links->begin(), links->end(), [](const auto &a, const auto &b) {
    return a.config().conn_name() < b.config().conn_name();
  });
  for (auto &link : *data.mutable_links()) {
    const auto &name = link.config().conn_name();
    Require(!name.empty() && link.conn_id() && names.insert(name).second && ids.insert(link.conn_id()).second,
            "链路配置缺少唯一的连接名或连接编号");
    link.set_conn_id(registry->Resolve({kKeys[slot].module, name}));
    if constexpr (std::is_same_v<T, IEC104Proto::LinksConfig>) {
      CheckIecLink(link.config());
      link.clear_soe_replay_generation();
    }
  }
  part->set_value(Encode(data));
}

std::map<std::string, std::string> IecPointDigests(const Part &part) {
  std::map<std::string, std::string> result;
  const auto tables = Parse<IEC104Proto::PointTablesConfig>(part.value());
  for (const auto &table : tables.point_tables()) result.emplace(table.conn_name(), Digest(Encode(table)));
  return result;
}

void SetReplayGenerations(const Image &before, Image *after) {
  auto *part = after->mutable_parts(IecLinks);
  if (!part->has_value()) return;
  auto links = Parse<IEC104Proto::LinksConfig>(part->value());
  const auto old = Parse<IEC104Proto::LinksConfig>(before.parts(IecLinks).value());
  std::map<std::string, const IEC104Proto::PersistedLink *> originals;
  for (const auto &link : old.links()) originals.emplace(link.config().conn_name(), &link);
  auto oldTables = IecPointDigests(before.parts(IecPoints));
  auto newTables = IecPointDigests(after->parts(IecPoints));
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  for (auto &link : *links.mutable_links()) {
    const auto &name = link.config().conn_name();
    const auto *previous = originals[name];
    auto generation = previous ? previous->soe_replay_generation() : 0;
    const bool changed = !previous || Encode(link.config()) != Encode(previous->config()) ||
                         previous->pending_delete() != link.pending_delete() || oldTables[name] != newTables[name];
    if (changed && (generation || link.config().soe_replay_enabled())) {
      // 仅隔离变更链路的本机旧 SOE 批次。未变更的链路必须保留正常补传能力。
      Require(generation < static_cast<uint64_t>(std::numeric_limits<int64_t>::max()), "目标机 SOE 补传批次已耗尽");
      generation = std::max(generation + 1, static_cast<uint64_t>(std::max<int64_t>(0, now)));
    }
    link.set_soe_replay_generation(generation);
  }
  part->set_value(Encode(links));
}

template <class T>
void Tables(Part *part, const Part *previous = nullptr) {
  auto data = Parse<T>(part->value());
  std::set<std::string> names;
  auto *tables = data.mutable_point_tables();
  std::sort(tables->begin(), tables->end(), [](const auto &a, const auto &b) { return a.conn_name() < b.conn_name(); });
  std::map<std::string, std::pair<uint64_t, std::string>> prior;
  if constexpr (std::is_same_v<T, ModbusTCPProto::PointTablesConfig> || std::is_same_v<T, ModbusRTUProto::PointTablesConfig>) {
    if (previous) {
      auto old = Parse<T>(previous->value());
      for (auto &item : *old.mutable_point_tables()) {
        const auto revision = item.revision();
        item.clear_revision();
        prior[item.conn_name()] = {revision, Digest(Encode(item))};
      }
    }
  }
  for (auto &table : *data.mutable_point_tables()) {
    Require(!table.conn_name().empty() && names.emplace(table.conn_name()).second, "点表缺少唯一的连接名");
    if constexpr (requires { table.clear_revision(); }) {
      Require(ValidateTemplateBindings(table.template_bindings_json()).ok(), "点表模板映射无效");
      table.clear_revision();
      if (previous) {
        const auto &[revision, hash] = prior[table.conn_name()];
        table.set_revision(hash == Digest(Encode(table)) ? revision : NextRevision(revision));
      }
    }
  }
  part->set_value(Encode(data));
}

template <class T, class Checker>
void ValidateTables(const Part &source) {
  if (!source.has_value()) return;
  const auto data = Parse<T>(source.value());
  for (const auto &table : data.point_tables()) {
    Checker checker;
    if constexpr (std::is_same_v<T, DLT645Proto::PointTablesConfig>) {
      Require(checker.Upsert(table.points(), table.blocks(), true).ok(), "DLT645 点表或数据块无效");
    } else {
      Require(checker.Upsert(table.points(), true).ok(), "恢复快照包含无效的协议点表");
    }
  }
}

template <class T>
void Mqtt(Part *part) {
  const auto data = Parse<T>(part->value());
  Require(!data.host().empty() && data.port() && data.port() <= 65535 && !data.client_id().empty(), "业务 MQTT 配置无效");
  part->set_value(Encode(data));
}

template <class T>
void Checked(Part *part, grpc::Status (*check)(const T &)) {
  auto data = Parse<T>(part->value());
  Require(check(data).ok(), "快照中的控制组、计算组或已确认控制参数无效");
  const auto byName = [](auto *items) {
    std::sort(items->begin(), items->end(), [](const auto &a, const auto &b) { return a.group_name() < b.group_name(); });
  };
  if constexpr (requires { data.mutable_profiles(); }) byName(data.mutable_profiles());
  if constexpr (requires { data.mutable_groups(); }) byName(data.mutable_groups());
  if constexpr (requires { data.mutable_persisted_groups(); }) {
    auto *entries = data.mutable_persisted_groups();
    std::sort(entries->begin(), entries->end(), [](const auto &a, const auto &b) {
      return a.config().group_name() < b.config().group_name();
    });
  }
  part->set_value(Encode(data));
}

void Dial(Part *part, const Part *previous) {
  auto data = Parse<CellularDialerProto::DialerConfig>(part->value());
  Require(CellularDialer::ValidateConfig(data).empty(), "蜂窝拨号设置无效");
  if (previous) data.set_revision(NextRevision(Parse<CellularDialerProto::DialerConfig>(previous->value()).revision()));
  else data.clear_revision();
  part->set_value(Encode(data));
}

void ModuleList(Part *part, const Part *previous, bool network) {
  const auto incoming = Parse<ModuleManagerProto::ModuleInfos>(part->value());
  ModuleManagerProto::ModuleInfos result;
  for (const auto &module : incoming.module_info()) {
    if (!Included(module.module_name()) || (!network && module.module_name() == "CellularDialer")) continue;
    result.add_module_info()->set_module_name(module.module_name());
  }
  if (previous) {
    const auto local = Parse<ModuleManagerProto::ModuleInfos>(previous->value());
    for (int i = 0; i < local.module_info_size(); ++i) {
      const auto &module = local.module_info(i);
      if (!KeepLocalModule(module.module_name(), network)) continue;
      *result.add_module_info() = module;
      // 仅恢复业务时，原蜂窝项的字段和位置均属于目标机。
      if (!network && module.module_name() == "CellularDialer") {
        auto *entries = result.mutable_module_info();
        for (int j = entries->size() - 1; j > i; --j) entries->SwapElements(j, j - 1);
      }
    }
  }
  if (!part->has_value() && !result.module_info_size()) part->clear_value();
  else part->set_value(Encode(result));
}

void ResolveLegacySequences(Part *part, const Part &state) {
  if (!part->has_value()) return;
  auto sequences = Parse<co::SequencesConfig>(part->value());
  std::map<uint32_t, Key> keys;
  bool changed = false;
  for (auto &sequence : *sequences.mutable_configs()) {
    for (auto &step : *sequence.mutable_steps()) {
      if (!step.has_verification()) continue;
      auto *point = step.mutable_verification()->mutable_status_source();
      if (!point->module_name().empty() && !point->conn_name().empty()) continue;
      if (keys.empty()) {
        const auto center = Parse<dc::DataCenterState>(state.value());
        for (const auto &entry : center.connections().conns()) keys.emplace(entry.conn_id(), Stable(entry));
      }
      const auto found = keys.find(point->conn_id());
      Require(found != keys.end(), "命令编排中的历史遥信确认点无法解析到稳定连接");
      point->set_module_name(found->second.first);
      point->set_conn_name(found->second.second);
      changed = true;
    }
  }
  if (changed) part->set_value(Encode(sequences));
}

bool IncludedWorkflow(const co::WorkflowConfig &config) {
  if (config.has_trigger() && !Included(config.trigger().module_name())) return false;
  for (const auto &step : config.steps()) {
    if (!Included(step.source().module_name())) return false;
    if (step.has_verification() && !Included(step.verification().status_source().module_name())) return false;
  }
  return true;
}

void SequenceList(Part *part, const Part *previous) {
  const auto incoming = Parse<co::SequencesConfig>(part->value());
  Require(ControlOrchestrator::ValidateSequencesConfig(incoming).ok(), "命令编排设置无效");
  co::SequencesConfig result;
  for (const auto &entry : incoming.configs()) {
    if (!IncludedWorkflow(entry)) continue;
    auto *copy = result.add_configs();
    *copy = entry;
    if (copy->has_trigger()) copy->mutable_trigger()->clear_conn_id();
    for (auto &step : *copy->mutable_steps()) {
      step.mutable_source()->clear_conn_id();
      if (step.has_verification()) step.mutable_verification()->mutable_status_source()->clear_conn_id();
    }
  }
  if (previous) {
    const auto local = Parse<co::SequencesConfig>(previous->value());
    for (const auto &entry : local.configs())
      if (!IncludedWorkflow(entry)) *result.add_configs() = entry;
  }
  auto *sequences = result.mutable_configs();
  std::sort(sequences->begin(), sequences->end(), [](const auto &a, const auto &b) {
    return a.sequence_name() < b.sequence_name();
  });
  Require(ControlOrchestrator::ValidateSequencesConfig(result).ok(), "命令编排配置无效或与本机保留项冲突");
  if (!part->has_value() && !result.configs_size()) part->clear_value();
  else part->set_value(Encode(result));
}

void Translate(int slot, Part *part, Connections *registry, const Part *previous = nullptr, bool network = true) {
  if (slot == Modules) return ModuleList(part, previous, network);
  if (slot == Sequences) return SequenceList(part, previous);
  if (!part->has_value()) return;
  switch (slot) {
  case IecLinks: return Links<IEC104Proto::LinksConfig>(part, slot, registry);
  case RtuLinks: return Links<ModbusRTUProto::LinksConfig>(part, slot, registry);
  case TcpLinks: return Links<ModbusTCPProto::LinksConfig>(part, slot, registry);
  case DltLinks: return Links<DLT645Proto::LinksConfig>(part, slot, registry);
  case IecPoints: return Tables<IEC104Proto::PointTablesConfig>(part);
  case RtuPoints: return Tables<ModbusRTUProto::PointTablesConfig>(part, previous);
  case TcpPoints: return Tables<ModbusTCPProto::PointTablesConfig>(part, previous);
  case DltPoints: return Tables<DLT645Proto::PointTablesConfig>(part);
  case RtuMqtt: return Mqtt<ModbusRTUProto::MqttConfig>(part);
  case DltMqtt: return Mqtt<DLT645Proto::MqttConfig>(part);
  case Agc: return Checked(part, AGC::ValidateGroupsConfig);
  case Profiles: return Checked(part, AGC::ValidateControlProfilesConfig);
  case Avc: return Checked(part, AVC::ValidateGroupsConfig);
  case Calc: return Checked(part, ::Calc::ValidateGroupsConfig);
  case Dialer: return Dial(part, previous);
  case Access: {
    auto data = Parse<wire::Access>(part->value());
    ValidateAccess(data);
    if (previous) data.set_revision(NextRevision(Parse<wire::Access>(previous->value()).revision()));
    else data.clear_revision();
    part->set_value(Encode(data));
    return;
  }
  default: Require(false, "未知的快照配置项");
  }
}
}  // namespace

std::string Digest(std::string_view bytes) {
  unsigned char hash[SHA256_DIGEST_LENGTH];
  Require(SHA256(reinterpret_cast<const unsigned char *>(bytes.data()), bytes.size(), hash) != nullptr,
          "配置摘要计算失败", Code::INTERNAL);
  static constexpr char hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(sizeof(hash) * 2);
  for (const auto byte : hash) {
    out.push_back(hex[byte >> 4]);
    out.push_back(hex[byte & 15]);
  }
  return out;
}

std::string Encode(const google::protobuf::Message &message) {
  std::string result;
  {
    google::protobuf::io::StringOutputStream stream(&result);
    google::protobuf::io::CodedOutputStream output(&stream);
    output.SetSerializationDeterministic(true);
    Require(message.SerializeToCodedStream(&output) && !output.HadError(), "配置编码失败", Code::INTERNAL);
  }
  return result;
}

Image Project(const Image &raw, bool legacy) {
  CheckLayout(raw);
  if (legacy) Require(raw.parts(Access).has_value(), "旧快照缺少平台接入与普通外网设置");
  Image result = raw;
  if (!legacy) {
    result.set_version(2);
    result.mutable_parts(Access)->clear_value();
  }
  const auto state = Center(raw.parts(State));
  if (raw.parts(State).has_value()) result.mutable_parts(State)->set_value(Encode(state));
  Connections registry(state);
  ResolveLegacySequences(result.mutable_parts(Sequences), raw.parts(State));
  for (int slot = IecLinks; slot <= Access; ++slot) Translate(slot, result.mutable_parts(slot), &registry);
  ProjectStartup(result.mutable_parts(Boot));
  Require(result.ByteSizeLong() <= kMaximumPayload, "配置快照超过 64 MiB 限制", Code::RESOURCE_EXHAUSTED);
  return result;
}

Image Decode(std::string_view payload, RestoreScope scope) {
  Require(scope.valid(), "恢复范围为空、包含未知项或与旧设置冲突");
  Require(!payload.empty() && payload.size() <= kMaximumPayload, "配置快照为空或超过 64 MiB 上限");
  // 解析消息前检查固定分区数量，避免由大量空分区触发远超传输上限的对象分配。
  google::protobuf::io::CodedInputStream input(reinterpret_cast<const uint8_t *>(payload.data()), static_cast<int>(payload.size()));
  uint32_t version = 0;
  Require(input.ReadTag() == 8 && input.ReadVarint32(&version) && (version == 1 || version == 2),
          "快照版本不受支持");
  for (int slot = 0; slot < Count; ++slot) {
    uint32_t length = 0;
    Require(input.ReadTag() == 18 && input.ReadVarint32(&length) && length <= kMaximumPayload &&
                input.Skip(static_cast<int>(length)), "快照分区不完整");
  }
  if (version == 2) {
    uint32_t length = 0;
    Require(input.ReadTag() == 26 && input.ReadVarint32(&length) && length > 0 && length <= kMaximumVertical &&
                input.Skip(static_cast<int>(length)), "纵密分区不完整");
  }
  Require(input.CurrentPosition() == static_cast<int>(payload.size()), "快照包含未授权的额外内容");
  auto image = Parse<Image>(payload);
  CheckLayout(image);
  if (version == 1) {
    Require(!scope.dispatch() && !scope.vertical(), "旧版快照仅支持恢复业务配置", Code::FAILED_PRECONDITION);
  } else {
    const auto external = DecodeVertical(image.vertical_json());
    Require(!image.parts(Access).has_value(), "新版快照禁止携带平台接入与普通外网设置");
    if (scope.mask && scope.dispatch())
      Require(external.addresses == "ready" || external.addresses == "missing",
              "调度专网地址采集未完成", Code::FAILED_PRECONDITION);
    if (scope.vertical())
      Require(external.device == "ready", "纵密装置采集未完成", Code::FAILED_PRECONDITION);
  }
  // 未选业务时仍校验完整包结构和所选分区，禁止将来源的业务关联带入目标机。
  if (!scope.business()) {
    Require(Encode(image) == payload, "快照包含非规范编码");
    if (scope.dispatch()) {
      auto dial = image.parts(Dialer);
      auto modules = image.parts(Modules);
      auto startup = image.parts(Boot);
      if (dial.has_value()) Dial(&dial, nullptr);
      ModuleList(&modules, nullptr, true);
      ProjectStartup(&startup);
      Require(Equal(dial, image.parts(Dialer)) && Equal(modules, image.parts(Modules)) && Equal(startup, image.parts(Boot)),
              "专网拨号或模块列表不符合快照格式");
    }
    return image;
  }
  // 重新投影必须逐字节相等，禁止额外字段、未授权分区、非规范编码和可变状态进入写入阶段。
  Require(Encode(Project(image, version == 1)) == payload, "快照包含不受支持的字段或非规范配置");
  ValidateTables<IEC104Proto::PointTablesConfig, IEC104::PointTable>(image.parts(IecPoints));
  ValidateTables<DLT645Proto::PointTablesConfig, DLT645::PointTable>(image.parts(DltPoints));
  ValidateTables<ModbusRTUProto::PointTablesConfig, ModbusRTU::PointTable>(image.parts(RtuPoints));
  ValidateTables<ModbusTCPProto::PointTablesConfig, ModbusRTU::PointTable>(image.parts(TcpPoints));
  return image;
}

Image Merge(const Image &incoming, const Image &current, const Image &raw, RestoreScope scope) {
  Require(scope.valid() && !scope.verticalOnly(), "恢复范围不允许写入下位机配置");
  Image result = raw;
  if (!scope.business()) {
    if (!Equal(incoming.parts(Dialer), current.parts(Dialer))) {
      auto *dial = result.mutable_parts(Dialer);
      *dial = incoming.parts(Dialer);
      if (dial->has_value()) Dial(dial, &raw.parts(Dialer));
    }
    MergeDialerEntries(incoming, current, &result);
    return result;
  }
  Connections registry(Parse<dc::DataCenterState>(raw.parts(State).value()));
  if (!Equal(incoming.parts(State), current.parts(State)))
    MergeCenter(incoming.parts(State), result.mutable_parts(State), &registry);
  // 即使来源是旧版，平台接入、普通外网和 SSH 也始终沿用目标机文件。
  for (int slot = IecLinks; slot < Access; ++slot) {
    if (Equal(incoming.parts(slot), current.parts(slot))) continue;
    if (!scope.dispatch() && (slot == Dialer || (slot == Modules && SameBusinessEntries(incoming, current, slot)))) continue;
    auto *part = result.mutable_parts(slot);
    *part = incoming.parts(slot);
    if (slot == Sequences) {
      Part previous = raw.parts(Sequences);
      ResolveLegacySequences(&previous, raw.parts(State));
      SequenceList(part, &previous);
    } else {
      Translate(slot, part, &registry, &raw.parts(slot), scope.dispatch());
    }
  }
  if (!Equal(incoming.parts(IecLinks), current.parts(IecLinks)) ||
      !Equal(incoming.parts(IecPoints), current.parts(IecPoints))) SetReplayGenerations(raw, &result);
  MergeStartup(incoming, current, scope.dispatch(), &result);
  return result;
}
}  // namespace mskdsp::backup::detail
