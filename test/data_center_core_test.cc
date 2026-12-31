#include <gtest/gtest.h>

#include <algorithm>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

#include "AgcWriteRegistry.h"
#include "DataCenterCore.h"

namespace {
using DataCenter::DataCenterCore;

DataCenterProto::Endpoint MakeEndpoint(uint32_t connId, std::string tag) {
  DataCenterProto::Endpoint ep;
  ep.set_conn_id(connId);
  ep.set_tag(std::move(tag));
  return ep;
}

DataCenterProto::Endpoint MakeStableEndpoint(uint32_t connId, std::string moduleName, std::string connName, std::string tag) {
  DataCenterProto::Endpoint ep;
  ep.set_conn_id(connId);
  ep.set_module_name(std::move(moduleName));
  ep.set_conn_name(std::move(connName));
  ep.set_tag(std::move(tag));
  return ep;
}

DataCenterProto::Route MakeRoute(uint32_t srcConnId, std::string srcTag, uint32_t dstConnId, std::string dstTag) {
  DataCenterProto::Route route;
  *route.mutable_src() = MakeEndpoint(srcConnId, std::move(srcTag));
  *route.mutable_dst() = MakeEndpoint(dstConnId, std::move(dstTag));
  return route;
}

DataCenterProto::Route MakeStableRoute(uint32_t srcConnId, std::string srcModuleName, std::string srcConnName, std::string srcTag,
                                       uint32_t dstConnId, std::string dstModuleName, std::string dstConnName, std::string dstTag) {
  DataCenterProto::Route route;
  *route.mutable_src() = MakeStableEndpoint(srcConnId, std::move(srcModuleName), std::move(srcConnName), std::move(srcTag));
  *route.mutable_dst() = MakeStableEndpoint(dstConnId, std::move(dstModuleName), std::move(dstConnName), std::move(dstTag));
  return route;
}

DataCenterProto::ConnectionKey MakeConnKey(std::string moduleName, std::string connName) {
  DataCenterProto::ConnectionKey key;
  key.set_module_name(std::move(moduleName));
  key.set_conn_name(std::move(connName));
  return key;
}

DataCenterProto::ConnectionInfo MakeConnInfo(uint32_t connId, std::string moduleName, std::string connName) {
  DataCenterProto::ConnectionInfo info;
  info.set_conn_id(connId);
  info.set_module_name(std::move(moduleName));
  info.set_conn_name(std::move(connName));
  return info;
}

void InstallRouteConnections(DataCenterCore &core, std::initializer_list<uint32_t> connIds) {
  DataCenterProto::ConnectionsConfig cfg;
  uint32_t maxConnId = 0;
  for (auto connId : connIds) {
    maxConnId = std::max(maxConnId, connId);
    *cfg.add_conns() = MakeConnInfo(connId, "TestModule", "conn-" + std::to_string(connId));
  }
  cfg.set_next_conn_id(maxConnId + 1);
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());
}

class AgcPowerRoutingTest : public ::testing::TestWithParam<bool> {
protected:
  void SetUp() override {
    DataCenterProto::ConnectionsConfig cfg;
    *cfg.add_conns() = MakeConnInfo(1, "AGC", "控制组");
    *cfg.add_conns() = MakeConnInfo(2, "ModbusRTU", "逆变器甲");
    *cfg.add_conns() = MakeConnInfo(3, "ModbusRTU", "逆变器乙");
    *cfg.add_conns() = MakeConnInfo(4, "IEC104", "主站");
    *cfg.add_conns() = MakeConnInfo(5, "AVC", "无功组");
    ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());
    DataCenterProto::UpsertRoutesRequest routes;
    *routes.add_routes() = MakeRoute(1, "成员设点", 2, "设备写点");
    *routes.add_routes() = MakeRoute(2, "设备实测", 1, "成员量测");
    *routes.add_routes() = MakeRoute(2, "设备实测", 4, "遥测");
    ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  }

  static DataCenterProto::PublishRequest Command() {
    DataCenterProto::PublishRequest request;
    request.set_conn_id(1);
    request.set_tag("成员设点");
    request.mutable_value()->set_decimal_value("42.5");
    request.set_quality(DataCenterProto::QUALITY_GOOD);
    auto *dispatch = request.mutable_agc_dispatch();
    dispatch->set_token("批次甲");
    dispatch->set_measurement_tag("成员量测");
    dispatch->set_absolute(true);
    auto *target = dispatch->mutable_read_target();
    target->set_scale_decimal("1");
    target->set_offset_decimal("0");
    return request;
  }

  static DataCenterProto::PublishRequest Feedback(uint64_t revision) {
    DataCenterProto::PublishRequest request;
    request.set_conn_id(2);
    request.set_tag("设备实测");
    request.mutable_value()->set_decimal_value("42.5");
    request.set_quality_flags(0);
    request.set_ts_ms(12345);
    auto *feedback = request.mutable_agc_feedback();
    feedback->set_token("批次甲");
    feedback->set_group_conn_id(1);
    feedback->set_measurement_tag("成员量测");
    feedback->set_route_revision(revision);
    return request;
  }

  void Publish(const DataCenterProto::PublishRequest &point) {
    if (GetParam()) {
      DataCenterProto::BatchPublishRequest batch;
      *batch.add_points() = point;
      ASSERT_TRUE(core.BatchPublish(batch, &updates).ok());
    } else {
      ASSERT_TRUE(core.Publish(point, &updates).ok());
    }
  }

  DataCenterProto::GetLatestResponse Latest(uint32_t connId) const {
    DataCenterProto::GetLatestRequest request;
    request.set_conn_id(connId);
    DataCenterProto::GetLatestResponse response;
    EXPECT_TRUE(core.GetLatest(request, &response).ok());
    return response;
  }

  DataCenterCore core;
  std::vector<DataCenterProto::PointUpdate> updates;
};

// 验证：首次下发前就能配对，无关路由不破坏原版本，双来源、跨设备和多出口不能分档。
TEST_P(AgcPowerRoutingTest, ResolvesWritePointsBeforeDispatchAndInvalidatesAmbiguousRoutes) {
  using namespace mskdsp::agc;
  const WritePointSpec spec{*mskdsp::numeric::Decimal20::Parse("0.66"), {}, 0, 65535};
  WriteTableSource tables;
  tables.Replace({{2, "逆变器甲", {{"设备写点", spec}}, {"设备实测"}},
                  {3, "逆变器乙", {{"设备写点", spec}}, {"设备实测"}}});
  const auto resolve = [] { return ResolveWritePoints(1, {{"成员设点", "成员量测"}}); };
  const auto first = resolve();
  ASSERT_TRUE(first);
  ASSERT_EQ(first->points.size(), 1u);
  EXPECT_EQ(first->points.front().stepKw, spec.stepKw);
  DataCenterProto::UpsertRoutesRequest routes;
  *routes.add_routes() = MakeRoute(3, "设备实测", 4, "另一路遥测");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  EXPECT_TRUE(WritePointsCurrent(first->revision));
  *routes.add_routes() = MakeRoute(3, "设备实测", 1, "成员量测");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  EXPECT_FALSE(WritePointsCurrent(first->revision));
  EXPECT_FALSE(resolve());
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "成员设点", 2, "设备写点");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  EXPECT_FALSE(resolve());
  *routes.add_routes() = MakeRoute(1, "成员设点", 3, "设备写点");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  EXPECT_FALSE(resolve());
  routes.clear_routes();
  *routes.add_routes() = MakeRoute(1, "成员设点", 2, "设备写点");
  *routes.add_routes() = MakeRoute(2, "设备实测", 1, "成员量测");
  *routes.add_routes() = MakeRoute(4, "旁路命令", 2, "设备写点");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  EXPECT_FALSE(resolve());
}

// 验证：整组解析拒绝同设备重复分配与缺点，模块重叠时停用，释放后不能复用旧版本。
TEST(AgcWriteRegistryTest, IsolatesOwnersAndOnlyInvalidatesAffectedGroups) {
  using namespace mskdsp::agc;
  const WritePointSpec spec{*mskdsp::numeric::Decimal20::Parse("0.66"), {}, 0, 65535};
  const WriteTable table{2, "甲", {{"写", spec}, {"写二", spec}}, {"读", "读二"}};
  const auto resolve = [] { return ResolveWritePoints(1, {{"设点", "量测"}}); };
  WriteRouteSource routes;
  routes.Replace({{1, "设点", 2, "甲", "写"}, {1, "设点二", 2, "甲", "写二"}},
                 {{1, "量测", 2, "甲", "读"}, {1, "量测二", 2, "甲", "读二"}});
  EXPECT_FALSE(WritePointsCurrent(0));
  EXPECT_FALSE(resolve());
  {
    WriteTableSource tables;
    tables.Replace({table});
    const auto first = resolve();
    ASSERT_TRUE(first);
    EXPECT_FALSE(ResolveWritePoints(1, {{"设点", "量测"}, {"设点二", "量测二"}}));
    EXPECT_FALSE(ResolveWritePoints(1, {{"设点", "量测"}, {"缺失", "量测二"}}));
    tables.Upsert(table);
    tables.Upsert({3, "乙", {{"写", spec}}, {"读"}});
    EXPECT_TRUE(WritePointsCurrent(first->revision));
    {
      WriteTableSource duplicate;
      duplicate.Replace({table});
      EXPECT_FALSE(resolve());
      EXPECT_FALSE(WritePointsCurrent(first->revision));
      duplicate.Erase(2);
      EXPECT_TRUE(resolve());
    }
    const auto restored = resolve();
    ASSERT_TRUE(restored);
    EXPECT_NE(first->revision, restored->revision);
    tables.Erase(2);
    EXPECT_FALSE(WritePointsCurrent(restored->revision));
    EXPECT_FALSE(resolve());
    tables.Upsert(table);
    ASSERT_TRUE(resolve());
    {
      WriteRouteSource duplicate;
      duplicate.Replace({{1, "设点", 2, "甲", "写"}}, {{1, "量测", 2, "甲", "读"}});
      EXPECT_FALSE(resolve());
      duplicate.Replace({}, {});
      EXPECT_TRUE(resolve());
    }
    EXPECT_TRUE(resolve());
  }
  EXPECT_FALSE(resolve());
}

// 验证：同串口同从站的两个逻辑连接不能重复分配；不同串口允许复用从站地址。
TEST(AgcWriteRegistryTest, RejectsRepeatedPhysicalDeviceAcrossDifferentConnections) {
  using namespace mskdsp::agc;
  const WritePointSpec spec{*mskdsp::numeric::Decimal20::Parse("0.66"), {}, 0, 65535};
  WriteRouteSource routes;
  routes.Replace({{1, "设点甲", 2, "甲", "写"}, {1, "设点乙", 3, "乙", "写"}},
                 {{1, "量测甲", 2, "甲", "读"}, {1, "量测乙", 3, "乙", "读"}});
  const auto resolve = [] { return ResolveWritePoints(1, {{"设点甲", "量测甲"}, {"设点乙", "量测乙"}}); };
  WriteTableSource tables;
  WriteTable a{2, "甲", {{"写", spec}}, {"读"}};
  WriteTable b{3, "乙", {{"写", spec}}, {"读"}};
  a.physicalDevice = b.physicalDevice = "1/7/RS485-1";
  tables.Replace({a, b});
  EXPECT_FALSE(resolve());
  b.physicalDevice = "1/7/RS485-2";
  tables.Upsert(b);
  ASSERT_TRUE(resolve());
}

// 验证：单点和批量下发只采信当前路由，重订阅能恢复命令，反馈标识和写点参数只实时返回配对成员。
TEST_P(AgcPowerRoutingTest, ResolvesMeasurementAndOnlyForwardsLiveFeedbackToItsMember) {
  auto previous = Feedback(0);
  previous.clear_agc_feedback();
  previous.set_ts_ms(12000);
  Publish(previous);
  ASSERT_EQ(updates.size(), 2u);
  for (const auto &update : updates) EXPECT_FALSE(update.has_agc_feedback());

  auto command = Command();
  command.mutable_agc_dispatch()->set_measurement_conn_id(3);
  command.mutable_agc_dispatch()->set_measurement_point("错误实测");
  command.mutable_agc_dispatch()->set_route_revision(999);
  Publish(command);
  ASSERT_EQ(updates.size(), 1u);
  ASSERT_TRUE(updates.front().has_agc_dispatch());
  const auto dispatch = updates.front().agc_dispatch();
  EXPECT_EQ(dispatch.token(), "批次甲");
  EXPECT_TRUE(dispatch.absolute());
  ASSERT_TRUE(dispatch.has_read_target());
  EXPECT_EQ(dispatch.read_target().scale_decimal(), "1");
  EXPECT_EQ(dispatch.read_target().offset_decimal(), "0");
  EXPECT_TRUE(dispatch.read_target().absolute_target_kw_decimal().empty());
  EXPECT_EQ(dispatch.measurement_conn_id(), 2u);
  EXPECT_EQ(dispatch.measurement_point(), "设备实测");
  ASSERT_GT(dispatch.route_revision(), 0u);
  EXPECT_NE(dispatch.route_revision(), 999u);
  const auto snapshot = Latest(2);
  ASSERT_EQ(snapshot.updates_size(), 1);
  EXPECT_EQ(snapshot.updates(0).agc_dispatch().SerializeAsString(), dispatch.SerializeAsString());

  auto feedback = Feedback(dispatch.route_revision());
  auto *grid = feedback.mutable_agc_feedback()->mutable_write_grid();
  grid->set_step_decimal("0.10");
  grid->set_setpoint_decimal("42.50");
  grid->set_increase_steps(65110);
  grid->set_decrease_steps(425);
  Publish(feedback);
  ASSERT_EQ(updates.size(), 2u);
  for (auto connId : {1u, 4u}) {
    const auto it = std::find_if(updates.begin(), updates.end(), [connId](const auto &item) {
      return item.dst_conn_id() == connId;
    });
    ASSERT_NE(it, updates.end());
    const auto &update = *it;
    EXPECT_EQ(update.has_agc_feedback(), update.dst_conn_id() == 1);
    ASSERT_TRUE(core.PrepareAgcDelivery(*it));
    if (connId == 1) {
      ASSERT_TRUE(update.agc_feedback().has_write_grid());
      const auto &forwarded = update.agc_feedback().write_grid();
      EXPECT_EQ(forwarded.step_decimal(), "0.10");
      EXPECT_EQ(forwarded.setpoint_decimal(), "42.50");
      EXPECT_EQ(forwarded.increase_steps(), 65110u);
      EXPECT_EQ(forwarded.decrease_steps(), 425u);
    }
    EXPECT_FALSE(update.has_agc_dispatch());
    EXPECT_EQ(update.value().decimal_value(), "42.5");
    EXPECT_EQ(update.ts_ms(), 12345);
    EXPECT_EQ(update.quality(), DataCenterProto::QUALITY_GOOD);
    EXPECT_TRUE(update.has_quality_flags());
    EXPECT_EQ(update.quality_flags(), 0u);

    const auto measurement = Latest(connId);
    ASSERT_EQ(measurement.updates_size(), 1);
    EXPECT_EQ(measurement.updates(0).value().decimal_value(), "42.5");
    EXPECT_FALSE(measurement.updates(0).has_agc_dispatch());
    EXPECT_FALSE(measurement.updates(0).has_agc_feedback());
  }
}

// 验证：错误来源、跨连接、多源量测和多目标命令仍按原路由投递，不携带 AGC 调度信息。
TEST_P(AgcPowerRoutingTest, AmbiguousAndUnrelatedRoutesKeepOrdinaryValues) {
  for (const auto &extra : {MakeRoute(3, "设备实测", 1, "成员量测"),
                           MakeRoute(2, "另一量测", 1, "成员量测"),
                           MakeRoute(1, "成员设点", 3, "设备写点")}) {
    DataCenterProto::UpsertRoutesRequest add;
    *add.add_routes() = extra;
    ASSERT_TRUE(core.UpsertRoutes(add).ok());
    Publish(Command());
    ASSERT_EQ(updates.size(), extra.src().conn_id() == 1 ? 2u : 1u);
    for (const auto &update : updates) {
      EXPECT_FALSE(update.has_agc_dispatch());
      EXPECT_EQ(update.value().decimal_value(), "42.5");
    }
    DataCenterProto::DeleteRoutesRequest remove;
    *remove.add_routes() = extra;
    ASSERT_TRUE(core.DeleteRoutes(remove).ok());
  }
  for (const auto &route : {MakeRoute(5, "成员设点", 2, "设备写点"),
                           MakeRoute(1, "成员设点", 3, "设备写点"),
                           MakeRoute(1, "成员设点", 4, "设备写点")}) {
    DataCenterProto::UpsertRoutesRequest replace;
    replace.set_replace(true);
    *replace.add_routes() = route;
    *replace.add_routes() = MakeRoute(route.dst().conn_id() == 4 ? 4 : 2, "设备实测", route.src().conn_id(), "成员量测");
    ASSERT_TRUE(core.UpsertRoutes(replace).ok());
    auto command = Command();
    command.set_conn_id(route.src().conn_id());
    Publish(command);
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_FALSE(updates.front().has_agc_dispatch());
  }
}

// 独立回显上送到 104，原命令仍一对一写入且写后反馈仍返回相同成员。
TEST_P(AgcPowerRoutingTest, MemberEchoToIec104PreservesDispatchAndLinkedFeedback) {
  Publish(Command());
  ASSERT_EQ(updates.size(), 1u);
  ASSERT_TRUE(updates.front().has_agc_dispatch());
  const auto revision = updates.front().agc_dispatch().route_revision();
  DataCenterProto::UpsertRoutesRequest add;
  *add.add_routes() = MakeRoute(1, "AGC单机命令回显/成员设点", 4, "调度命令返回值");
  ASSERT_TRUE(core.UpsertRoutes(add).ok());

  Publish(Command());
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates.front().dst_conn_id(), 2u);
  ASSERT_TRUE(updates.front().has_agc_dispatch());
  EXPECT_EQ(updates.front().agc_dispatch().route_revision(), revision);
  auto echo = Command();
  echo.set_tag("AGC单机命令回显/成员设点");
  echo.clear_agc_dispatch();
  Publish(echo);
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates.front().dst_conn_id(), 4u);
  EXPECT_EQ(updates.front().dst_tag(), "调度命令返回值");
  EXPECT_EQ(updates.front().value().decimal_value(), "42.5");
  EXPECT_FALSE(updates.front().has_agc_dispatch());
  EXPECT_FALSE(updates.front().has_agc_feedback());

  Publish(Feedback(revision));
  ASSERT_EQ(updates.size(), 2u);
  for (const auto &update : updates) {
    EXPECT_EQ(update.has_agc_feedback(), update.dst_conn_id() == 1);
    if (update.has_agc_feedback()) EXPECT_EQ(update.agc_feedback().token(), "批次甲");
  }
}

// 验证：新控制组和设备复用旧编号、点名及路由方向时，历史命令和反馈不转移给新连接。
TEST_P(AgcPowerRoutingTest, ReusedConnectionIdsDoNotInheritAFormerPair) {
  auto connections = core.DumpConnectionsConfig();
  *connections.add_conns() = MakeConnInfo(6, "AGC", "控制组乙");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(connections).ok());
  auto config = core.DumpRoutesConfig();
  *config.add_routes() = MakeRoute(6, "成员设点", 3, "设备写点");
  *config.add_routes() = MakeRoute(3, "设备实测", 6, "成员量测");
  ASSERT_TRUE(core.ReplaceRoutesConfig(config).ok());
  Publish(Command());
  ASSERT_EQ(updates.size(), 1u);
  auto old = updates.front();
  ASSERT_TRUE(old.has_agc_dispatch());

  for (auto &conn : *connections.mutable_conns()) {
    if (conn.conn_id() == 1) conn.set_conn_name("控制组乙");
    if (conn.conn_id() == 6) conn.set_conn_name("控制组");
    if (conn.conn_id() == 2) conn.set_conn_name("逆变器乙");
    if (conn.conn_id() == 3) conn.set_conn_name("逆变器甲");
  }
  ASSERT_TRUE(core.ReplaceConnectionsConfig(connections).ok());
  EXPECT_EQ(Latest(2).updates_size(), 0);
  EXPECT_FALSE(core.PrepareAgcDelivery(old));
  Publish(Command());
  ASSERT_EQ(updates.size(), 1u);
  ASSERT_TRUE(updates.front().has_agc_dispatch());
  EXPECT_NE(updates.front().agc_dispatch().route_revision(), old.agc_dispatch().route_revision());
  Publish(Feedback(old.agc_dispatch().route_revision()));
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_FALSE(updates.front().has_agc_feedback());
}

// 验证：失效命令不降级为可重放的普通命令，删除后重绑同名路由也不能复用旧反馈。
TEST_P(AgcPowerRoutingTest, RebindingInvalidatesOnlyAffectedCommandsAndFeedback) {
  Publish(Command());
  ASSERT_EQ(updates.size(), 1u);
  const auto oldRevision = updates.front().agc_dispatch().route_revision();
  ASSERT_GT(oldRevision, 0u);
  DataCenterProto::UpsertRoutesRequest unrelated;
  *unrelated.add_routes() = MakeRoute(3, "无关量测", 4, "其他遥测");
  ASSERT_TRUE(core.UpsertRoutes(unrelated).ok());
  const auto valid = Latest(2);
  ASSERT_EQ(valid.updates_size(), 1);
  EXPECT_EQ(valid.updates(0).agc_dispatch().route_revision(), oldRevision);
  Publish(Feedback(oldRevision));
  EXPECT_EQ(std::count_if(updates.begin(), updates.end(), [](const auto &u) { return u.has_agc_feedback(); }), 1);

  DataCenterProto::DeleteRoutesRequest remove;
  *remove.add_routes() = MakeRoute(2, "设备实测", 1, "成员量测");
  ASSERT_TRUE(core.DeleteRoutes(remove).ok());
  EXPECT_EQ(Latest(2).updates_size(), 0);
  DataCenterProto::UpsertRoutesRequest restore;
  *restore.add_routes() = remove.routes(0);
  ASSERT_TRUE(core.UpsertRoutes(restore).ok());
  Publish(Command());
  ASSERT_EQ(updates.size(), 1u);
  ASSERT_TRUE(updates.front().has_agc_dispatch());
  EXPECT_NE(updates.front().agc_dispatch().route_revision(), oldRevision);
  Publish(Feedback(oldRevision));
  ASSERT_EQ(updates.size(), 2u);
  for (const auto &update : updates) EXPECT_FALSE(update.has_agc_feedback());

  DataCenterProto::UpsertConnTagsRequest tags;
  tags.set_conn_id(2);
  tags.set_replace(true);
  tags.add_tags("设备实测");
  ASSERT_TRUE(core.UpsertConnTags(tags).ok());
  EXPECT_EQ(Latest(2).updates_size(), 0);
}

// 验证：投递前只丢弃已失效的命令，不合并同一路由排队的增量；旧反馈只保留实测值。
TEST_P(AgcPowerRoutingTest, QueuedUpdatesRespectBothRouteVersionsAndRetainIncrementalCommands) {
  auto command = Command();
  command.mutable_agc_dispatch()->set_absolute(false);
  auto *target = command.mutable_agc_dispatch()->mutable_read_target();
  target->set_scale_decimal("0.10");
  target->set_offset_decimal("-1.25");
  target->set_absolute_target_kw_decimal("57.50");
  Publish(command);
  ASSERT_EQ(updates.size(), 1u);
  auto first = updates.front();
  ASSERT_TRUE(first.has_agc_dispatch());
  const auto originalRevision = first.agc_dispatch().route_revision();
  Publish(Feedback(originalRevision));
  const auto sample = std::find_if(updates.begin(), updates.end(), [](const auto &u) { return u.has_agc_feedback(); });
  ASSERT_NE(sample, updates.end());
  auto queued = *sample;
  ASSERT_TRUE(core.PrepareAgcDelivery(queued));
  EXPECT_TRUE(queued.has_agc_feedback());

  DataCenterProto::UpsertRoutesRequest unrelated;
  *unrelated.add_routes() = MakeRoute(3, "无关量测", 4, "其他遥测");
  ASSERT_TRUE(core.UpsertRoutes(unrelated).ok());
  command.mutable_agc_dispatch()->set_token("批次乙");
  command.mutable_agc_dispatch()->mutable_read_target()->set_absolute_target_kw_decimal("100.00");
  Publish(command);
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates.front().agc_dispatch().route_revision(), originalRevision);
  EXPECT_TRUE(core.PrepareAgcDelivery(first));
  EXPECT_TRUE(core.PrepareAgcDelivery(updates.front()));
  EXPECT_EQ(first.agc_dispatch().read_target().scale_decimal(), "0.10");
  EXPECT_EQ(first.agc_dispatch().read_target().offset_decimal(), "-1.25");
  EXPECT_EQ(first.agc_dispatch().read_target().absolute_target_kw_decimal(), "57.50");
  EXPECT_EQ(updates.front().agc_dispatch().read_target().absolute_target_kw_decimal(), "100.00");
  EXPECT_EQ(updates.front().value().decimal_value(), "42.5");
  EXPECT_TRUE(core.PrepareAgcDelivery(queued));
  EXPECT_FALSE(queued.has_agc_feedback());
  EXPECT_EQ(queued.value().decimal_value(), "42.5");

  for (const auto &route : {MakeRoute(1, "成员设点", 2, "设备写点"),
                           MakeRoute(2, "设备实测", 1, "成员量测")}) {
    auto pending = updates.front();
    DataCenterProto::DeleteRoutesRequest remove;
    *remove.add_routes() = route;
    ASSERT_TRUE(core.DeleteRoutes(remove).ok());
    EXPECT_EQ(Latest(2).updates_size(), 0);
    DataCenterProto::UpsertRoutesRequest restore;
    *restore.add_routes() = route;
    ASSERT_TRUE(core.UpsertRoutes(restore).ok());
    Publish(command);
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_TRUE(core.PrepareAgcDelivery(updates.front()));
    EXPECT_FALSE(core.PrepareAgcDelivery(pending));
    EXPECT_NE(updates.front().agc_dispatch().route_revision(), pending.agc_dispatch().route_revision());
  }
}

// 验证：新命令覆盖、无采样时标、坏品质和不匹配标识均不能产生有效反馈，普通点值仍可见。
TEST_P(AgcPowerRoutingTest, RejectsUnmatchedOrInvalidFeedbackWithoutDroppingTelemetry) {
  auto command = Command();
  command.mutable_agc_dispatch()->set_absolute(false);
  command.mutable_agc_dispatch()->clear_read_target();
  Publish(command);
  ASSERT_EQ(updates.size(), 1u);
  ASSERT_TRUE(updates.front().has_agc_dispatch());
  EXPECT_FALSE(updates.front().agc_dispatch().absolute());
  EXPECT_FALSE(updates.front().agc_dispatch().has_read_target());
  const auto original = Feedback(updates.front().agc_dispatch().route_revision());
  const auto expectOrdinary = [&](const DataCenterProto::PublishRequest &sample) {
    Publish(sample);
    ASSERT_EQ(updates.size(), 2u);
    for (const auto &update : updates) {
      EXPECT_FALSE(update.has_agc_feedback());
      EXPECT_EQ(update.value().decimal_value(), sample.value().decimal_value());
    }
  };
  auto invalid = original;
  invalid.set_quality_flags(DataCenterProto::QUALITY_FLAG_NOT_TOPICAL);
  expectOrdinary(invalid);
  invalid = original;
  invalid.clear_ts_ms();
  expectOrdinary(invalid);
  invalid = original;
  invalid.mutable_agc_feedback()->set_measurement_tag("其他成员");
  expectOrdinary(invalid);
  invalid = original;
  invalid.mutable_agc_feedback()->set_group_conn_id(4);
  expectOrdinary(invalid);
  command.mutable_agc_dispatch()->set_token("批次乙");
  Publish(command);
  expectOrdinary(original);
  command.clear_agc_dispatch();
  Publish(command);
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_FALSE(updates.front().has_agc_dispatch());
  auto second = original;
  second.mutable_agc_feedback()->set_token("批次乙");
  expectOrdinary(second);
}

INSTANTIATE_TEST_SUITE_P(SingleAndBatch, AgcPowerRoutingTest, ::testing::Bool());
}  // 命名空间结束

// 验证：四种消息序列化区分品质位缺席和显式零，并完整保留组合位及未知高位。
TEST(DataCenterQualityProtocolTest, OptionalFlagsSurviveSerialization) {
  const auto verify = [](auto message) {
    using Message = decltype(message);
    Message restored;
    ASSERT_TRUE(restored.ParseFromString(message.SerializeAsString()));
    EXPECT_FALSE(restored.has_quality_flags());
    for (const uint32_t flags : {0u, 0xF1u, 0x80000000u, 0x80000080u}) {
      message.set_quality_flags(flags);
      ASSERT_TRUE(restored.ParseFromString(message.SerializeAsString()));
      EXPECT_TRUE(restored.has_quality_flags());
      EXPECT_EQ(restored.quality_flags(), flags);
    }
  };
  verify(DataCenterProto::PublishRequest{});
  verify(DataCenterProto::PointUpdate{});
  verify(DataCenterProto::SourcePointUpdate{});
  verify(DataCenterProto::ExecuteCommandRequest{});
  EXPECT_EQ(DataCenterProto::QUALITY_FLAG_NONE, 0);
  EXPECT_EQ(DataCenterProto::QUALITY_FLAG_OVERFLOW, 1);
  EXPECT_EQ(DataCenterProto::QUALITY_FLAG_BLOCKED, 16);
  EXPECT_EQ(DataCenterProto::QUALITY_FLAG_SUBSTITUTED, 32);
  EXPECT_EQ(DataCenterProto::QUALITY_FLAG_NOT_TOPICAL, 64);
  EXPECT_EQ(DataCenterProto::QUALITY_FLAG_INVALID, 128);
}

// 验证：单点发布推导摘要，源目的缓存保真；零和缺席完整替换前次品质且兼容旧摘要。
TEST(DataCenterCoreTest, QualityFlagsNormalizeAndReplaceSourceAndDestinationLatest) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});
  DataCenterProto::UpsertRoutesRequest routes;
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  struct QualityCase {
    std::optional<uint32_t> flags;
    DataCenterProto::Quality supplied;
    DataCenterProto::Quality expected;
  };
  const std::vector<QualityCase> cases{
      {0x80u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_BAD},
      {0x01u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_UNCERTAIN},
      {0x10u, DataCenterProto::QUALITY_UNCERTAIN, DataCenterProto::QUALITY_UNCERTAIN},
      {0x20u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_UNCERTAIN},
      {0x40u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_UNCERTAIN},
      {0x71u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_UNCERTAIN},
      {0xF1u, DataCenterProto::QUALITY_BAD, DataCenterProto::QUALITY_BAD},
      {0x80000000u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_UNCERTAIN},
      {0x80000080u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_BAD},
      {0u, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_GOOD},
      {0u, DataCenterProto::QUALITY_GOOD, DataCenterProto::QUALITY_GOOD},
      {std::nullopt, DataCenterProto::QUALITY_UNSPECIFIED, DataCenterProto::QUALITY_UNSPECIFIED},
      {std::nullopt, DataCenterProto::QUALITY_GOOD, DataCenterProto::QUALITY_GOOD},
      {std::nullopt, DataCenterProto::QUALITY_BAD, DataCenterProto::QUALITY_BAD},
      {std::nullopt, DataCenterProto::QUALITY_UNCERTAIN, DataCenterProto::QUALITY_UNCERTAIN},
  };
  int64_t value = 0;
  for (const auto &entry : cases) {
    SCOPED_TRACE(++value);
    DataCenterProto::PublishRequest request;
    request.set_conn_id(1);
    request.set_tag("A");
    request.mutable_value()->set_int_value(value);
    request.set_quality(entry.supplied);
    if (entry.flags) request.set_quality_flags(*entry.flags);
    std::vector<DataCenterProto::PointUpdate> updates;
    ASSERT_TRUE(core.Publish(request, &updates).ok());
    ASSERT_EQ(updates.size(), 1u);
    DataCenterProto::GetLatestRequest destination;
    destination.set_conn_id(2);
    DataCenterProto::GetLatestResponse latest;
    ASSERT_TRUE(core.GetLatest(destination, &latest).ok());
    ASSERT_EQ(latest.updates_size(), 1);
    DataCenterProto::GetSourceLatestRequest source;
    source.set_conn_id(1);
    DataCenterProto::GetSourceLatestResponse sourceLatest;
    ASSERT_TRUE(core.GetSourceLatest(source, &sourceLatest).ok());
    ASSERT_EQ(sourceLatest.updates_size(), 1);
    const auto verify = [&](const auto &update) {
      EXPECT_EQ(update.quality(), entry.expected);
      EXPECT_EQ(update.has_quality_flags(), entry.flags.has_value());
      if (entry.flags) EXPECT_EQ(update.quality_flags(), *entry.flags);
      EXPECT_EQ(update.value().int_value(), value);
    };
    verify(updates.front());
    verify(latest.updates(0));
    verify(sourceLatest.updates(0));
  }
}

// 验证：单点和批量品质冲突均不写缓存、不产生更新，也不推进源端序号。
TEST(DataCenterCoreTest, QualityConflictsAreAtomicForSingleAndBatchPublish) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});
  DataCenterProto::UpsertRoutesRequest routes;
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  *routes.add_routes() = MakeRoute(1, "C", 2, "D");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  DataCenterProto::PublishRequest initial;
  initial.set_conn_id(1);
  initial.set_tag("A");
  initial.mutable_value()->set_int_value(10);
  initial.set_quality_flags(0x80);
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(initial, &updates).ok());
  DataCenterProto::GetSourceLatestRequest source;
  source.set_conn_id(1);
  DataCenterProto::GetSourceLatestResponse before;
  ASSERT_TRUE(core.GetSourceLatest(source, &before).ok());
  ASSERT_EQ(before.updates_size(), 1);
  const auto initialSequence = before.updates(0).sequence();
  DataCenterProto::GetLatestRequest destination;
  destination.set_conn_id(2);
  DataCenterProto::GetLatestResponse destinationBefore;
  ASSERT_TRUE(core.GetLatest(destination, &destinationBefore).ok());
  for (const auto quality : {DataCenterProto::QUALITY_GOOD, DataCenterProto::QUALITY_BAD,
                             DataCenterProto::QUALITY_UNCERTAIN}) {
    DataCenterProto::PublishRequest conflict = initial;
    conflict.set_quality(quality);
    conflict.set_quality_flags(quality == DataCenterProto::QUALITY_GOOD ? 0x80 : 0);
    updates.clear();
    EXPECT_EQ(core.Publish(conflict, &updates).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(updates.empty());
    DataCenterProto::BatchPublishRequest batch;
    auto *valid = batch.add_points();
    *valid = initial;
    valid->mutable_value()->set_int_value(20);
    valid->set_quality_flags(0x10);
    *batch.add_points() = conflict;
    batch.mutable_points(1)->set_tag("C");
    EXPECT_EQ(core.BatchPublish(batch, &updates).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    EXPECT_TRUE(updates.empty());
    DataCenterProto::GetSourceLatestResponse after;
    ASSERT_TRUE(core.GetSourceLatest(source, &after).ok());
    EXPECT_EQ(after.SerializeAsString(), before.SerializeAsString());
    DataCenterProto::GetLatestResponse destinationAfter;
    ASSERT_TRUE(core.GetLatest(destination, &destinationAfter).ok());
    EXPECT_EQ(destinationAfter.SerializeAsString(), destinationBefore.SerializeAsString());
  }
  initial.set_quality_flags(0);
  ASSERT_TRUE(core.Publish(initial, &updates).ok());
  DataCenterProto::GetSourceLatestResponse after;
  ASSERT_TRUE(core.GetSourceLatest(source, &after).ok());
  ASSERT_EQ(after.updates_size(), 1);
  EXPECT_EQ(after.updates(0).sequence(), initialSequence + 1);
}

// 验证：GetOrCreateConnection 对相同 (module_name, conn_name) 返回稳定的 conn_id。
TEST(DataCenterCoreTest, GetOrCreateConnectionReturnsStableConnIdByKey) {
  DataCenterCore core;

  DataCenterProto::GetOrCreateConnectionRequest req;
  *req.mutable_key() = MakeConnKey("IEC104", "104-1");

  DataCenterProto::ConnectionInfo conn1;
  ASSERT_TRUE(core.GetOrCreateConnection(req, &conn1).ok());
  EXPECT_GT(conn1.conn_id(), 0u);
  EXPECT_EQ(conn1.module_name(), "IEC104");
  EXPECT_EQ(conn1.conn_name(), "104-1");

  DataCenterProto::ConnectionInfo conn2;
  ASSERT_TRUE(core.GetOrCreateConnection(req, &conn2).ok());
  EXPECT_EQ(conn2.conn_id(), conn1.conn_id());
}

// 验证：同步命令路由前可把仅带 conn_id 的源端点补全为稳定连接主键。
TEST(DataCenterCoreTest, ResolveSourceEndpointFillsStableConnectionKey) {
  DataCenterCore core;
  DataCenterProto::GetOrCreateConnectionRequest create;
  *create.mutable_key() = MakeConnKey("IEC104", "line-1");
  DataCenterProto::ConnectionInfo info;
  ASSERT_TRUE(core.GetOrCreateConnection(create, &info).ok());

  DataCenterProto::Endpoint input = MakeEndpoint(info.conn_id(), "P_SETPOINT");
  DataCenterProto::Endpoint output;
  ASSERT_TRUE(core.ResolveSourceEndpoint(input, &output).ok());
  EXPECT_EQ(output.conn_id(), info.conn_id());
  EXPECT_EQ(output.module_name(), "IEC104");
  EXPECT_EQ(output.conn_name(), "line-1");
  EXPECT_EQ(output.tag(), "P_SETPOINT");
}

// 验证：RenameConnection 保持 conn_id 不变，且旧 key 不再可查询。
TEST(DataCenterCoreTest, RenameConnectionKeepsConnId) {
  DataCenterCore core;

  DataCenterProto::GetOrCreateConnectionRequest createReq;
  *createReq.mutable_key() = MakeConnKey("ModbusRTU", "mb-1");

  DataCenterProto::ConnectionInfo created;
  ASSERT_TRUE(core.GetOrCreateConnection(createReq, &created).ok());

  DataCenterProto::RenameConnectionRequest renameReq;
  *renameReq.mutable_old_key() = MakeConnKey("ModbusRTU", "mb-1");
  *renameReq.mutable_new_key() = MakeConnKey("ModbusRTU", "mb-rename");

  DataCenterProto::ConnectionInfo renamed;
  ASSERT_TRUE(core.RenameConnection(renameReq, &renamed).ok());
  EXPECT_EQ(renamed.conn_id(), created.conn_id());
  EXPECT_EQ(renamed.module_name(), "ModbusRTU");
  EXPECT_EQ(renamed.conn_name(), "mb-rename");

  DataCenterProto::ConnectionInfo gotOld;
  auto oldStatus = core.GetConnectionByKey(renameReq.old_key(), &gotOld);
  EXPECT_FALSE(oldStatus.ok());
  EXPECT_EQ(oldStatus.error_code(), grpc::StatusCode::NOT_FOUND);

  DataCenterProto::GetOrCreateConnectionRequest getReq;
  *getReq.mutable_key() = renameReq.new_key();
  DataCenterProto::ConnectionInfo gotNew;
  ASSERT_TRUE(core.GetOrCreateConnection(getReq, &gotNew).ok());
  EXPECT_EQ(gotNew.conn_id(), created.conn_id());
}

// 验证：DeleteConnection 会清理该连接关联的连接标签注册表/路由/源端与目的端最新值缓存。
TEST(DataCenterCoreTest, DeleteConnectionCleansConnTagsRoutesAndLatest) {
  DataCenterCore core;

  DataCenterProto::GetOrCreateConnectionRequest createSrc;
  *createSrc.mutable_key() = MakeConnKey("ModbusRTU", "mb-src");
  DataCenterProto::ConnectionInfo src;
  ASSERT_TRUE(core.GetOrCreateConnection(createSrc, &src).ok());

  DataCenterProto::GetOrCreateConnectionRequest createDst;
  *createDst.mutable_key() = MakeConnKey("IEC104", "104-dst");
  DataCenterProto::ConnectionInfo dst;
  ASSERT_TRUE(core.GetOrCreateConnection(createDst, &dst).ok());

  DataCenterProto::UpsertConnTagsRequest srcPt;
  srcPt.set_conn_id(src.conn_id());
  srcPt.set_replace(true);
  srcPt.add_tags("A");
  ASSERT_TRUE(core.UpsertConnTags(srcPt).ok());

  DataCenterProto::UpsertConnTagsRequest dstPt;
  dstPt.set_conn_id(dst.conn_id());
  dstPt.set_replace(true);
  dstPt.add_tags("B");
  ASSERT_TRUE(core.UpsertConnTags(dstPt).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(src.conn_id(), "A", dst.conn_id(), "B");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(src.conn_id());
  pub.set_tag("A");
  pub.mutable_value()->set_int_value(123);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  ASSERT_EQ(updates.size(), 1u);

  DataCenterProto::GetLatestRequest latestReq;
  latestReq.set_conn_id(dst.conn_id());
  DataCenterProto::GetLatestResponse latestResp;
  ASSERT_TRUE(core.GetLatest(latestReq, &latestResp).ok());
  ASSERT_EQ(latestResp.updates_size(), 1);

  DataCenterProto::GetSourceLatestRequest sourceLatestReq;
  sourceLatestReq.set_conn_id(src.conn_id());
  DataCenterProto::GetSourceLatestResponse sourceLatestResp;
  ASSERT_TRUE(core.GetSourceLatest(sourceLatestReq, &sourceLatestResp).ok());
  ASSERT_EQ(sourceLatestResp.updates_size(), 1);

  DataCenterProto::DeleteConnectionRequest delReq;
  *delReq.mutable_key() = createSrc.key();
  ASSERT_TRUE(core.DeleteConnection(delReq).ok());

  DataCenterProto::ConnTags table;
  auto ptStatus = core.GetConnTags(src.conn_id(), &table);
  EXPECT_FALSE(ptStatus.ok());
  EXPECT_EQ(ptStatus.error_code(), grpc::StatusCode::NOT_FOUND);

  DataCenterProto::ListRoutesRequest listReq;
  auto listResp = core.ListRoutes(listReq);
  EXPECT_EQ(listResp.routes_size(), 0);

  DataCenterProto::GetLatestResponse afterDel;
  ASSERT_TRUE(core.GetLatest(latestReq, &afterDel).ok());
  EXPECT_EQ(afterDel.updates_size(), 0);

  DataCenterProto::GetSourceLatestResponse afterSourceDel;
  auto sourceStatus = core.GetSourceLatest(sourceLatestReq, &afterSourceDel);
  EXPECT_FALSE(sourceStatus.ok());
  EXPECT_EQ(sourceStatus.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：当连接标签注册表存在时，UpsertRoutes 会校验 tag 必须在注册表内。
TEST(DataCenterCoreTest, UpsertRoutesValidatesAgainstConnTagsWhenPresent) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertConnTagsRequest pt;
  pt.set_conn_id(1);
  pt.set_replace(true);
  pt.add_tags("源点");
  ASSERT_TRUE(core.UpsertConnTags(pt).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "不存在的点", 2, "目的点");

  auto status = core.UpsertRoutes(routes);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：replace=true 的 UpsertRoutes 校验失败时不会清空已有路由。
TEST(DataCenterCoreTest, UpsertRoutesReplaceFailureKeepsExistingRoutes) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertConnTagsRequest srcTags;
  srcTags.set_conn_id(1);
  srcTags.set_replace(true);
  srcTags.add_tags("A");
  ASSERT_TRUE(core.UpsertConnTags(srcTags).ok());

  DataCenterProto::UpsertRoutesRequest initial;
  initial.set_replace(true);
  *initial.add_routes() = MakeRoute(1, "A", 2, "B");
  ASSERT_TRUE(core.UpsertRoutes(initial).ok());

  DataCenterProto::UpsertRoutesRequest replacement;
  replacement.set_replace(true);
  *replacement.add_routes() = MakeRoute(1, "不存在的点", 2, "C");

  auto status = core.UpsertRoutes(replacement);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  DataCenterProto::ListRoutesRequest listReq;
  auto listResp = core.ListRoutes(listReq);
  ASSERT_EQ(listResp.routes_size(), 1);
  EXPECT_EQ(listResp.routes(0).src().conn_id(), 1u);
  EXPECT_EQ(listResp.routes(0).src().tag(), "A");
  EXPECT_EQ(listResp.routes(0).dst().conn_id(), 2u);
  EXPECT_EQ(listResp.routes(0).dst().tag(), "B");

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("A");
  pub.mutable_value()->set_int_value(1);
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  EXPECT_EQ(updates.size(), 1u);
}

// 验证：增量 UpsertRoutes 校验失败时不会留下已经处理过的部分路由。
TEST(DataCenterCoreTest, UpsertRoutesIncrementalFailureDoesNotKeepPartialRoutes) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertConnTagsRequest srcTags;
  srcTags.set_conn_id(1);
  srcTags.set_replace(true);
  srcTags.add_tags("A");
  srcTags.add_tags("C");
  ASSERT_TRUE(core.UpsertConnTags(srcTags).ok());

  DataCenterProto::UpsertRoutesRequest initial;
  initial.set_replace(true);
  *initial.add_routes() = MakeRoute(1, "A", 2, "B");
  ASSERT_TRUE(core.UpsertRoutes(initial).ok());

  DataCenterProto::UpsertRoutesRequest incremental;
  incremental.set_replace(false);
  *incremental.add_routes() = MakeRoute(1, "C", 2, "D");
  *incremental.add_routes() = MakeRoute(1, "不存在的点", 2, "E");

  auto status = core.UpsertRoutes(incremental);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  DataCenterProto::ListRoutesRequest listReq;
  auto listResp = core.ListRoutes(listReq);
  ASSERT_EQ(listResp.routes_size(), 1);
  EXPECT_EQ(listResp.routes(0).src().tag(), "A");
  EXPECT_EQ(listResp.routes(0).dst().tag(), "B");

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("C");
  pub.mutable_value()->set_int_value(2);
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  EXPECT_TRUE(updates.empty());
}

// 验证：Publish 按路由进行 tag 重写（srcTag -> dstTag）的一对一转发。
TEST(DataCenterCoreTest, PublishRoutesWithTagRewriteOneToOne) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertConnTagsRequest srcPt;
  srcPt.set_conn_id(1);
  srcPt.set_replace(true);
  srcPt.add_tags("温度A");
  ASSERT_TRUE(core.UpsertConnTags(srcPt).ok());

  DataCenterProto::UpsertConnTagsRequest dstPt;
  dstPt.set_conn_id(2);
  dstPt.set_replace(true);
  dstPt.add_tags("温度B");
  ASSERT_TRUE(core.UpsertConnTags(dstPt).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "温度A", 2, "温度B");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("温度A");
  pub.mutable_value()->set_int_value(42);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates[0].src_conn_id(), 1u);
  EXPECT_EQ(updates[0].src_tag(), "温度A");
  EXPECT_EQ(updates[0].dst_conn_id(), 2u);
  EXPECT_EQ(updates[0].dst_tag(), "温度B");
  EXPECT_EQ(updates[0].value().int_value(), 42);
  EXPECT_GT(updates[0].ts_ms(), 0);
}

// 验证：Publish 支持一对多路由，生成多个目的端点的更新。
TEST(DataCenterCoreTest, PublishRoutesOneToMany) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2, 3});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "功率", 2, "P");
  *routes.add_routes() = MakeRoute(1, "功率", 3, "功率");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("功率");
  pub.mutable_value()->set_double_value(12.5);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  ASSERT_EQ(updates.size(), 2u);

  std::vector<std::pair<uint32_t, std::string>> dsts;
  dsts.emplace_back(updates[0].dst_conn_id(), updates[0].dst_tag());
  dsts.emplace_back(updates[1].dst_conn_id(), updates[1].dst_tag());
  std::sort(dsts.begin(), dsts.end());

  EXPECT_EQ(dsts[0], (std::pair<uint32_t, std::string>{2u, "P"}));
  EXPECT_EQ(dsts[1], (std::pair<uint32_t, std::string>{3u, "功率"}));
}

// 验证：多个源端点指向同一目标端点时，每次发布都生成独立更新，且最新值按处理顺序覆盖。
TEST(DataCenterCoreTest, PublishRoutesManyToOnePreservesUpdatesAndLatestValue) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2, 3});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "功率A", 3, "功率");
  *routes.add_routes() = MakeRoute(2, "功率B", 3, "功率");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest firstPublish;
  firstPublish.set_conn_id(1);
  firstPublish.set_tag("功率A");
  firstPublish.mutable_value()->set_int_value(100);
  std::vector<DataCenterProto::PointUpdate> firstUpdates;
  ASSERT_TRUE(core.Publish(firstPublish, &firstUpdates).ok());
  ASSERT_EQ(firstUpdates.size(), 1u);
  EXPECT_EQ(firstUpdates[0].src_conn_id(), 1u);
  EXPECT_EQ(firstUpdates[0].dst_conn_id(), 3u);
  EXPECT_EQ(firstUpdates[0].dst_tag(), "功率");
  EXPECT_EQ(firstUpdates[0].value().int_value(), 100);

  DataCenterProto::PublishRequest secondPublish;
  secondPublish.set_conn_id(2);
  secondPublish.set_tag("功率B");
  secondPublish.mutable_value()->set_int_value(200);
  std::vector<DataCenterProto::PointUpdate> secondUpdates;
  ASSERT_TRUE(core.Publish(secondPublish, &secondUpdates).ok());
  ASSERT_EQ(secondUpdates.size(), 1u);
  EXPECT_EQ(secondUpdates[0].src_conn_id(), 2u);
  EXPECT_EQ(secondUpdates[0].dst_conn_id(), 3u);
  EXPECT_EQ(secondUpdates[0].dst_tag(), "功率");
  EXPECT_EQ(secondUpdates[0].value().int_value(), 200);

  DataCenterProto::GetLatestRequest latestRequest;
  latestRequest.set_conn_id(3);
  latestRequest.add_tags("功率");
  DataCenterProto::GetLatestResponse latestResponse;
  ASSERT_TRUE(core.GetLatest(latestRequest, &latestResponse).ok());
  ASSERT_EQ(latestResponse.updates_size(), 1);
  EXPECT_EQ(latestResponse.updates(0).src_conn_id(), 2u);
  EXPECT_EQ(latestResponse.updates(0).src_tag(), "功率B");
  EXPECT_EQ(latestResponse.updates(0).value().int_value(), 200);
}

// 验证：同步命令匹配到多个正常业务目的端时必须拒绝歧义，不再特殊处理任何目的模块。
TEST(DataCenterCoreTest, ResolveCommandRouteRejectsMultipleBusinessDestinations) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(4);
  *cfg.add_conns() = MakeConnInfo(1, "IEC104", "104主站");
  *cfg.add_conns() = MakeConnInfo(2, "AGC", "AGC");
  *cfg.add_conns() = MakeConnInfo(3, "AVC", "AVC");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeStableRoute(1, "IEC104", "104主站", "AGC_AGC_AGC总控点",
                                         2, "AGC", "AGC", "AGC总控点");
  *routes.add_routes() = MakeStableRoute(1, "IEC104", "104主站", "AGC_AGC_AGC总控点",
                                         3, "AVC", "AVC", "AVC总控点");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::ExecuteCommandRequest req;
  req.mutable_src()->set_conn_id(1);
  req.mutable_src()->set_tag("AGC_AGC_AGC总控点");
  req.mutable_value()->set_double_value(500.0);
  req.set_quality(DataCenterProto::QUALITY_GOOD);

  DataCenterProto::ExecuteCommandResponse resp;
  ASSERT_TRUE(core.ResolveCommandRoute(req, &resp).ok());
  EXPECT_EQ(resp.status(), DataCenterProto::COMMAND_AMBIGUOUS_ROUTE);
  EXPECT_TRUE(resp.dst().module_name().empty());
}

// 验证：同步命令路由响应保留规范 Decimal20 原文，同时继续填写兼容 double 字段。
TEST(DataCenterCoreTest, ResolveCommandRoutePreservesDecimalRequestedValue) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(3);
  *cfg.add_conns() = MakeConnInfo(1, "IEC104", "104主站");
  *cfg.add_conns() = MakeConnInfo(2, "AGC", "AGC");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeStableRoute(1, "IEC104", "104主站", "有功命令",
                                         2, "AGC", "AGC", "总有功命令");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::ExecuteCommandRequest req;
  req.mutable_src()->set_conn_id(1);
  req.mutable_src()->set_tag("有功命令");
  req.mutable_value()->set_decimal_value("0.10000000000000000001");
  req.set_quality(DataCenterProto::QUALITY_GOOD);

  DataCenterProto::ExecuteCommandResponse resp;
  ASSERT_TRUE(core.ResolveCommandRoute(req, &resp).ok());
  EXPECT_EQ(resp.status(), DataCenterProto::COMMAND_STATUS_UNSPECIFIED);
  EXPECT_EQ(resp.requested_value_decimal(), "0.10000000000000000001");
  EXPECT_DOUBLE_EQ(resp.requested_value(), 0.1);
}

// 验证：GetLatest 返回目标连接内“按目的端点”最新一次路由后的值（按 dst_tag 排序）。
TEST(DataCenterCoreTest, GetLatestReturnsLastRoutedValueByDstEndpoint) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "电压", 2, "U");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("电压");
  pub.mutable_value()->set_int_value(220);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());

  DataCenterProto::GetLatestRequest latestReq;
  latestReq.set_conn_id(2);
  DataCenterProto::GetLatestResponse latestResp;
  ASSERT_TRUE(core.GetLatest(latestReq, &latestResp).ok());
  ASSERT_EQ(latestResp.updates_size(), 1);
  EXPECT_EQ(latestResp.updates(0).dst_tag(), "U");
  EXPECT_EQ(latestResp.updates(0).value().int_value(), 220);
  EXPECT_EQ(latestResp.updates(0).src_conn_id(), 1u);
  EXPECT_EQ(latestResp.updates(0).src_tag(), "电压");
}

// 验证：GetSourceLatest 可读取无路由源点、按 tag 排序，并返回进程内全局递增 sequence。
TEST(DataCenterCoreTest, GetSourceLatestReturnsUnroutedPointsWithGlobalSequence) {
  DataCenterCore core;
  InstallRouteConnections(core, {1});

  DataCenterProto::PublishRequest pubZ;
  pubZ.set_conn_id(1);
  pubZ.set_tag("Z");
  pubZ.mutable_value()->set_int_value(10);
  pubZ.set_ts_ms(1001);
  pubZ.set_quality(DataCenterProto::QUALITY_GOOD);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pubZ, &updates).ok());
  EXPECT_TRUE(updates.empty());

  DataCenterProto::PublishRequest pubA;
  pubA.set_conn_id(1);
  pubA.set_tag("A");
  pubA.mutable_value()->set_double_value(20.5);
  pubA.set_ts_ms(1002);
  pubA.set_quality(DataCenterProto::QUALITY_UNCERTAIN);
  ASSERT_TRUE(core.Publish(pubA, &updates).ok());
  EXPECT_TRUE(updates.empty());

  DataCenterProto::GetSourceLatestRequest req;
  req.set_conn_id(1);
  DataCenterProto::GetSourceLatestResponse resp;
  ASSERT_TRUE(core.GetSourceLatest(req, &resp).ok());
  ASSERT_EQ(resp.updates_size(), 2);
  EXPECT_EQ(resp.updates(0).tag(), "A");
  EXPECT_DOUBLE_EQ(resp.updates(0).value().double_value(), 20.5);
  EXPECT_EQ(resp.updates(0).ts_ms(), 1002);
  EXPECT_EQ(resp.updates(0).quality(), DataCenterProto::QUALITY_UNCERTAIN);
  EXPECT_EQ(resp.updates(1).tag(), "Z");
  EXPECT_EQ(resp.updates(1).value().int_value(), 10);
  EXPECT_EQ(resp.updates(1).ts_ms(), 1001);
  EXPECT_EQ(resp.updates(1).quality(), DataCenterProto::QUALITY_GOOD);
  EXPECT_LT(resp.updates(1).sequence(), resp.updates(0).sequence());

  DataCenterProto::GetSourceLatestRequest filteredReq;
  filteredReq.set_conn_id(1);
  filteredReq.add_tags("Z");
  DataCenterProto::GetSourceLatestResponse filteredResp;
  ASSERT_TRUE(core.GetSourceLatest(filteredReq, &filteredResp).ok());
  ASSERT_EQ(filteredResp.updates_size(), 1);
  EXPECT_EQ(filteredResp.updates(0).tag(), "Z");
  EXPECT_EQ(filteredResp.updates(0).sequence(), resp.updates(1).sequence());
}

// 验证：源端最新值不写入 DataCenterState，按持久化配置恢复后不会带回进程内实时缓存。
TEST(DataCenterCoreTest, GetSourceLatestCacheIsNotRestoredFromPersistentState) {
  DataCenterCore core;
  InstallRouteConnections(core, {1});

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("瞬时功率");
  pub.mutable_value()->set_double_value(88.8);
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());

  DataCenterProto::DataCenterState persistedState;
  *persistedState.mutable_connections() = core.DumpConnectionsConfig();
  *persistedState.mutable_conn_tags() = core.DumpConnTagsConfig();
  *persistedState.mutable_routes() = core.DumpRoutesConfig();

  DataCenterCore restored;
  ASSERT_TRUE(restored.ReplaceConnectionsConfig(persistedState.connections()).ok());
  ASSERT_TRUE(restored.ReplaceConnTagsConfig(persistedState.conn_tags()).ok());
  ASSERT_TRUE(restored.ReplaceRoutesConfig(persistedState.routes()).ok());

  DataCenterProto::GetSourceLatestRequest req;
  req.set_conn_id(1);
  DataCenterProto::GetSourceLatestResponse resp;
  ASSERT_TRUE(restored.GetSourceLatest(req, &resp).ok());
  EXPECT_EQ(resp.updates_size(), 0);
}

// 验证：BatchPublish 在输入合法时会发布全部点并生成对应路由更新。
TEST(DataCenterCoreTest, BatchPublishPublishesAllPointsWhenValid) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  *routes.add_routes() = MakeRoute(1, "C", 2, "D");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::BatchPublishRequest batch;
  auto* p1 = batch.add_points();
  p1->set_conn_id(1);
  p1->set_tag("A");
  p1->mutable_value()->set_int_value(10);

  auto* p2 = batch.add_points();
  p2->set_conn_id(1);
  p2->set_tag("C");
  p2->mutable_value()->set_int_value(20);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.BatchPublish(batch, &updates).ok());
  ASSERT_EQ(updates.size(), 2u);

  DataCenterProto::GetLatestRequest latestReq;
  latestReq.set_conn_id(2);
  DataCenterProto::GetLatestResponse latestResp;
  ASSERT_TRUE(core.GetLatest(latestReq, &latestResp).ok());
  ASSERT_EQ(latestResp.updates_size(), 2);
  EXPECT_EQ(latestResp.updates(0).dst_tag(), "B");
  EXPECT_EQ(latestResp.updates(0).value().int_value(), 10);
  EXPECT_EQ(latestResp.updates(1).dst_tag(), "D");
  EXPECT_EQ(latestResp.updates(1).value().int_value(), 20);

  DataCenterProto::GetSourceLatestRequest sourceLatestReq;
  sourceLatestReq.set_conn_id(1);
  DataCenterProto::GetSourceLatestResponse sourceLatestResp;
  ASSERT_TRUE(core.GetSourceLatest(sourceLatestReq, &sourceLatestResp).ok());
  ASSERT_EQ(sourceLatestResp.updates_size(), 2);
  EXPECT_EQ(sourceLatestResp.updates(0).tag(), "A");
  EXPECT_EQ(sourceLatestResp.updates(0).value().int_value(), 10);
  EXPECT_EQ(sourceLatestResp.updates(1).tag(), "C");
  EXPECT_EQ(sourceLatestResp.updates(1).value().int_value(), 20);
  EXPECT_LT(sourceLatestResp.updates(0).sequence(), sourceLatestResp.updates(1).sequence());
}

// 验证：BatchPublish 在校验失败时具有原子性（不输出 updates，且不更新源端或目的端 latest）。
TEST(DataCenterCoreTest, BatchPublishIsAtomicAndDoesNotUpdateLatestOnValidationFailure) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::BatchPublishRequest batch;
  auto* p1 = batch.add_points();
  p1->set_conn_id(1);
  p1->set_tag("A");
  p1->mutable_value()->set_int_value(10);

  auto* p2 = batch.add_points();
  p2->set_conn_id(1);
  p2->set_tag("");
  p2->mutable_value()->set_int_value(20);

  std::vector<DataCenterProto::PointUpdate> updates;
  auto status = core.BatchPublish(batch, &updates);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_TRUE(updates.empty());

  DataCenterProto::GetLatestRequest latestReq;
  latestReq.set_conn_id(2);
  DataCenterProto::GetLatestResponse latestResp;
  ASSERT_TRUE(core.GetLatest(latestReq, &latestResp).ok());
  EXPECT_EQ(latestResp.updates_size(), 0);

  DataCenterProto::GetSourceLatestRequest sourceLatestReq;
  sourceLatestReq.set_conn_id(1);
  DataCenterProto::GetSourceLatestResponse sourceLatestResp;
  ASSERT_TRUE(core.GetSourceLatest(sourceLatestReq, &sourceLatestResp).ok());
  EXPECT_EQ(sourceLatestResp.updates_size(), 0);
}

// 验证：DumpConnTagsConfig 与 ReplaceConnTagsConfig 可 roundtrip 恢复连接标签注册表配置。
TEST(DataCenterCoreTest, DumpAndReplaceConnTagsConfigRoundtrip) {
  DataCenterCore core;
  InstallRouteConnections(core, {1});

  DataCenterProto::UpsertConnTagsRequest pt;
  pt.set_conn_id(1);
  pt.set_replace(true);
  pt.add_tags("点1");
  pt.add_tags("点2");
  ASSERT_TRUE(core.UpsertConnTags(pt).ok());

  auto config = core.DumpConnTagsConfig();

  DataCenterCore restored;
  InstallRouteConnections(restored, {1});
  ASSERT_TRUE(restored.ReplaceConnTagsConfig(config).ok());

  DataCenterProto::ConnTags table;
  ASSERT_TRUE(restored.GetConnTags(1, &table).ok());
  EXPECT_EQ(table.module_name(), "TestModule");
  EXPECT_EQ(table.conn_name(), "conn-1");
  ASSERT_EQ(table.tags_size(), 2);
  EXPECT_EQ(table.tags(0), "点1");
  EXPECT_EQ(table.tags(1), "点2");
}

// 验证：覆盖连接标签注册表时，会删除引用已移除 tag 的路由，保证连接、tag、路由保持对齐。
TEST(DataCenterCoreTest, UpsertConnTagsReplacePrunesRoutesReferencingRemovedTags) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertConnTagsRequest srcTags;
  srcTags.set_conn_id(1);
  srcTags.set_replace(true);
  srcTags.add_tags("A");
  srcTags.add_tags("C");
  ASSERT_TRUE(core.UpsertConnTags(srcTags).ok());

  DataCenterProto::UpsertConnTagsRequest dstTags;
  dstTags.set_conn_id(2);
  dstTags.set_replace(true);
  dstTags.add_tags("B");
  dstTags.add_tags("D");
  ASSERT_TRUE(core.UpsertConnTags(dstTags).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  *routes.add_routes() = MakeRoute(1, "C", 2, "D");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::UpsertConnTagsRequest replacement;
  replacement.set_conn_id(1);
  replacement.set_replace(true);
  replacement.add_tags("A");
  ASSERT_TRUE(core.UpsertConnTags(replacement).ok());

  DataCenterProto::ListRoutesRequest listReq;
  const auto resp = core.ListRoutes(listReq);
  ASSERT_EQ(resp.routes_size(), 1);
  EXPECT_EQ(resp.routes(0).src().tag(), "A");
  EXPECT_EQ(resp.routes(0).dst().tag(), "B");
}

// 验证：先有路由再增量注册标签时，等价覆盖仍会裁剪不匹配的路由，后续重复覆盖才算无变化。
TEST(DataCenterCoreTest, EqualTagReplacementReportsPrunedRoutesAsChange) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});
  DataCenterProto::UpsertRoutesRequest routes;
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  *routes.add_routes() = MakeRoute(1, "C", 2, "D");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  DataCenterProto::UpsertConnTagsRequest tags;
  tags.set_conn_id(2);
  tags.add_tags("B");
  ASSERT_TRUE(core.UpsertConnTags(tags).ok());
  ASSERT_EQ(core.DumpRoutesConfig().routes_size(), 2);

  tags.set_replace(true);
  bool changed = false;
  ASSERT_TRUE(core.UpsertConnTags(tags, &changed).ok());
  EXPECT_TRUE(changed);
  const auto kept = core.DumpRoutesConfig();
  ASSERT_EQ(kept.routes_size(), 1);
  EXPECT_EQ(kept.routes(0).dst().tag(), "B");
  ASSERT_TRUE(core.UpsertConnTags(tags, &changed).ok());
  EXPECT_FALSE(changed);
}

// 验证：ReplaceConnTagsConfig 会按稳定连接主键合并并去重 tags。
TEST(DataCenterCoreTest, ReplaceConnTagsConfigMergesAndDeduplicatesByStableConnectionKey) {
  DataCenterCore core;
  InstallRouteConnections(core, {1});

  DataCenterProto::ConnTagsConfig config;
  auto* t1 = config.add_conn_tags();
  t1->set_conn_id(1);
  t1->set_module_name("TestModule");
  t1->set_conn_name("conn-1");
  t1->add_tags("A");
  t1->add_tags("B");

  auto* t2 = config.add_conn_tags();
  t2->set_conn_id(99);
  t2->set_module_name("TestModule");
  t2->set_conn_name("conn-1");
  t2->add_tags("B");
  t2->add_tags("C");

  ASSERT_TRUE(core.ReplaceConnTagsConfig(config).ok());

  DataCenterProto::ConnTags table;
  ASSERT_TRUE(core.GetConnTags(1, &table).ok());
  ASSERT_EQ(table.tags_size(), 3);
  EXPECT_EQ(table.tags(0), "A");
  EXPECT_EQ(table.tags(1), "B");
  EXPECT_EQ(table.tags(2), "C");
}

// 验证：DumpRoutesConfig 与 ReplaceRoutesConfig 可 roundtrip 恢复路由配置。
TEST(DataCenterCoreTest, DumpAndReplaceRoutesConfigRoundtrip) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2, 3});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "源点", 2, "目的点");
  *routes.add_routes() = MakeRoute(1, "源点", 3, "目的点2");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  auto config = core.DumpRoutesConfig();

  DataCenterCore restored;
  InstallRouteConnections(restored, {1, 2, 3});
  ASSERT_TRUE(restored.ReplaceRoutesConfig(config).ok());

  DataCenterProto::ListRoutesRequest req;
  auto resp = restored.ListRoutes(req);
  ASSERT_EQ(resp.routes_size(), 2);
  EXPECT_EQ(resp.routes(0).src().conn_id(), 1u);
  EXPECT_EQ(resp.routes(0).src().tag(), "源点");
  EXPECT_EQ(resp.routes(0).dst().conn_id(), 2u);
  EXPECT_EQ(resp.routes(0).dst().tag(), "目的点");
  EXPECT_EQ(resp.routes(1).dst().conn_id(), 3u);
  EXPECT_EQ(resp.routes(1).dst().tag(), "目的点2");
}

// 验证：稳定路由以 module_name/conn_name/tag 为长期身份，连接 ID 重排后仍能正确转发。
TEST(DataCenterCoreTest, StableRoutesSurviveConnIdReallocation) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(21);
  *cfg.add_conns() = MakeConnInfo(10, "DLT645", "lora-1");
  *cfg.add_conns() = MakeConnInfo(20, "IEC104", "upper");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeStableRoute(10, "DLT645", "lora-1", "A相电压", 20, "IEC104", "upper", "Uab");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  const auto stableConfig = core.DumpRoutesConfig();

  DataCenterCore restored;
  DataCenterProto::ConnectionsConfig remapped;
  remapped.set_next_conn_id(102);
  *remapped.add_conns() = MakeConnInfo(101, "DLT645", "lora-1");
  *remapped.add_conns() = MakeConnInfo(102, "IEC104", "upper");
  ASSERT_TRUE(restored.ReplaceConnectionsConfig(remapped).ok());
  ASSERT_TRUE(restored.ReplaceRoutesConfig(stableConfig).ok());

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(101);
  pub.set_tag("A相电压");
  pub.mutable_value()->set_double_value(220.5);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(restored.Publish(pub, &updates).ok());
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates[0].src_conn_id(), 101u);
  EXPECT_EQ(updates[0].src_tag(), "A相电压");
  EXPECT_EQ(updates[0].dst_conn_id(), 102u);
  EXPECT_EQ(updates[0].dst_tag(), "Uab");
  EXPECT_EQ(updates[0].value().double_value(), 220.5);
}

// 验证：稳定路由中的旧 conn_id 与当前连接表不一致时，按稳定连接主键恢复并使用当前 conn_id 转发。
TEST(DataCenterCoreTest, StableRoutesIgnoreStaleConnIdWhenRestoring) {
  DataCenterProto::RoutesConfig config;
  *config.add_routes() = MakeStableRoute(1, "AGC", "控制组2", "AGC总有功测量点",
                                         2, "IEC104", "IEC104", "AGC_控制组1_AGC总有功测量点");

  DataCenterCore restored;
  DataCenterProto::ConnectionsConfig remapped;
  remapped.set_next_conn_id(4);
  *remapped.add_conns() = MakeConnInfo(1, "IEC104", "IEC104");
  *remapped.add_conns() = MakeConnInfo(3, "AGC", "控制组2");
  ASSERT_TRUE(restored.ReplaceConnectionsConfig(remapped).ok());
  ASSERT_TRUE(restored.ReplaceRoutesConfig(config).ok());

  DataCenterProto::ListRoutesRequest listReq;
  const auto listResp = restored.ListRoutes(listReq);
  ASSERT_EQ(listResp.routes_size(), 1);
  EXPECT_EQ(listResp.routes(0).src().conn_id(), 3u);
  EXPECT_EQ(listResp.routes(0).src().module_name(), "AGC");
  EXPECT_EQ(listResp.routes(0).src().conn_name(), "控制组2");
  EXPECT_EQ(listResp.routes(0).dst().conn_id(), 1u);
  EXPECT_EQ(listResp.routes(0).dst().module_name(), "IEC104");
  EXPECT_EQ(listResp.routes(0).dst().conn_name(), "IEC104");

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(3);
  pub.set_tag("AGC总有功测量点");
  pub.mutable_value()->set_double_value(123.0);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(restored.Publish(pub, &updates).ok());
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates[0].src_conn_id(), 3u);
  EXPECT_EQ(updates[0].dst_conn_id(), 1u);
  EXPECT_EQ(updates[0].dst_tag(), "AGC_控制组1_AGC总有功测量点");
}

// 验证：稳定连接主键不存在时拒绝写入，不能退回使用指向其他连接的 conn_id。
TEST(DataCenterCoreTest, StableRoutesDoNotFallbackToMismatchedStaleConnId) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(3);
  *cfg.add_conns() = MakeConnInfo(1, "IEC104", "IEC104");
  *cfg.add_conns() = MakeConnInfo(2, "ModbusRTU", "485-3");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());

  DataCenterProto::UpsertConnTagsRequest pt;
  pt.set_conn_id(1);
  pt.set_replace(true);
  pt.add_tags("AGC总有功测量点");
  ASSERT_TRUE(core.UpsertConnTags(pt).ok());

  DataCenterProto::RoutesConfig config;
  *config.add_routes() = MakeStableRoute(1, "AGC", "控制组2", "AGC总有功测量点",
                                         2, "IEC104", "IEC104", "AGC_控制组1_AGC总有功测量点");

  const auto status = core.ReplaceRoutesConfig(config);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：稳定路由携带旧 conn_id 时，连接标签注册表按稳定主键解析后的当前连接校验，不能被旧 conn_id 的 tags 误放行。
TEST(DataCenterCoreTest, StableRoutesValidateConnTagsByStableConnectionKeyNotStaleConnId) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(4);
  *cfg.add_conns() = MakeConnInfo(1, "IEC104", "IEC104");
  *cfg.add_conns() = MakeConnInfo(3, "AGC", "控制组2");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());

  DataCenterProto::UpsertConnTagsRequest staleTags;
  staleTags.set_conn_id(1);
  staleTags.set_replace(true);
  staleTags.add_tags("AGC总有功测量点");
  ASSERT_TRUE(core.UpsertConnTags(staleTags).ok());

  DataCenterProto::UpsertConnTagsRequest currentTags;
  currentTags.set_conn_id(3);
  currentTags.set_replace(true);
  currentTags.add_tags("其他点");
  ASSERT_TRUE(core.UpsertConnTags(currentTags).ok());

  DataCenterProto::RoutesConfig config;
  *config.add_routes() = MakeStableRoute(1, "AGC", "控制组2", "AGC总有功测量点",
                                         1, "IEC104", "IEC104", "AGC_控制组1_AGC总有功测量点");

  const auto status = core.ReplaceRoutesConfig(config);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：当前 conn_id 路由请求在连接注册表可用时会归一化为稳定连接主键。
TEST(DataCenterCoreTest, ConnIdRouteRequestsDumpWithStableConnectionKeysWhenConnectionsExist) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(3);
  *cfg.add_conns() = MakeConnInfo(1, "ModbusRTU", "485-3");
  *cfg.add_conns() = MakeConnInfo(2, "IEC104", "upper");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "功率", 2, "P");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  auto dumped = core.DumpRoutesConfig();
  ASSERT_EQ(dumped.routes_size(), 1);
  EXPECT_EQ(dumped.routes(0).src().conn_id(), 1u);
  EXPECT_EQ(dumped.routes(0).src().module_name(), "ModbusRTU");
  EXPECT_EQ(dumped.routes(0).src().conn_name(), "485-3");
  EXPECT_EQ(dumped.routes(0).src().tag(), "功率");
  EXPECT_EQ(dumped.routes(0).dst().conn_id(), 2u);
  EXPECT_EQ(dumped.routes(0).dst().module_name(), "IEC104");
  EXPECT_EQ(dumped.routes(0).dst().conn_name(), "upper");
  EXPECT_EQ(dumped.routes(0).dst().tag(), "P");
}

// 验证：conn_id 路由请求在缺少连接注册表时拒绝写入，避免把不明语义的路由写入内存。
TEST(DataCenterCoreTest, ConnIdRouteRequestsFailWhenConnectionRegistryMissing) {
  DataCenterCore core;

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "功率", 2, "P");

  auto status = core.UpsertRoutes(routes);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：连接重命名后，稳定路由引用会迁移到新连接主键并继续转发。
TEST(DataCenterCoreTest, RenameConnectionRewritesStableRoutes) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(3);
  *cfg.add_conns() = MakeConnInfo(1, "ModbusRTU", "old");
  *cfg.add_conns() = MakeConnInfo(2, "IEC104", "upper");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeStableRoute(1, "ModbusRTU", "old", "功率", 2, "IEC104", "upper", "P");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::RenameConnectionRequest rename;
  *rename.mutable_old_key() = MakeConnKey("ModbusRTU", "old");
  *rename.mutable_new_key() = MakeConnKey("ModbusRTU", "new");
  DataCenterProto::ConnectionInfo renamed;
  ASSERT_TRUE(core.RenameConnection(rename, &renamed).ok());
  EXPECT_EQ(renamed.conn_id(), 1u);

  auto dumped = core.DumpRoutesConfig();
  ASSERT_EQ(dumped.routes_size(), 1);
  EXPECT_EQ(dumped.routes(0).src().module_name(), "ModbusRTU");
  EXPECT_EQ(dumped.routes(0).src().conn_name(), "new");

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("功率");
  pub.mutable_value()->set_int_value(7);
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  ASSERT_EQ(updates.size(), 1u);
  EXPECT_EQ(updates[0].dst_conn_id(), 2u);
  EXPECT_EQ(updates[0].dst_tag(), "P");
}

// 验证：ReplaceRoutesConfig 会按 (src,dst) 对路由去重。
TEST(DataCenterCoreTest, ReplaceRoutesConfigDeduplicatesBySrcDst) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::RoutesConfig config;
  *config.add_routes() = MakeRoute(1, "A", 2, "B");
  *config.add_routes() = MakeRoute(1, "A", 2, "B");

  ASSERT_TRUE(core.ReplaceRoutesConfig(config).ok());

  DataCenterProto::ListRoutesRequest req;
  auto resp = core.ListRoutes(req);
  ASSERT_EQ(resp.routes_size(), 1);
  EXPECT_EQ(resp.routes(0).src().conn_id(), 1u);
  EXPECT_EQ(resp.routes(0).src().tag(), "A");
  EXPECT_EQ(resp.routes(0).dst().conn_id(), 2u);
  EXPECT_EQ(resp.routes(0).dst().tag(), "B");
}

// 验证：当连接标签注册表存在时，ReplaceRoutesConfig 会校验 tag 必须在注册表内。
TEST(DataCenterCoreTest, ReplaceRoutesConfigValidatesAgainstConnTagsWhenPresent) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertConnTagsRequest pt;
  pt.set_conn_id(1);
  pt.set_replace(true);
  pt.add_tags("存在的点");
  ASSERT_TRUE(core.UpsertConnTags(pt).ok());

  DataCenterProto::RoutesConfig config;
  *config.add_routes() = MakeRoute(1, "不存在的点", 2, "目的点");

  auto status = core.ReplaceRoutesConfig(config);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：ReplaceConnectionsConfig 在 next_conn_id=0 时会按 max(conn_id)+1 计算；且当 next_conn_id 太小时会向上修正。
TEST(DataCenterCoreTest, ReplaceConnectionsConfigComputesAndClampsNextConnId) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig empty;
  empty.set_next_conn_id(0);
  ASSERT_TRUE(core.ReplaceConnectionsConfig(empty).ok());
  EXPECT_EQ(core.DumpConnectionsConfig().next_conn_id(), 1u);

  DataCenterProto::ConnectionsConfig cfg;
  cfg.set_next_conn_id(1);  // 小于 computedNext，应被修正。
  *cfg.add_conns() = MakeConnInfo(5, "M1", "C1");
  *cfg.add_conns() = MakeConnInfo(2, "M2", "C2");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(cfg).ok());
  EXPECT_EQ(core.DumpConnectionsConfig().next_conn_id(), 6u);

  DataCenterProto::ConnectionsConfig keep;
  keep.set_next_conn_id(100);  // 大于 computedNext，应保持不变。
  *keep.add_conns() = MakeConnInfo(5, "M1", "C1");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(keep).ok());
  EXPECT_EQ(core.DumpConnectionsConfig().next_conn_id(), 100u);
}

// 验证：ReplaceConnectionsConfig 会拒绝重复 conn_id。
TEST(DataCenterCoreTest, ReplaceConnectionsConfigRejectsDuplicateConnId) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  *cfg.add_conns() = MakeConnInfo(1, "M1", "A");
  *cfg.add_conns() = MakeConnInfo(1, "M2", "B");

  auto status = core.ReplaceConnectionsConfig(cfg);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：ReplaceConnectionsConfig 会拒绝重复 (module_name, conn_name)。
TEST(DataCenterCoreTest, ReplaceConnectionsConfigRejectsDuplicateConnKey) {
  DataCenterCore core;

  DataCenterProto::ConnectionsConfig cfg;
  *cfg.add_conns() = MakeConnInfo(1, "M", "A");
  *cfg.add_conns() = MakeConnInfo(2, "M", "A");

  auto status = core.ReplaceConnectionsConfig(cfg);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：UpsertConnection 在 conn_id 未分配时返回 NOT_FOUND。
TEST(DataCenterCoreTest, UpsertConnectionReturnsNotFoundWhenConnIdNotAllocated) {
  DataCenterCore core;

  DataCenterProto::UpsertConnectionRequest req;
  *req.mutable_conn() = MakeConnInfo(123, "M", "C");

  auto status = core.UpsertConnection(req);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：恢复和更新连接时忽略外来标签数，目录实时读取去重后的注册表，持久化配置不携带计数。
TEST(DataCenterCoreTest, ConnectionTagCountsAreDerivedOnlyForListing) {
  DataCenterCore core;
  DataCenterProto::ConnectionsConfig config;
  *config.add_conns() = MakeConnInfo(1, "M", "old");
  config.mutable_conns(0)->set_tag_count(999);
  ASSERT_TRUE(core.ReplaceConnectionsConfig(config).ok());
  EXPECT_FALSE(core.DumpConnectionsConfig().conns(0).has_tag_count());

  DataCenterProto::UpsertConnTagsRequest tags;
  tags.set_conn_id(1);
  tags.add_tags("甲");
  tags.add_tags("乙");
  tags.add_tags("甲");
  ASSERT_TRUE(core.UpsertConnTags(tags).ok());
  DataCenterProto::UpsertConnectionRequest update;
  *update.mutable_conn() = MakeConnInfo(1, "M", "new");
  update.mutable_conn()->set_tag_count(888);
  ASSERT_TRUE(core.UpsertConnection(update).ok());
  const auto listed = core.ListConnections();
  ASSERT_EQ(listed.conns_size(), 1);
  EXPECT_EQ(listed.conns(0).tag_count(), 2u);
  EXPECT_FALSE(core.DumpConnectionsConfig().conns(0).has_tag_count());

  tags.set_replace(true);
  tags.clear_tags();
  ASSERT_TRUE(core.UpsertConnTags(tags).ok());
  const auto cleared = core.ListConnections();
  ASSERT_EQ(cleared.conns_size(), 1);
  EXPECT_TRUE(cleared.conns(0).has_tag_count());
  EXPECT_EQ(cleared.conns(0).tag_count(), 0u);
}

// 验证：UpsertConnection 会更新 key 映射，旧 key 不再可查询。
TEST(DataCenterCoreTest, UpsertConnectionUpdatesKeyMappingAndAllowsLookupByNewKey) {
  DataCenterCore core;

  DataCenterProto::GetOrCreateConnectionRequest createReq;
  *createReq.mutable_key() = MakeConnKey("M", "old");

  DataCenterProto::ConnectionInfo created;
  ASSERT_TRUE(core.GetOrCreateConnection(createReq, &created).ok());

  DataCenterProto::UpsertConnectionRequest upsertReq;
  *upsertReq.mutable_conn() = MakeConnInfo(created.conn_id(), "M", "new");
  ASSERT_TRUE(core.UpsertConnection(upsertReq).ok());

  DataCenterProto::ConnectionInfo gotOld;
  auto oldStatus = core.GetConnectionByKey(MakeConnKey("M", "old"), &gotOld);
  EXPECT_FALSE(oldStatus.ok());
  EXPECT_EQ(oldStatus.error_code(), grpc::StatusCode::NOT_FOUND);

  DataCenterProto::ConnectionInfo gotNew;
  ASSERT_TRUE(core.GetConnectionByKey(MakeConnKey("M", "new"), &gotNew).ok());
  EXPECT_EQ(gotNew.conn_id(), created.conn_id());

  DataCenterProto::GetOrCreateConnectionRequest getReq;
  *getReq.mutable_key() = MakeConnKey("M", "new");
  DataCenterProto::ConnectionInfo gotAgain;
  ASSERT_TRUE(core.GetOrCreateConnection(getReq, &gotAgain).ok());
  EXPECT_EQ(gotAgain.conn_id(), created.conn_id());
}

// 验证：UpsertConnection 在 key 已被其他 conn_id 占用时返回 ALREADY_EXISTS。
TEST(DataCenterCoreTest, UpsertConnectionReturnsAlreadyExistsWhenKeyBelongsToOtherConnId) {
  DataCenterCore core;

  DataCenterProto::GetOrCreateConnectionRequest c1;
  *c1.mutable_key() = MakeConnKey("M", "A");
  DataCenterProto::ConnectionInfo conn1;
  ASSERT_TRUE(core.GetOrCreateConnection(c1, &conn1).ok());

  DataCenterProto::GetOrCreateConnectionRequest c2;
  *c2.mutable_key() = MakeConnKey("M", "B");
  DataCenterProto::ConnectionInfo conn2;
  ASSERT_TRUE(core.GetOrCreateConnection(c2, &conn2).ok());

  DataCenterProto::UpsertConnectionRequest upsertReq;
  *upsertReq.mutable_conn() = MakeConnInfo(conn1.conn_id(), "M", "B");
  auto status = core.UpsertConnection(upsertReq);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：ListRoutes 支持按 src/dst 过滤。
TEST(DataCenterCoreTest, ListRoutesFiltersByFields) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2, 3});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  *routes.add_routes() = MakeRoute(1, "C", 2, "D");
  *routes.add_routes() = MakeRoute(3, "A", 2, "B");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::ListRoutesRequest req;
  req.set_src_conn_id(1);
  req.set_dst_tag("B");
  auto resp = core.ListRoutes(req);
  ASSERT_EQ(resp.routes_size(), 1);
  EXPECT_EQ(resp.routes(0).src().conn_id(), 1u);
  EXPECT_EQ(resp.routes(0).src().tag(), "A");
  EXPECT_EQ(resp.routes(0).dst().conn_id(), 2u);
  EXPECT_EQ(resp.routes(0).dst().tag(), "B");
}

// 连接和点名按编号、标签稳定分页，跨连接保留同名点的身份，标签替换后旧索引失效。
TEST(DataCenterCoreTest, QueryPageKeepsTagOwnersAndInvalidatesReplacedTags) {
  DataCenterCore core;
  InstallRouteConnections(core, {8, 2, 19});
  DataCenterProto::UpsertConnTagsRequest tags;
  tags.set_replace(true);
  tags.add_tags("电压B");
  tags.add_tags("电压A");
  tags.add_tags("电压A");
  for (auto id : {8, 2}) {
    tags.set_conn_id(id);
    ASSERT_TRUE(core.UpsertConnTags(tags).ok());
  }
  using Request = DataCenterProto::QueryPageRequest;
  Request query;
  DataCenterProto::QueryPageResponse page;
  query.set_kind(Request::CONNECTIONS);
  query.set_limit(1);
  query.set_offset(1);
  query.set_search("testmodule");
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  ASSERT_EQ(page.total(), 3u);
  ASSERT_EQ(page.connections_size(), 1);
  EXPECT_EQ(page.connections(0).conn_id(), 8u);
  EXPECT_EQ(page.connections(0).tag_count(), 2u);
  query.set_kind(Request::MODULES);
  query.set_offset(0);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  ASSERT_EQ(page.total(), 1u);
  ASSERT_EQ(page.connections_size(), 1);
  EXPECT_EQ(page.connections(0).conn_id(), 2u);
  query.set_kind(Request::CONNECTIONS);
  query.add_conn_names("conn-8");
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  ASSERT_EQ(page.total(), 1u);
  ASSERT_EQ(page.connections_size(), 1);
  EXPECT_EQ(page.connections(0).conn_id(), 8u);
  query.clear_conn_names();
  query.set_offset(1);
  query.set_kind(Request::TAGS);
  query.set_search("压a");
  query.add_conn_ids(8);
  query.add_conn_ids(2);
  query.add_conn_ids(8);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_EQ(page.total(), 2u);
  ASSERT_EQ(page.points_size(), 1);
  EXPECT_EQ(page.points(0).conn_id(), 8u);
  EXPECT_EQ(page.points(0).conn_name(), "conn-8");
  EXPECT_EQ(page.points(0).tag(), "电压A");
  const auto revision = page.revision();
  tags.clear_tags();
  ASSERT_TRUE(core.UpsertConnTags(tags).ok());
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_NE(page.revision(), revision);
  EXPECT_EQ(page.total(), 1u);
  EXPECT_EQ(page.points_size(), 0);
  query.set_offset(0);
  query.set_search("conn-8");
  query.set_search_owner(true);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_EQ(page.total(), 2u);
  query.set_limit(513);
  EXPECT_EQ(core.QueryPage(query, &page).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：数字段按数值稳定排序，前导零不会引入相等键，超过整数位宽也不溢出。
TEST(DataCenterCoreTest, NaturalTagOrderAcrossPageBoundary) {
  DataCenterCore core;
  InstallRouteConnections(core, {7});
  DataCenterProto::UpsertConnTagsRequest tags;
  tags.set_conn_id(7);
  for (const auto *tag : {"电压10", "电压02", "电压2", "电压999999999999999999999999", "电压11", "电压00", "电压0"}) {
    tags.add_tags(tag);
  }
  ASSERT_TRUE(core.UpsertConnTags(tags).ok());
  DataCenterProto::QueryPageRequest query;
  query.set_kind(DataCenterProto::QueryPageRequest::TAGS);
  query.set_offset(1);
  query.set_limit(5);
  DataCenterProto::QueryPageResponse page;
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  ASSERT_EQ(page.points_size(), 5);
  EXPECT_EQ(page.points(0).tag(), "电压00");
  EXPECT_EQ(page.points(1).tag(), "电压2");
  EXPECT_EQ(page.points(2).tag(), "电压02");
  EXPECT_EQ(page.points(3).tag(), "电压10");
  EXPECT_EQ(page.points(4).tag(), "电压11");
  query.add_endpoint_tags("　电压2\t");
  query.add_endpoint_tags("电压10");
  query.set_offset(0);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  ASSERT_EQ(page.points_size(), 2);
  EXPECT_EQ(page.points(0).tag(), "电压2");
  EXPECT_EQ(page.points(1).tag(), "电压10");
}

// 路由按完整稳定主键排序，先筛选再分页，内部路由只在总览计数中可见。
TEST(DataCenterCoreTest, QueryPageFiltersRoutesBeforePagingAndCounting) {
  DataCenterCore core;
  DataCenterProto::ConnectionsConfig config;
  *config.add_conns() = MakeConnInfo(1, "RTU", "电站");
  *config.add_conns() = MakeConnInfo(2, "IEC104", "上送");
  *config.add_conns() = MakeConnInfo(3, "ControlOrchestrator", "control-orchestrator");
  ASSERT_TRUE(core.ReplaceConnectionsConfig(config).ok());
  DataCenterProto::UpsertRoutesRequest routes;
  *routes.add_routes() = MakeRoute(1, "B", 2, "功率");
  *routes.add_routes() = MakeRoute(1, "A", 2, "功率");
  *routes.add_routes() = MakeRoute(3, "A", 2, "功率");
  *routes.add_routes() = MakeRoute(1, "A", 3, "内部");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());
  DataCenterProto::QueryPageRequest query;
  query.set_kind(DataCenterProto::QueryPageRequest::ROUTES);
  DataCenterProto::QueryPageResponse page;
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_EQ(page.total(), 4u);
  EXPECT_EQ(page.routes_size(), 0);
  query.add_conn_ids(3);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_EQ(page.total(), 2u);
  // 另一端也有 A，不能与编号 3 跨端组合命中。
  query.add_endpoint_tags("A");
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_EQ(page.total(), 1u);
  query.add_endpoint_tags("内部");
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_EQ(page.total(), 2u);
  query.clear_endpoint_tags();
  query.clear_conn_ids();
  query.set_hide_internal(true);
  query.set_search("iec104");
  query.set_dst_tag("功率");
  query.set_limit(1);
  query.set_offset(1);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  ASSERT_EQ(page.total(), 2u);
  ASSERT_EQ(page.routes_size(), 1);
  EXPECT_EQ(page.routes(0).src().tag(), "B");
  query.set_offset(0);
  query.set_limit(3);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  ASSERT_EQ(page.routes_size(), 2);
  EXPECT_EQ(page.routes(0).src().tag(), "A");
  EXPECT_EQ(page.routes(1).src().tag(), "B");
  EXPECT_EQ(page.available(), 2u);
  query.set_src_tag("A");
  query.set_offset(0);
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_EQ(page.total(), 1u);
  EXPECT_EQ(page.available(), 2u);
  const auto revision = page.revision();
  DataCenterProto::DeleteRoutesRequest remove;
  *remove.add_routes() = routes.routes(1);
  ASSERT_TRUE(core.DeleteRoutes(remove).ok());
  ASSERT_TRUE(core.QueryPage(query, &page).ok());
  EXPECT_NE(page.revision(), revision);
  EXPECT_EQ(page.total(), 0u);
  EXPECT_EQ(page.routes_size(), 0);
}

// 验证：DeleteRoutes 会删除指定路由，并使后续 Publish 不再产生更新。
TEST(DataCenterCoreTest, DeleteRoutesRemovesRouteAndStopsPublish) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest pub;
  pub.set_conn_id(1);
  pub.set_tag("A");
  pub.mutable_value()->set_int_value(1);

  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  ASSERT_EQ(updates.size(), 1u);

  DataCenterProto::DeleteRoutesRequest del;
  *del.add_routes() = MakeRoute(1, "A", 2, "B");
  ASSERT_TRUE(core.DeleteRoutes(del).ok());

  updates.clear();
  ASSERT_TRUE(core.Publish(pub, &updates).ok());
  EXPECT_TRUE(updates.empty());
}

// 验证：DeleteRoutes 校验失败时不会删除已经处理过的部分路由。
TEST(DataCenterCoreTest, DeleteRoutesFailureKeepsExistingRoutes) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  *routes.add_routes() = MakeRoute(1, "C", 2, "D");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::DeleteRoutesRequest del;
  *del.add_routes() = MakeRoute(1, "A", 2, "B");
  *del.add_routes() = MakeRoute(99, "不存在的连接", 2, "D");

  auto status = core.DeleteRoutes(del);
  EXPECT_FALSE(status.ok());
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);

  DataCenterProto::ListRoutesRequest listReq;
  auto listResp = core.ListRoutes(listReq);
  ASSERT_EQ(listResp.routes_size(), 2);
  EXPECT_EQ(listResp.routes(0).src().tag(), "A");
  EXPECT_EQ(listResp.routes(0).dst().tag(), "B");
  EXPECT_EQ(listResp.routes(1).src().tag(), "C");
  EXPECT_EQ(listResp.routes(1).dst().tag(), "D");
}

// 验证：GetLatest 支持 tags 过滤，仅返回指定目的点的最新值。
TEST(DataCenterCoreTest, GetLatestFiltersByTags) {
  DataCenterCore core;
  InstallRouteConnections(core, {1, 2});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  *routes.add_routes() = MakeRoute(1, "C", 2, "D");
  ASSERT_TRUE(core.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest pubA;
  pubA.set_conn_id(1);
  pubA.set_tag("A");
  pubA.mutable_value()->set_int_value(10);
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(core.Publish(pubA, &updates).ok());

  DataCenterProto::PublishRequest pubC;
  pubC.set_conn_id(1);
  pubC.set_tag("C");
  pubC.mutable_value()->set_int_value(20);
  ASSERT_TRUE(core.Publish(pubC, &updates).ok());

  DataCenterProto::GetLatestRequest req;
  req.set_conn_id(2);
  req.add_tags("D");
  DataCenterProto::GetLatestResponse resp;
  ASSERT_TRUE(core.GetLatest(req, &resp).ok());
  ASSERT_EQ(resp.updates_size(), 1);
  EXPECT_EQ(resp.updates(0).dst_tag(), "D");
  EXPECT_EQ(resp.updates(0).value().int_value(), 20);
}

// 验证：新的 DataCenterCore 实例拥有新的进程统计窗口，启动时间有效且计数清零。
TEST(DataCenterCoreTest, ThroughputSnapshotStartsFreshForNewCoreInstance) {
  DataCenterCore first;
  InstallRouteConnections(first, {1, 2});

  DataCenterProto::UpsertRoutesRequest routes;
  routes.set_replace(true);
  *routes.add_routes() = MakeRoute(1, "A", 2, "B");
  ASSERT_TRUE(first.UpsertRoutes(routes).ok());

  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(1);
  publish.set_tag("A");
  publish.mutable_value()->set_int_value(1);
  std::vector<DataCenterProto::PointUpdate> updates;
  ASSERT_TRUE(first.Publish(publish, &updates).ok());
  ASSERT_EQ(first.GetThroughputSnapshot().peak_points_per_second(), 1u);

  const auto secondSnapshot = DataCenterCore{}.GetThroughputSnapshot();
  EXPECT_GT(secondSnapshot.process_start_time_ms(), 0);
  EXPECT_EQ(secondSnapshot.current_points_per_second(), 0u);
  EXPECT_EQ(secondSnapshot.peak_points_per_second(), 0u);
  EXPECT_EQ(secondSnapshot.samples_size(), 0);
}
