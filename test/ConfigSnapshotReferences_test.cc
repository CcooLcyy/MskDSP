#include <gtest/gtest.h>

#include <cstdint>
#include <string>

#include "../src/PlatformAgent/ConfigSnapshotInternal.hpp"
#include "AGC.pb.h"
#include "AVC.pb.h"
#include "Calc.pb.h"
#include "ControlOrchestrator.pb.h"
#include "DLT645.pb.h"
#include "DataCenter.pb.h"
#include "IEC104.pb.h"
#include "ModbusRTU.pb.h"
#include "ModbusTCP.pb.h"

namespace {
namespace dc = DataCenterProto;
namespace snap = mskdsp::backup::detail;
using mskdsp::backup::RestoreScope;

void Put(snap::Image &image, snap::Slot slot, const google::protobuf::Message &data) {
  image.mutable_parts(slot)->set_value(snap::Encode(data));
}

dc::Endpoint Point(dc::DataCenterState &state, const std::string &module, const std::string &name, const std::string &tag) {
  dc::Endpoint point;
  point.set_module_name(module);
  point.set_conn_name(name);
  point.set_tag(tag);
  for (const auto &conn : state.connections().conns()) {
    if (conn.module_name() == module && conn.conn_name() == name) return point;
  }
  auto *conn = state.mutable_connections()->add_conns();
  conn->set_module_name(module);
  conn->set_conn_name(name);
  conn->set_conn_id(state.connections().conns_size());
  return point;
}

void Route(dc::DataCenterState &state, const dc::Endpoint &from, const dc::Endpoint &to) {
  auto *route = state.mutable_routes()->add_routes();
  *route->mutable_src() = from;
  *route->mutable_dst() = to;
}

void AddRtu(snap::Image &image, const std::string &name) {
  auto links = snap::Parse<ModbusRTUProto::LinksConfig>(image.parts(snap::RtuLinks).value());
  auto *link = links.add_links();
  link->set_conn_id(links.links_size());
  link->mutable_config()->set_conn_name(name);
  link->mutable_config()->set_transport_type(ModbusRTUProto::TRANSPORT_SERIAL);
  Put(image, snap::RtuLinks, links);
  auto tables = snap::Parse<ModbusRTUProto::PointTablesConfig>(image.parts(snap::RtuPoints).value());
  auto *table = tables.add_point_tables();
  table->set_conn_name(name);
  auto *read = table->add_points();
  read->set_tag("实测");
  read->set_function(ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS);
  read->set_type(ModbusRTUProto::DATA_TYPE_INT16);
  auto *write = table->add_points();
  write->set_tag("设点");
  write->set_function(ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER);
  write->set_type(ModbusRTUProto::DATA_TYPE_UINT16);
  auto *status = table->add_points();
  status->set_tag("开关状态");
  status->set_function(ModbusRTUProto::FUNCTION_READ_COILS);
  status->set_type(ModbusRTUProto::DATA_TYPE_BOOL);
  Put(image, snap::RtuPoints, tables);
}

void Check(const snap::Image &before, const snap::Image &merged, uint32_t parts) {
  snap::ValidateSelectedReferences(before, merged, RestoreScope::Selected(RestoreScope::kBusiness | parts));
}

void ExpectConflict(const snap::Image &before, const snap::Image &merged, uint32_t parts, const std::string &point,
                    const std::string &reason = {}) {
  try {
    Check(before, merged, parts);
    FAIL() << "合并后的配置应拒绝恢复";
  } catch (const grpc::Status &status) {
    EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    EXPECT_TRUE(status.error_message().starts_with("恢复冲突："));
    EXPECT_NE(status.error_message().find(point), std::string::npos) << status.error_message();
    if (!reason.empty()) {
      EXPECT_NE(status.error_message().find(reason), std::string::npos) << status.error_message();
    }
  }
}

// 旧目录仍然含有实测点，协议点表移除实测点会导致重载时裁剪保留路由。无关业务不受该问题影响。
TEST(ConfigSnapshotReferences, RejectsDanglingPointDespiteStaleRegistry) {
  auto original = snap::Blank();
  AddRtu(original, "逆变器");
  dc::DataCenterState state;
  Route(state, Point(state, "ModbusRTU", "逆变器", "实测"), Point(state, "IEC104", "调度", "有功"));
  auto *tags = state.mutable_conn_tags()->add_conn_tags();
  tags->set_module_name("ModbusRTU");
  tags->set_conn_name("逆变器");
  tags->add_tags("实测");
  Put(original, snap::State, state);
  auto merged = original;
  merged.mutable_parts(snap::RtuPoints)->clear_value();
  ExpectConflict(original, merged, RestoreScope::kRtu, "ModbusRTU/逆变器/实测");
  EXPECT_NO_THROW(Check(merged, merged, RestoreScope::kTcp));
  // 运行时若发现普通点占用系统通信标签，会放弃整张表，即使引用的实测点本身没变。
  auto tables = snap::Parse<ModbusRTUProto::PointTablesConfig>(original.parts(snap::RtuPoints).value());
  tables.mutable_point_tables(0)->mutable_points(1)->set_tag("__communication_state");
  Put(merged, snap::RtuPoints, tables);
  ExpectConflict(original, merged, RestoreScope::kRtu, "ModbusRTU/逆变器/__communication_state");
}

// 仅恢复路由也校验目标机的真实点，兼容系统标签、数据块子项、旧控制组和计算派生标签。
TEST(ConfigSnapshotReferences, ChecksRestoredRoutesAgainstDerivedAndLocalPoints) {
  auto merged = snap::Blank();
  AddRtu(merged, "逆变器");
  IEC104Proto::LinksConfig iec;
  iec.add_links()->mutable_config()->set_conn_name("调度");
  Put(merged, snap::IecLinks, iec);
  DLT645Proto::LinksConfig links;
  links.add_links()->mutable_config()->set_conn_name("关口表");
  Put(merged, snap::DltLinks, links);
  DLT645Proto::PointTablesConfig tables;
  auto *table = tables.add_point_tables();
  table->set_conn_name("关口表");
  table->add_blocks()->add_items()->set_tag("电量");
  Put(merged, snap::DltPoints, tables);
  AGCProto::GroupsConfig agc;
  agc.add_groups()->set_group_name("有功");
  Put(merged, snap::Agc, agc);
  AVCProto::GroupsConfig avc;
  avc.add_persisted_groups()->mutable_config()->set_group_name("无功");
  Put(merged, snap::Avc, avc);
  CalcProto::GroupsConfig calc;
  auto *group = calc.add_persisted_groups()->mutable_config();
  group->set_group_name("计算");
  group->add_items()->set_item_name("合计");
  Put(merged, snap::Calc, calc);
  dc::DataCenterState state;
  const auto local = Point(state, "BoardIO", "输出", "信号");
  Route(state, Point(state, "ModbusRTU", "逆变器", "__communication_state"), local);
  Route(state, Point(state, "AGC", "有功", "AGC功能投入"), local);
  Route(state, Point(state, "AVC", "无功", "理论可调无功下限"), local);
  Route(state, Point(state, "DLT645", "关口表", "电量"), Point(state, "Calc", "计算", "合计/left_input"));
  Route(state, Point(state, "Calc", "计算", "合计/result"), Point(state, "IEC104", "调度", "__time_sync__"));
  Put(merged, snap::State, state);
  EXPECT_NO_THROW(Check(snap::Blank(), merged, RestoreScope::kRoutes));
  iec.mutable_links(0)->mutable_config()->set_time_sync_tag("自定义对时");
  Put(merged, snap::IecLinks, iec);
  ExpectConflict(snap::Blank(), merged, RestoreScope::kRoutes, "IEC104/调度/__time_sync__");
}

// 仅恢复关联路由时，未选 TCP 也须验证新路由的目标确实为可写点，不影响无关的历史路由。
TEST(ConfigSnapshotReferences, ChecksUnselectedPeerOnlyForRelatedRoutes) {
  auto merged = snap::Blank();
  IEC104Proto::LinksConfig iec;
  iec.add_links()->mutable_config()->set_conn_name("调度");
  Put(merged, snap::IecLinks, iec);
  IEC104Proto::PointTablesConfig commands;
  auto *mapping = commands.add_point_tables();
  mapping->set_conn_name("调度");
  auto *command = mapping->add_points();
  command->set_tag("遥调");
  command->set_ioa(0x6201);
  command->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  command->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST);
  Put(merged, snap::IecPoints, commands);
  ModbusTCPProto::LinksConfig links;
  links.add_links()->mutable_config()->set_conn_name("网关");
  Put(merged, snap::TcpLinks, links);
  ModbusTCPProto::PointTablesConfig tables;
  auto *table = tables.add_point_tables();
  table->set_conn_name("网关");
  auto *point = table->add_points();
  point->set_tag("设点");
  point->set_type(ModbusRTUProto::DATA_TYPE_UINT16);
  point->set_function(ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER);
  Put(merged, snap::TcpPoints, tables);
  dc::DataCenterState state;
  Route(state, Point(state, "DLT645", "旧表", "电量"), Point(state, "Calc", "旧组", "电量/left_input"));
  Put(merged, snap::State, state);
  const auto original = merged;
  Route(state, Point(state, "IEC104", "调度", "遥调"), Point(state, "ModbusTCP", "网关", "设点"));
  Put(merged, snap::State, state);
  constexpr auto related = RestoreScope::kIec | RestoreScope::kRoutes | RestoreScope::kRelatedRoutes;
  EXPECT_NO_THROW(Check(original, merged, related));
  point->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  Put(merged, snap::TcpPoints, tables);
  ExpectConflict(original, merged, related, "ModbusTCP/网关/设点");
}

// 回显随可控成员派生，只允许作来源。给调度增加回显不能拆散原有写后回读。
TEST(ConfigSnapshotReferences, RestoresMemberEchoSeparatelyFromControlAndFeedback) {
  auto original = snap::Blank();
  AddRtu(original, "甲");
  AGCProto::GroupsConfig groups;
  auto *group = groups.add_persisted_groups()->mutable_config();
  group->set_group_name("总控");
  auto *member = group->add_members();
  member->set_member_name("一号机");
  member->set_controllable(true);
  member->mutable_p_set()->mutable_signal()->set_tag("给定");
  member->mutable_p_meas()->set_tag("反馈");
  Put(original, snap::Agc, groups);
  IEC104Proto::LinksConfig links;
  links.add_links()->mutable_config()->set_conn_name("调度");
  Put(original, snap::IecLinks, links);
  IEC104Proto::PointTablesConfig tables;
  auto *table = tables.add_point_tables();
  table->set_conn_name("调度");
  auto *point = table->add_points();
  point->set_tag("调度命令返回值");
  point->set_ioa(16397);
  point->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  point->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  Put(original, snap::IecPoints, tables);
  dc::DataCenterState state;
  Route(state, Point(state, "AGC", "总控", "给定"), Point(state, "ModbusRTU", "甲", "设点"));
  Route(state, Point(state, "ModbusRTU", "甲", "实测"), Point(state, "AGC", "总控", "反馈"));
  Put(original, snap::State, state);
  auto merged = original;
  const auto echo = Point(state, "AGC", "总控", "AGC单机命令回显/给定");
  const auto target = Point(state, "IEC104", "调度", "调度命令返回值");
  Route(state, echo, target);
  Put(merged, snap::State, state);
  EXPECT_NO_THROW(Check(original, merged, RestoreScope::kRoutes));
  auto disabled = merged;
  member->set_controllable(false);
  Put(disabled, snap::Agc, groups);
  ExpectConflict(merged, disabled, RestoreScope::kAgc, "AGC/总控/AGC单机命令回显/给定");
  Route(state, target, echo);
  Put(merged, snap::State, state);
  ExpectConflict(original, merged, RestoreScope::kRoutes, "AGC/总控/AGC单机命令回显/给定", "读写方向");
}

// 局部替换不能破坏已有写后回读，原本按普通路由传输或整组从备份恢复的配置不要求配对。
TEST(ConfigSnapshotReferences, ProtectsExistingRtuFeedbackOnlyDuringPartialRestore) {
  auto original = snap::Blank();
  AddRtu(original, "甲");
  AddRtu(original, "乙");
  AGCProto::GroupsConfig groups;
  auto *group = groups.add_persisted_groups()->mutable_config();
  group->set_group_name("总控");
  auto *member = group->add_members();
  member->set_member_name("一号机");
  member->set_controllable(true);
  member->mutable_p_set()->mutable_signal()->set_tag("给定");
  member->mutable_p_meas()->set_tag("反馈");
  Put(original, snap::Agc, groups);
  dc::DataCenterState state;
  Route(state, Point(state, "AGC", "总控", "给定"), Point(state, "ModbusRTU", "甲", "设点"));
  Route(state, Point(state, "ModbusRTU", "甲", "实测"), Point(state, "AGC", "总控", "反馈"));
  Put(original, snap::State, state);
  EXPECT_NO_THROW(Check(snap::Blank(), original, RestoreScope::kRoutes));
  auto merged = original;
  *state.mutable_routes()->mutable_routes(1)->mutable_src() = Point(state, "ModbusRTU", "乙", "实测");
  Put(merged, snap::State, state);
  ExpectConflict(original, merged, RestoreScope::kRoutes, "AGC/总控/给定", "写后回读");
  constexpr auto combined = RestoreScope::kRtu | RestoreScope::kAgc | RestoreScope::kRoutes | RestoreScope::kRelatedRoutes;
  EXPECT_NO_THROW(Check(merged, merged, RestoreScope::kAllParts));
  EXPECT_NO_THROW(Check(merged, merged, RestoreScope::kRtu));
  EXPECT_NO_THROW(Check(snap::Blank(), merged, RestoreScope::kRoutes));
  EXPECT_NO_THROW(Check(original, merged, combined));
  EXPECT_NO_THROW(Check(original, merged, RestoreScope::kAllParts));
  state.mutable_routes()->mutable_routes()->RemoveLast();
  Put(merged, snap::State, state);
  ExpectConflict(original, merged, RestoreScope::kRoutes, "AGC/总控/给定");
  EXPECT_NO_THROW(Check(merged, merged, RestoreScope::kAgc));
  Route(state, Point(state, "AGC", "总控", "给定"), Point(state, "ModbusRTU", "乙", "设点"));
  Put(merged, snap::State, state);
  EXPECT_NO_THROW(Check(snap::Blank(), merged, RestoreScope::kAllParts));
  EXPECT_NO_THROW(Check(merged, merged, RestoreScope::kRtu));
  merged = original;
  auto tables = snap::Parse<ModbusRTUProto::PointTablesConfig>(merged.parts(snap::RtuPoints).value());
  tables.mutable_point_tables(0)->mutable_points(1)->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  Put(merged, snap::RtuPoints, tables);
  ExpectConflict(original, merged, RestoreScope::kRtu, "ModbusRTU/甲/设点");
  merged = original;
  auto links = snap::Parse<ModbusRTUProto::LinksConfig>(original.parts(snap::RtuLinks).value());
  auto *plan = links.mutable_links(0)->mutable_config()->mutable_read_plan();
  plan->set_mode(ModbusRTUProto::READ_PLAN_MODE_EXPLICIT);
  auto *block = plan->add_blocks();
  block->set_function(ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS);
  block->set_start(5);
  block->set_quantity(2);
  Put(merged, snap::RtuLinks, links);
  ExpectConflict(original, merged, RestoreScope::kRtu, "ModbusRTU/甲/实测", "写后回读");
  // 路由拓扑虽满足配对，原来的显式读计划却从未覆盖该点，本来就只能沿用普通写。
  EXPECT_NO_THROW(Check(merged, merged, RestoreScope::kAllParts));
  auto ordinary = merged;
  Put(ordinary, snap::State, state);
  EXPECT_NO_THROW(Check(merged, ordinary, RestoreScope::kRoutes));
  ordinary = original;
  state.clear_routes();
  Put(ordinary, snap::State, state);
  EXPECT_NO_THROW(Check(original, ordinary, RestoreScope::kRoutes));

  // 仅改 AGC 的反馈标签时仍按组名和成员名追溯原本可用的配对。
  merged = original;
  member->mutable_p_meas()->set_tag("其他实测");
  Put(merged, snap::Agc, groups);
  ExpectConflict(original, merged, RestoreScope::kAgc, "AGC/总控/给定");
}

// 没有触发点的编排直接用步骤源点发同步命令，单选编排也必须核对现有路由的目的数。
TEST(ConfigSnapshotReferences, SelectedDirectWorkflowRequiresUniqueCommandTarget) {
  auto image = snap::Blank();
  dc::DataCenterState state;
  ControlOrchestratorProto::SequencesConfig sequences;
  auto *workflow = sequences.add_configs();
  workflow->set_sequence_name("直接控制");
  auto *step = workflow->add_steps();
  step->set_step_name("合闸");
  *step->mutable_source() = Point(state, "BoardIO", "输入", "按钮");
  Put(image, snap::State, state);
  Put(image, snap::Sequences, sequences);
  ExpectConflict(image, image, RestoreScope::kSequences, "BoardIO/输入/按钮");
  Route(state, step->source(), Point(state, "BoardIO", "输出", "一号"));
  Put(image, snap::State, state);
  EXPECT_NO_THROW(Check(image, image, RestoreScope::kSequences));
  Route(state, step->source(), Point(state, "BoardIO", "输出", "二号"));
  Put(image, snap::State, state);
  ExpectConflict(image, image, RestoreScope::kSequences, "BoardIO/输入/按钮");
  EXPECT_NO_THROW(Check(image, image, RestoreScope::kTcp));
  // 手工编排自身发命令，无需对应协议发布这个标签，写寄存器点也可作为命令源。
  AddRtu(image, "甲");
  state.clear_routes();
  *step->mutable_source() = Point(state, "ModbusRTU", "甲", "设点");
  Route(state, step->source(), Point(state, "BoardIO", "输出", "一号"));
  Put(image, snap::State, state);
  Put(image, snap::Sequences, sequences);
  EXPECT_NO_THROW(Check(image, image, RestoreScope::kAllParts));
}

// 保留编排的历史数字遥信编号必须仍指向原连接，不能因同名标签或编号复用而换到另一台设备。
TEST(ConfigSnapshotReferences, KeepsLegacyVerificationOnItsOriginalConnection) {
  auto original = snap::Blank();
  AddRtu(original, "甲");
  AddRtu(original, "乙");
  dc::DataCenterState state;
  Point(state, "ModbusRTU", "甲", "开关状态");
  Point(state, "ModbusRTU", "乙", "开关状态");
  ControlOrchestratorProto::SequencesConfig sequences;
  auto *workflow = sequences.add_configs();
  workflow->set_sequence_name("开闸");
  auto *step = workflow->add_steps();
  *step->mutable_source() = Point(state, "BoardIO", "输出", "开闸");
  auto *verify = step->mutable_verification()->mutable_status_source();
  verify->set_conn_id(1);
  verify->set_tag("开关状态");
  Put(original, snap::State, state);
  Put(original, snap::Sequences, sequences);
  EXPECT_NO_THROW(Check(original, original, RestoreScope::kRtu));
  auto merged = original;
  state.mutable_connections()->mutable_conns(0)->set_conn_id(2);
  state.mutable_connections()->mutable_conns(1)->set_conn_id(1);
  Put(merged, snap::State, state);
  ExpectConflict(original, merged, RestoreScope::kRtu, "ModbusRTU/甲/开关状态");
  merged = original;
  auto tables = snap::Parse<ModbusRTUProto::PointTablesConfig>(original.parts(snap::RtuPoints).value());
  auto *status = tables.mutable_point_tables(0)->mutable_points(2);
  status->set_function(ModbusRTUProto::FUNCTION_WRITE_SINGLE_COIL);
  Put(merged, snap::RtuPoints, tables);
  ExpectConflict(original, merged, RestoreScope::kRtu, "ModbusRTU/甲/开关状态", "BOOL");
  status->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  status->set_type(ModbusRTUProto::DATA_TYPE_UINT16);
  Put(merged, snap::RtuPoints, tables);
  ExpectConflict(original, merged, RestoreScope::kRtu, "ModbusRTU/甲/开关状态", "BOOL");
}

// TCP 编排确认可使用寄存器位状态，但同名普通数值点和写线圈均不能提供 BOOL 源值。
TEST(ConfigSnapshotReferences, RequiresReadableBooleanTcpVerification) {
  auto original = snap::Blank();
  dc::DataCenterState state;
  ControlOrchestratorProto::SequencesConfig sequences;
  auto *workflow = sequences.add_configs();
  workflow->set_sequence_name("开闸");
  auto *step = workflow->add_steps();
  *step->mutable_source() = Point(state, "BoardIO", "输出", "开闸");
  auto *verify = step->mutable_verification();
  *verify->mutable_status_source() = Point(state, "ModbusTCP", "网关", "分位");
  verify->mutable_expected_value()->set_bool_value(true);
  Put(original, snap::State, state);
  Put(original, snap::Sequences, sequences);
  ModbusTCPProto::LinksConfig links;
  links.add_links()->mutable_config()->set_conn_name("网关");
  Put(original, snap::TcpLinks, links);
  ModbusTCPProto::PointTablesConfig tables;
  auto *table = tables.add_point_tables();
  table->set_conn_name("网关");
  auto *status = table->add_points();
  status->set_tag("分位");
  status->set_type(ModbusRTUProto::DATA_TYPE_BOOL);
  status->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  status->set_bit_index(1);
  Put(original, snap::TcpPoints, tables);
  EXPECT_NO_THROW(Check(original, original, RestoreScope::kTcp));
  auto merged = original;
  status->clear_bit_index();
  status->set_type(ModbusRTUProto::DATA_TYPE_UINT16);
  Put(merged, snap::TcpPoints, tables);
  ExpectConflict(original, merged, RestoreScope::kTcp, "ModbusTCP/网关/分位", "BOOL");
  status->set_type(ModbusRTUProto::DATA_TYPE_BOOL);
  status->set_function(ModbusRTUProto::FUNCTION_WRITE_SINGLE_COIL);
  Put(merged, snap::TcpPoints, tables);
  ExpectConflict(original, merged, RestoreScope::kTcp, "ModbusTCP/网关/分位", "BOOL");
}

// 内部路由两端都存在时，也不能把保留编排的步骤改发给不同的实际目标。
TEST(ConfigSnapshotReferences, RestoredRoutesMustMatchRetainedWorkflow) {
  auto original = snap::Blank();
  dc::DataCenterState state;
  ControlOrchestratorProto::SequencesConfig sequences;
  auto *workflow = sequences.add_configs();
  workflow->set_sequence_name("开闸");
  *workflow->mutable_trigger() = Point(state, "BoardIO", "输入", "触发");
  auto *step = workflow->add_steps();
  step->set_step_name("合一");
  *step->mutable_source() = Point(state, "BoardIO", "输出", "一号");
  Route(state, workflow->trigger(), Point(state, "ControlOrchestrator", "control-orchestrator", "trigger:开闸"));
  Route(state, Point(state, "ControlOrchestrator", "control-orchestrator", "step:开闸:合一"), step->source());
  Put(original, snap::State, state);
  Put(original, snap::Sequences, sequences);
  EXPECT_NO_THROW(Check(snap::Blank(), original, RestoreScope::kRoutes));
  // 无触发编排通过外部触发源调用前一条编排，内部点校验不能依赖持久化顺序。
  const auto trigger = workflow->trigger();
  auto *caller = sequences.add_configs();
  caller->set_sequence_name("联动");
  auto *call = caller->add_steps();
  call->set_step_name("转交开闸");
  *call->mutable_source() = trigger;
  Put(original, snap::Sequences, sequences);
  EXPECT_NO_THROW(Check(original, original, RestoreScope::kAllParts));
  sequences.mutable_configs()->SwapElements(0, 1);
  Put(original, snap::Sequences, sequences);
  EXPECT_NO_THROW(Check(original, original, RestoreScope::kAllParts));
  auto merged = original;
  state.mutable_routes()->mutable_routes(1)->mutable_dst()->set_tag("二号");
  Put(merged, snap::State, state);
  ExpectConflict(original, merged, RestoreScope::kRoutes, "step:开闸:合一");
}
}  // namespace
