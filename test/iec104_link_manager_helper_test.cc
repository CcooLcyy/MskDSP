#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#define private public
#include "IEC104LinkManager.h"
#undef private

#include "IEC104FixedValue.hpp"
#include "IEC104ReportPolicy.hpp"
#include "IEC104SoeStore.h"
#include "support/FakeDataCenter.hpp"

namespace {
using IEC104::LinkManager;
using IEC104::PointTable;
using IEC104::PointValue;
using IEC104::CommandValue;

class ScopedSimulationTempDir {
public:
  ScopedSimulationTempDir() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() / ("iec104_apply_simulation_test_" + std::to_string(now));
    std::filesystem::create_directories(path_);
  }

  ~ScopedSimulationTempDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  const std::filesystem::path &path() const {
    return path_;
  }

private:
  std::filesystem::path path_;
};

IEC104Proto::LinkConfig MakeClientConfig(const std::string& name, IEC104Proto::StationRole role) {
  IEC104Proto::LinkConfig config;
  config.set_conn_name(name);
  config.set_role(IEC104Proto::ROLE_CLIENT);
  config.mutable_remote()->set_ip("127.0.0.1");
  config.mutable_remote()->set_port(2404);
  config.set_station_role(role);
  return config;
}

PointTable MakePointTable() {
  PointTable table;
  IEC104Proto::UpsertPointTableRequest req;

  auto* p1 = req.add_points();
  p1->set_tag("float-tag");
  p1->set_ioa(100);
  p1->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  p1->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  p1->set_scale(2.0);
  p1->set_offset(1.0);
  p1->set_deadband(0.5);

  auto* p3 = req.add_points();
  p3->set_tag("float-tag-2");
  p3->set_ioa(101);
  p3->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  p3->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  p3->set_scale(1.0);
  p3->set_offset(0.0);

  auto* p2 = req.add_points();
  p2->set_tag("single-tag");
  p2->set_ioa(200);
  p2->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  p2->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION);

  auto* remoteAdjust = req.add_points();
  remoteAdjust->set_tag("remote-adjust-tag");
  remoteAdjust->set_ioa(102);
  remoteAdjust->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  remoteAdjust->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST);
  remoteAdjust->set_scale(2.0);
  remoteAdjust->set_offset(1.0);

  auto* remoteControl = req.add_points();
  remoteControl->set_tag("remote-control-tag");
  remoteControl->set_ioa(201);
  remoteControl->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  remoteControl->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL);

  auto* doubleControl = req.add_points();
  doubleControl->set_tag("double-control-tag");
  doubleControl->set_ioa(202);
  doubleControl->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  doubleControl->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL);
  doubleControl->set_remote_control_type(IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE);

  table.Upsert(req.points(), true);
  return table;
}

const IEC104Proto::SimulationPoint *FindSimulationPoint(
    const IEC104Proto::SimulationSnapshot &snapshot, const std::string &tag) {
  for (const auto &point : snapshot.points()) {
    if (point.tag() == tag) {
      return &point;
    }
  }
  return nullptr;
}

class IEC104ManualSimulationTest : public ::testing::Test {
protected:
  void SetUp() override {
    mgr.setDataCenterStub(MakeStub(&state));
    LinkManager::LinkRuntime runtime;
    runtime.connId = 7;
    runtime.config = MakeClientConfig("manual", IEC104Proto::STATION_ROLE_SLAVE);
    runtime.pointTable = MakePointTable();
    mgr.linksByName_.emplace("manual", std::move(runtime));
    request.set_conn_name("manual");
  }

  IEC104Proto::SimulationPoint *AddFloat(double value) {
    auto *point = request.add_points();
    point->set_tag("float-tag");
    point->set_type(IEC104Proto::POINT_TYPE_FLOAT);
    point->set_double_value(value);
    return point;
  }

  IEC104Proto::SimulationPoint *AddSingle(bool value) {
    auto *point = request.add_points();
    point->set_tag("single-tag");
    point->set_type(IEC104Proto::POINT_TYPE_SINGLE);
    point->set_bool_value(value);
    return point;
  }

  FakeDataCenterState state;
  LinkManager mgr{"IEC104"};
  IEC104Proto::SetSimulationValuesRequest request;
  IEC104Proto::SimulationSnapshot response;
};
}  // 命名空间结束

// 验证默认状态、空快照/非法间隔原子拒绝和停止链路时允许预先启用。
TEST_F(IEC104ManualSimulationTest, PeriodicReportValidatesBeforeChangingState) {
  IEC104Proto::SimulationPeriodicStatus status;
  ASSERT_TRUE(mgr.GetSimulationPeriodicStatus("manual", &status).ok());
  EXPECT_FALSE(status.enabled());
  EXPECT_FALSE(status.running());
  EXPECT_EQ(status.interval_seconds(), 5u);
  EXPECT_EQ(status.last_sent_ms(), 0);
  IEC104Proto::SimulationPeriodicReportRequest config;
  config.set_conn_name("manual");
  config.set_enabled(true);
  config.set_interval_seconds(5);
  EXPECT_EQ(mgr.SetSimulationPeriodicReport(config, &status).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  AddFloat(11.0);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  ASSERT_TRUE(mgr.SetSimulationPeriodicReport(config, &status).ok());
  EXPECT_TRUE(status.enabled());
  EXPECT_FALSE(status.running());
  for (const auto invalid : {0u, 3601u}) {
    config.set_interval_seconds(invalid);
    EXPECT_EQ(mgr.SetSimulationPeriodicReport(config, &status).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    ASSERT_TRUE(mgr.GetSimulationPeriodicStatus("manual", &status).ok());
    EXPECT_TRUE(status.enabled());
    EXPECT_EQ(status.interval_seconds(), 5u);
  }
  ASSERT_TRUE(mgr.ClearSimulationValues("manual").ok());
  ASSERT_TRUE(mgr.GetSimulationPeriodicStatus("manual", &status).ok());
  EXPECT_FALSE(status.enabled());
  EXPECT_EQ(status.last_sent_ms(), 0);
}

// 验证主站角色、缺失连接及空输出拒绝，不创建后台上报任务。
TEST_F(IEC104ManualSimulationTest, PeriodicReportRejectsMasterAndMissingLink) {
  IEC104Proto::SimulationPeriodicStatus status;
  IEC104Proto::SimulationPeriodicReportRequest config;
  config.set_conn_name("missing");
  config.set_interval_seconds(5);
  EXPECT_EQ(mgr.SetSimulationPeriodicReport(config, &status).error_code(), grpc::StatusCode::NOT_FOUND);
  EXPECT_EQ(mgr.GetSimulationPeriodicStatus("missing", &status).error_code(), grpc::StatusCode::NOT_FOUND);
  config.set_conn_name("manual");
  mgr.linksByName_.at("manual").config.set_station_role(IEC104Proto::STATION_ROLE_MASTER);
  EXPECT_EQ(mgr.SetSimulationPeriodicReport(config, &status).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(mgr.GetSimulationPeriodicStatus("manual", nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证停止模块的周期功能会关闭计划，重新启用不继承旧定时线程。
TEST_F(IEC104ManualSimulationTest, PeriodicModuleStopResetsEnabledState) {
  AddFloat(11.0);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  IEC104Proto::SimulationPeriodicReportRequest config;
  config.set_conn_name("manual");
  config.set_enabled(true);
  config.set_interval_seconds(1);
  IEC104Proto::SimulationPeriodicStatus status;
  ASSERT_TRUE(mgr.SetSimulationPeriodicReport(config, &status).ok());
  mgr.StopSimulationPeriodicReports();
  ASSERT_TRUE(mgr.GetSimulationPeriodicStatus("manual", &status).ok());
  EXPECT_FALSE(status.enabled());
  ASSERT_TRUE(mgr.SetSimulationPeriodicReport(config, &status).ok());
  EXPECT_TRUE(status.enabled());
}

// 验证快照替换与停止链路均保留周期配置和计划，下一周期读取替换后的值。
TEST_F(IEC104ManualSimulationTest, PeriodicSnapshotReplacementAndLinkStopPreserveSchedule) {
  AddFloat(11.0);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  const auto start = IEC104::detail::SimulationPeriodicSchedule::Clock::time_point{};
  auto &link = mgr.linksByName_.at("manual");
  link.simulationPeriodic.Configure(true, 5, start);
  request.mutable_points(0)->set_double_value(21.0);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  ASSERT_TRUE(mgr.StopLink("manual").ok());
  IEC104Proto::SimulationPeriodicStatus status;
  ASSERT_TRUE(mgr.GetSimulationPeriodicStatus("manual", &status).ok());
  EXPECT_TRUE(status.enabled());
  EXPECT_FALSE(status.running());
  EXPECT_TRUE(link.simulationPeriodic.ConsumeDue(start + std::chrono::seconds(5), true));
  EXPECT_DOUBLE_EQ(link.simulationValues.at("float-tag").double_value(), 21.0);
  EXPECT_EQ(status.last_sent_ms(), 0);
}

// 验证点表替换清空模拟快照时关闭周期上报，避免继续发送失效点。
TEST_F(IEC104ManualSimulationTest, PointTableReplacementDisablesPeriodicReport) {
  AddFloat(11.0);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  auto &link = mgr.linksByName_.at("manual");
  link.simulationPeriodic.Configure(true, 5, IEC104::detail::SimulationPeriodicSchedule::Clock::time_point{});
  IEC104Proto::UpsertPointTableRequest points;
  points.set_conn_name("manual");
  points.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
  IEC104Proto::SimulationPeriodicStatus status;
  ASSERT_TRUE(mgr.GetSimulationPeriodicStatus("manual", &status).ok());
  EXPECT_FALSE(status.enabled());
  EXPECT_FALSE(status.running());
  EXPECT_TRUE(link.simulationValues.empty());
}

// 验证：无需批量生成或运行链路即可直接设置单点，零值存在性保留且其他点不被模拟。
TEST_F(IEC104ManualSimulationTest, SetsOnePointWithoutPreviousSnapshot) {
  AddFloat(0);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  ASSERT_EQ(response.points_size(), 1);
  EXPECT_EQ(response.conn_name(), "manual");
  EXPECT_EQ(response.points(0).tag(), "float-tag");
  EXPECT_TRUE(response.points(0).has_double_value());
  EXPECT_DOUBLE_EQ(response.points(0).double_value(), 0);
  EXPECT_FALSE(response.points(0).has_bool_value());
  EXPECT_TRUE(mgr.isSimulationValueActive("manual", "float-tag"));
  EXPECT_FALSE(mgr.isSimulationValueActive("manual", "float-tag-2"));
  EXPECT_FALSE(mgr.isSimulationValueActive("manual", "single-tag"));
  EXPECT_TRUE(mgr.linksByName_.at("manual").lastReportedSingleByTag.empty());
}

// 验证：混合遥测和遥信按 IOA 排序，false 不被当成缺值，品质和统一时标仅由后端赋值。
TEST_F(IEC104ManualSimulationTest, KeepsMixedValuesAndAssignsServerMetadata) {
  auto *single = AddSingle(false);
  single->set_quality(0x80);
  single->set_ts_ms(-123);
  auto *floating = AddFloat(11);
  floating->set_quality(0x40);
  floating->set_ts_ms(456);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  ASSERT_EQ(response.points_size(), 2);
  EXPECT_EQ(response.points(0).tag(), "float-tag");
  EXPECT_DOUBLE_EQ(response.points(0).double_value(), 11);
  EXPECT_EQ(response.points(1).tag(), "single-tag");
  EXPECT_TRUE(response.points(1).has_bool_value());
  EXPECT_FALSE(response.points(1).bool_value());
  EXPECT_FALSE(response.points(1).has_double_value());
  EXPECT_EQ(response.points(0).quality(), 0);
  EXPECT_EQ(response.points(1).quality(), 0);
  EXPECT_GT(response.points(0).ts_ms(), 0);
  EXPECT_EQ(response.points(0).ts_ms(), response.points(1).ts_ms());
  IEC104Proto::SimulationSnapshot loaded;
  ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded).ok());
  EXPECT_EQ(loaded.SerializeAsString(), response.SerializeAsString());
}

// 验证历史事件按页返回当前点表标签，已删除地址显式返回空串，历史事件保持原值。
TEST_F(IEC104ManualSimulationTest, SoeQueriesResolveOnlyCurrentPageTags) {
  ScopedSimulationTempDir dir;
  mgr.soeStore_ = std::make_unique<IEC104::IEC104SoeStore>(dir.path() / "events.db");
  ASSERT_TRUE(mgr.soeStore_->Append("manual", 999, false, 1704067200000, 0).ok());
  ASSERT_TRUE(mgr.soeStore_->Append("manual", 200, true, 1704067200001, 0).ok());
  IEC104Proto::QuerySoeRequest query;
  query.set_conn_name("manual");
  query.set_page_size(1);
  IEC104Proto::QuerySoeResponse page;
  ASSERT_TRUE(mgr.QuerySoe(query, &page).ok());
  ASSERT_EQ(page.events_size(), 1);
  EXPECT_EQ(page.events(0).point_tag(), "single-tag");
  const auto sequence = page.events(0).event_sequence();
  ASSERT_TRUE(page.has_next_event_sequence());
  query.set_before_event_sequence(page.next_event_sequence());
  ASSERT_TRUE(mgr.QuerySoe(query, &page).ok());
  ASSERT_EQ(page.events_size(), 1);
  EXPECT_TRUE(page.events(0).has_point_tag());
  EXPECT_TRUE(page.events(0).point_tag().empty());
  query.clear_before_event_sequence();
  mgr.linksByName_.at("manual").pointTable = PointTable{};
  ASSERT_TRUE(mgr.QuerySoe(query, &page).ok());
  ASSERT_EQ(page.events_size(), 1);
  EXPECT_EQ(page.events(0).event_sequence(), sequence);
  EXPECT_TRUE(page.events(0).state());
  EXPECT_TRUE(page.events(0).has_point_tag());
  EXPECT_TRUE(page.events(0).point_tag().empty());
}

// 验证空选择只读总数，按标签查询去重保留显式零和假值，不会影响既有模拟快照。
TEST_F(IEC104ManualSimulationTest, ReadsSelectedTagsWithoutReplacingSnapshot) {
  AddFloat(0);
  AddSingle(false);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  IEC104Proto::SimulationSelection selection;
  IEC104Proto::SimulationSnapshot loaded;
  ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded, &selection).ok());
  ASSERT_TRUE(loaded.has_total());
  EXPECT_EQ(loaded.total(), 2u);
  EXPECT_TRUE(loaded.points().empty());
  selection.add_tags("single-tag");
  selection.add_tags("不存在");
  selection.add_tags("single-tag");
  ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded, &selection).ok());
  EXPECT_EQ(loaded.total(), 2u);
  ASSERT_EQ(loaded.points_size(), 1);
  EXPECT_TRUE(loaded.points(0).has_bool_value());
  EXPECT_FALSE(loaded.points(0).bool_value());
  selection.add_tags("float-tag");
  ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded, &selection).ok());
  ASSERT_EQ(loaded.points_size(), 2);
  EXPECT_TRUE(loaded.points(1).has_double_value());
  EXPECT_DOUBLE_EQ(loaded.points(1).double_value(), 0);
  selection.add_tags("");
  EXPECT_EQ(mgr.GetSimulationSnapshot("manual", &loaded, &selection).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  selection.clear_tags();
  for (int n = 0; n < 1001; ++n) selection.add_tags("single-tag");
  EXPECT_EQ(mgr.GetSimulationSnapshot("manual", &loaded, &selection).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded).ok());
  EXPECT_EQ(loaded.SerializeAsString(), response.SerializeAsString());
}

// 验证：保存完整替换旧快照，取消选中的点恢复真实总召与订阅路径，清除仍可移除手动模拟。
TEST_F(IEC104ManualSimulationTest, ReplacesSnapshotAndRestoresUnselectedPoint) {
  auto stub = MakeStub(&state);
  mgr.setDataCenterStub(stub);
  EXPECT_CALL(*stub, GetLatest(::testing::_, ::testing::_, ::testing::_))
      .WillOnce(::testing::Invoke([&](grpc::ClientContext *, const DataCenterProto::GetLatestRequest &latest,
                                     DataCenterProto::GetLatestResponse *out) {
        EXPECT_EQ(latest.conn_id(), 7);
        EXPECT_THAT(latest.tags(), ::testing::UnorderedElementsAre(
            "float-tag", "float-tag-2", "remote-adjust-tag", "remote-control-tag", "double-control-tag"));
        return state.GetLatest(latest, out);
      }));
  AddFloat(11);
  AddSingle(true);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  request.clear_points();
  AddSingle(false);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  ASSERT_EQ(response.points_size(), 1);
  EXPECT_FALSE(mgr.isSimulationValueActive("manual", "float-tag"));
  EXPECT_TRUE(mgr.isSimulationValueActive("manual", "single-tag"));

  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(7);
  publish.set_tag("float-tag");
  publish.mutable_value()->set_double_value(21);
  publish.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state.Publish(publish).ok());
  const auto snapshot = mgr.buildInterrogationSnapshot("manual");
  ASSERT_EQ(snapshot.size(), 2);
  EXPECT_EQ(snapshot[0].ioa, 100);
  EXPECT_DOUBLE_EQ(snapshot[0].doubleValue, 10);
  EXPECT_EQ(snapshot[1].ioa, 200);
  EXPECT_FALSE(snapshot[1].boolValue);
  ASSERT_TRUE(mgr.ClearSimulationValues("manual").ok());
  EXPECT_FALSE(mgr.isSimulationValueActive("manual", "single-tag"));
}

// 验证：未知/重复点、类型不符、缺失/多余字段、非有限值及短浮点溢出均原子失败，保留旧快照。
TEST_F(IEC104ManualSimulationTest, RejectsInvalidPointsAtomically) {
  AddSingle(true);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  const auto previous = response.SerializeAsString();
  std::vector<IEC104Proto::SetSimulationValuesRequest> invalidRequests;
  const auto addInvalid = [&](const IEC104Proto::SimulationPoint &point) {
    auto invalid = request;
    *invalid.add_points() = point;
    invalidRequests.push_back(std::move(invalid));
  };
  IEC104Proto::SimulationPoint point;
  point.set_tag("unknown");
  point.set_type(IEC104Proto::POINT_TYPE_FLOAT);
  point.set_double_value(1);
  addInvalid(point);
  point = request.points(0);
  addInvalid(point);
  point.set_tag("float-tag");
  addInvalid(point);
  point.set_type(IEC104Proto::POINT_TYPE_FLOAT);
  point.clear_bool_value();
  addInvalid(point);
  point.set_double_value(1);
  point.set_bool_value(false);
  addInvalid(point);
  point.clear_bool_value();
  for (double value : {std::numeric_limits<double>::quiet_NaN(), std::numeric_limits<double>::infinity(),
                       -std::numeric_limits<double>::infinity(), std::numeric_limits<double>::max(),
                       static_cast<double>(std::numeric_limits<float>::max()) * 4}) {
    point.set_double_value(value);
    addInvalid(point);
  }
  point.set_tag("single-tag");
  point.set_type(IEC104Proto::POINT_TYPE_SINGLE);
  point.clear_double_value();
  request.clear_points();
  addInvalid(point);
  point.set_double_value(0);
  addInvalid(point);
  point.set_bool_value(false);
  addInvalid(point);
  invalidRequests.push_back(request);

  for (const auto &invalid : invalidRequests) {
    SCOPED_TRACE(invalid.DebugString());
    EXPECT_EQ(mgr.SetSimulationValues(invalid, &response).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
    IEC104Proto::SimulationSnapshot loaded;
    ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded).ok());
    EXPECT_EQ(loaded.SerializeAsString(), previous);
  }
}

// 验证：持久化固定上报点与非遥测/遥信业务点不能手动模拟，原快照和点表配置均保持不变。
TEST_F(IEC104ManualSimulationTest, RejectsFixedAndOtherBusinessPointsWithoutChangingConfig) {
  AddSingle(false);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  const auto previous = response.SerializeAsString();
  auto &table = mgr.linksByName_.at("manual").pointTable;
  IEC104Proto::PointTable configured;
  table.ToProto("manual", &configured);
  for (auto &point : *configured.mutable_points()) {
    if (point.tag() == "float-tag") {
      point.set_fixed_value_enabled(true);
      point.set_fixed_value(10);
    }
  }
  auto *unclassified = configured.add_points();
  unclassified->set_tag("unclassified");
  unclassified->set_ioa(0x700000);
  unclassified->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  auto *parameter = configured.add_points();
  parameter->set_tag("parameter");
  parameter->set_ioa(0xA000);
  parameter->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  parameter->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_PARAMETER);
  auto *mismatched = configured.add_points();
  mismatched->set_tag("mismatched-business");
  mismatched->set_ioa(0x700001);
  mismatched->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  mismatched->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  ASSERT_TRUE(table.Upsert(configured.points(), true).ok());
  table.ToProto("manual", &configured);
  const auto previousConfig = configured.SerializeAsString();
  for (const auto &tag : {"float-tag", "remote-adjust-tag", "remote-control-tag", "unclassified", "parameter", "mismatched-business"}) {
    SCOPED_TRACE(tag);
    request.clear_points();
    auto *point = request.add_points();
    point->set_tag(tag);
    point->set_type(table.FindByTag(tag)->type);
    if (point->type() == IEC104Proto::POINT_TYPE_SINGLE) {
      point->set_bool_value(false);
    } else {
      point->set_double_value(0);
    }
    EXPECT_EQ(mgr.SetSimulationValues(request, &response).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    IEC104Proto::SimulationSnapshot loaded;
    ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded).ok());
    EXPECT_EQ(loaded.SerializeAsString(), previous);
    table.ToProto("manual", &configured);
    EXPECT_EQ(configured.SerializeAsString(), previousConfig);
  }
}

// 验证：输入超过短浮点范围，即使按点表换算后可编码，也拒绝保存并保留旧快照。
TEST_F(IEC104ManualSimulationTest, RejectsOutOfRangeWireValueBeforeReplacingSnapshot) {
  AddSingle(false);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  const auto previous = response.SerializeAsString();
  auto &table = mgr.linksByName_.at("manual").pointTable;
  IEC104Proto::PointTable configured;
  table.ToProto("manual", &configured);
  for (auto &point : *configured.mutable_points()) {
    if (point.tag() == "float-tag") {
      point.set_scale_decimal("100");
      point.set_offset_decimal("0");
    }
  }
  ASSERT_TRUE(table.Upsert(configured.points(), true).ok());
  request.clear_points();
  AddFloat(1e39);
  EXPECT_EQ(mgr.SetSimulationValues(request, &response).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  IEC104Proto::SimulationSnapshot loaded;
  ASSERT_TRUE(mgr.GetSimulationSnapshot("manual", &loaded).ok());
  EXPECT_EQ(loaded.SerializeAsString(), previous);
}

// 验证：模拟值保存和总召不依赖倍率偏移，包含短浮点上界和零倍率配置。
TEST_F(IEC104ManualSimulationTest, AcceptsWireValuesRegardlessOfScaleAndOffset) {
  auto &table = mgr.linksByName_.at("manual").pointTable;
  IEC104Proto::PointTable configured;
  table.ToProto("manual", &configured);
  for (auto &point : *configured.mutable_points()) {
    if (point.tag() == "float-tag") {
      point.set_scale_decimal("0.00000000000000000001");
      point.set_offset_decimal("0");
    } else if (point.tag() == "float-tag-2") {
      point.set_scale_decimal("0");
      point.set_offset_decimal("1");
    }
  }
  ASSERT_TRUE(table.Upsert(configured.points(), true).ok());
  const double maxShortFloat = std::numeric_limits<float>::max();
  AddFloat(maxShortFloat);
  auto *second = request.add_points();
  second->set_tag("float-tag-2");
  second->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  second->set_double_value(11);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  ASSERT_EQ(response.points_size(), 2);
  EXPECT_DOUBLE_EQ(response.points(0).double_value(), maxShortFloat);
  const auto snapshot = mgr.buildInterrogationSnapshot("manual", {"float-tag", "float-tag-2"});
  ASSERT_EQ(snapshot.size(), 2);
  EXPECT_DOUBLE_EQ(snapshot[0].doubleValue, maxShortFloat);
  EXPECT_DOUBLE_EQ(snapshot[1].doubleValue, 11);
}

// 验证：手动接口拒绝未知链路、空链路名、空响应、主站和无点表，链路停止状态不妨碍保存。
TEST_F(IEC104ManualSimulationTest, ValidatesConnectionAndStationPreconditions) {
  AddFloat(11);
  EXPECT_EQ(mgr.SetSimulationValues(request, nullptr).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  request.set_conn_name("");
  EXPECT_EQ(mgr.SetSimulationValues(request, &response).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  request.set_conn_name("unknown");
  EXPECT_EQ(mgr.SetSimulationValues(request, &response).error_code(), grpc::StatusCode::NOT_FOUND);
  request.set_conn_name("manual");
  auto &runtime = mgr.linksByName_.at("manual");
  runtime.config.set_station_role(IEC104Proto::STATION_ROLE_MASTER);
  EXPECT_EQ(mgr.SetSimulationValues(request, &response).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  runtime.config.set_station_role(IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = PointTable{};
  EXPECT_EQ(mgr.SetSimulationValues(request, &response).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：固定值直接使用报文数值及有效品质、当前时标，不参与倍率或偏移换算。
TEST(IEC104FixedValueTest, BuildsWireValueAndSingleSoeBaseline) {
  auto table = MakePointTable();
  auto point = table.FindByTag("float-tag").value();
  point.fixedValueEnabled = true;
  point.fixedValue = 10;
  auto value = IEC104::detail::MakeFixedPointValue(point, 1234);
  ASSERT_TRUE(value.has_value());
  EXPECT_EQ(value->doubleValue, 10);
  EXPECT_EQ(value->quality, 0);
  EXPECT_EQ(value->tsMs, 1234);
  point = table.FindByTag("single-tag").value();
  point.fixedValueEnabled = true;
  point.fixedValue = 0;
  value = IEC104::detail::MakeFixedPointValue(point, 1234);
  ASSERT_TRUE(value.has_value());
  EXPECT_FALSE(value->boolValue);
  EXPECT_FALSE(IEC104::detail::SinglePointChanged(value->boolValue,
      IEC104::detail::LastReportedSinglePoint{false, DataCenterProto::QUALITY_GOOD}));
  point.fixedValueEnabled = false;
  EXPECT_FALSE(IEC104::detail::MakeFixedPointValue(point, 1234).has_value());
}

// 验证：总召在快照失败和模拟覆盖尝试下仍保留固定零值，清除模拟不清除设置。
TEST(IEC104LinkManagerHelperTest, FixedZeroSurvivesMissingSnapshotAndSimulationClear) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("fixed", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  IEC104Proto::PointTable configured;
  runtime.pointTable.ToProto("fixed", &configured);
  configured.mutable_points(1)->set_fixed_value_enabled(true);
  configured.mutable_points(1)->set_fixed_value(0);
  ASSERT_EQ(configured.points(1).tag(), "float-tag");
  ASSERT_TRUE(runtime.pointTable.Upsert(configured.points(), true).ok());
  IEC104Proto::SimulationPoint sim;
  sim.set_double_value(99);
  runtime.simulationValues["float-tag"] = sim;
  mgr.linksByName_.emplace("fixed", std::move(runtime));
  state.FailGetLatestForConn(7);
  auto snapshot = mgr.buildInterrogationSnapshot("fixed");
  ASSERT_EQ(snapshot.size(), 1);
  EXPECT_EQ(snapshot.front().doubleValue, 0);
  EXPECT_EQ(snapshot.front().quality, 0);
  EXPECT_GT(snapshot.front().tsMs, 0);
  ASSERT_TRUE(mgr.ClearSimulationValues("fixed").ok());
  snapshot = mgr.buildInterrogationSnapshot("fixed");
  ASSERT_EQ(snapshot.size(), 1);
  EXPECT_EQ(snapshot.front().doubleValue, 0);
}

// 验证：激活快照仅发送固定点及解除固定的受影响点，恢复真实品质、时标和换算。
TEST(IEC104LinkManagerHelperTest, ActivationSnapshotRestoresReleasedValue) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("fixed", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.fixedRefreshTags.insert("float-tag");
  mgr.linksByName_.emplace("fixed", std::move(runtime));
  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(7);
  publish.set_tag("float-tag");
  publish.mutable_value()->set_double_value(21);
  publish.set_quality(DataCenterProto::QUALITY_BAD);
  publish.set_ts_ms(4321);
  ASSERT_TRUE(state.Publish(publish).ok());
  auto snapshot = mgr.buildActivationSnapshot("fixed");
  ASSERT_EQ(snapshot.size(), 1);
  EXPECT_EQ(snapshot.front().doubleValue, 10);
  EXPECT_EQ(snapshot.front().quality, 0x80);
  EXPECT_EQ(snapshot.front().tsMs, 4321);
}

// 验证：总召固定为十时忽略倍率偏移，非固定点仍按原工程量参数换算；模拟生成排除固定点。
TEST(IEC104LinkManagerHelperTest, FixedTenKeepsUnrelatedConversionAndIsExcludedFromSimulation) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("fixed-ten", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  IEC104Proto::PointTable configured;
  runtime.pointTable.ToProto("fixed-ten", &configured);
  for (auto& point : *configured.mutable_points()) {
    if (point.tag() == "float-tag") {
      point.set_fixed_value_enabled(true);
      point.set_fixed_value(10);
    } else if (point.tag() == "float-tag-2") {
      point.set_scale_decimal("2");
      point.set_offset_decimal("1");
    }
  }
  ASSERT_TRUE(runtime.pointTable.Upsert(configured.points(), true).ok());
  mgr.linksByName_.emplace("fixed-ten", std::move(runtime));
  for (const auto& tag : {"float-tag", "float-tag-2"}) {
    DataCenterProto::PublishRequest publish;
    publish.set_conn_id(7);
    publish.set_tag(tag);
    publish.mutable_value()->set_double_value(std::string(tag) == "float-tag" ? 99 : 41);
    publish.set_quality(DataCenterProto::QUALITY_BAD);
    ASSERT_TRUE(state.Publish(publish).ok());
  }
  const auto snapshot = mgr.buildInterrogationSnapshot("fixed-ten");
  ASSERT_EQ(snapshot.size(), 2);
  EXPECT_EQ(snapshot[0].doubleValue, 10);
  EXPECT_EQ(snapshot[0].quality, 0);
  EXPECT_EQ(snapshot[1].doubleValue, 20);
  EXPECT_EQ(snapshot[1].quality, 0x80);
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("fixed-ten");
  IEC104Proto::SimulationSnapshot generated;
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  EXPECT_EQ(FindSimulationPoint(generated, "float-tag"), nullptr);
  EXPECT_NE(FindSimulationPoint(generated, "float-tag-2"), nullptr);
}

// 验证：全部固定的激活与总召无需调用 DataCenter，固定零值在数据服务不可用时直接发送。
TEST(IEC104LinkManagerHelperTest, AllFixedSnapshotsNeverQueryDataCenter) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("fixed-only", IEC104Proto::STATION_ROLE_SLAVE);
  IEC104Proto::PointTable table;
  auto* point = table.add_points();
  point->set_tag("fixed");
  point->set_ioa(1);
  point->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  point->set_fixed_value_enabled(true);
  ASSERT_TRUE(runtime.pointTable.Upsert(table.points(), true).ok());
  mgr.linksByName_.emplace("fixed-only", std::move(runtime));
  EXPECT_CALL(*stub, GetLatest(::testing::_, ::testing::_, ::testing::_)).Times(0);
  const auto activation = mgr.buildActivationSnapshot("fixed-only");
  const auto interrogation = mgr.buildInterrogationSnapshot("fixed-only");
  ASSERT_EQ(activation.size(), 1);
  ASSERT_EQ(interrogation.size(), 1);
  EXPECT_FALSE(activation.front().boolValue);
  EXPECT_FALSE(interrogation.front().boolValue);
  EXPECT_EQ(mgr.lastReportedSinglePoint("fixed-only", "fixed")->quality, DataCenterProto::QUALITY_GOOD);
}

// 验证：解除固定的查询带有期限，查询期间更新的遥信基线不会被旧快照倒退。
TEST(IEC104LinkManagerHelperTest, ActivationDoesNotRollbackLiveSingleBaseline) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("released", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.fixedRefreshTags.insert("single-tag");
  mgr.linksByName_.emplace("released", std::move(runtime));
  EXPECT_CALL(*stub, GetLatest(::testing::_, ::testing::_, ::testing::_))
      .WillOnce(::testing::Invoke([&](grpc::ClientContext* context,
                                     const DataCenterProto::GetLatestRequest& request,
                                     DataCenterProto::GetLatestResponse* response) {
        EXPECT_LT(context->deadline(), std::chrono::system_clock::now() + std::chrono::seconds(2));
        EXPECT_EQ(request.tags_size(), 1);
        EXPECT_EQ(request.tags(0), "single-tag");
        mgr.rememberReportedSinglePoint("released", "single-tag", true, DataCenterProto::QUALITY_GOOD);
        auto* update = response->add_updates();
        update->set_dst_tag("single-tag");
        update->mutable_value()->set_bool_value(false);
        update->set_quality(DataCenterProto::QUALITY_GOOD);
        return grpc::Status::OK;
      }));
  EXPECT_TRUE(mgr.buildActivationSnapshot("released").empty());
  const auto baseline = mgr.lastReportedSinglePoint("released", "single-tag");
  ASSERT_TRUE(baseline.has_value());
  EXPECT_TRUE(baseline->value);
}

// 验证：恢复快照查询期间即使遥信数值和摘要不变，实时品质位变化仍阻止旧快照倒退。
TEST(IEC104LinkManagerHelperTest, ActivationDoesNotRollbackLiveWireQuality) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("released-quality", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.fixedRefreshTags.insert("single-tag");
  runtime.lastReportedSingleByTag["single-tag"] = {
      true, DataCenterProto::QUALITY_UNCERTAIN, 0x40};
  mgr.linksByName_.emplace("released-quality", std::move(runtime));
  EXPECT_CALL(*stub, GetLatest(::testing::_, ::testing::_, ::testing::_))
      .WillOnce(::testing::Invoke([&](grpc::ClientContext*,
                                     const DataCenterProto::GetLatestRequest&,
                                     DataCenterProto::GetLatestResponse* response) {
        mgr.rememberReportedSinglePoint(
            "released-quality", "single-tag", true, DataCenterProto::QUALITY_UNCERTAIN, 0x20);
        auto* update = response->add_updates();
        update->set_dst_tag("single-tag");
        update->mutable_value()->set_bool_value(true);
        update->set_quality(DataCenterProto::QUALITY_UNCERTAIN);
        update->set_quality_flags(0x40);
        return grpc::Status::OK;
      }));
  EXPECT_TRUE(mgr.buildActivationSnapshot("released-quality").empty());
  const auto baseline = mgr.lastReportedSinglePoint("released-quality", "single-tag");
  ASSERT_TRUE(baseline.has_value());
  EXPECT_EQ(baseline->wireQuality, 0x20);
}

// 验证：重连时已有但未被实时订阅推进的遥信基线不阻止主动恢复最新真实快照。
TEST(IEC104LinkManagerHelperTest, ActivationRestoresLatestSingleWithUnchangedExistingBaseline) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("released", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.fixedRefreshTags.insert("single-tag");
  runtime.lastReportedSingleByTag["single-tag"] = {true, DataCenterProto::QUALITY_GOOD};
  mgr.linksByName_.emplace("released", std::move(runtime));
  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(7);
  publish.set_tag("single-tag");
  publish.mutable_value()->set_bool_value(false);
  publish.set_quality(DataCenterProto::QUALITY_BAD);
  publish.set_quality_flags(0xC0);
  publish.set_ts_ms(4321);
  ASSERT_TRUE(state.Publish(publish).ok());
  const auto snapshot = mgr.buildActivationSnapshot("released");
  ASSERT_EQ(snapshot.size(), 1);
  EXPECT_FALSE(snapshot.front().boolValue);
  EXPECT_EQ(snapshot.front().quality, 0xC0);
  EXPECT_EQ(snapshot.front().tsMs, 4321);
  const auto baseline = mgr.lastReportedSinglePoint("released", "single-tag");
  ASSERT_TRUE(baseline.has_value());
  EXPECT_FALSE(baseline->value);
  EXPECT_EQ(baseline->quality, DataCenterProto::QUALITY_BAD);
  EXPECT_EQ(baseline->wireQuality, 0xC0);
}

// 验证：解除固定并更换标签仍按同一 IOA 主动恢复，转为非上报业务后清除恢复标记。
TEST(IEC104LinkManagerHelperTest, FixedReleaseRenameTracksIoaAndExcludesCommands) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("fixed", IEC104Proto::STATION_ROLE_SLAVE);
  IEC104Proto::UpsertPointTableRequest request;
  request.set_conn_name("fixed");
  request.set_replace(true);
  auto* point = request.add_points();
  point->set_tag("old");
  point->set_ioa(0x4001);
  point->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  point->set_fixed_value_enabled(true);
  point->set_fixed_value(10);
  ASSERT_TRUE(runtime.pointTable.Upsert(request.points(), true).ok());
  mgr.linksByName_.emplace("fixed", std::move(runtime));
  point->set_tag("renamed");
  point->set_fixed_value_enabled(false);
  ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
  EXPECT_TRUE(mgr.linksByName_.at("fixed").fixedRefreshTags.contains("renamed"));
  point->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST);
  ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
  EXPECT_TRUE(mgr.linksByName_.at("fixed").fixedRefreshTags.empty());
}

// 验证：固定配置落盘失败时恢复旧点表、恢复标记及模拟缓存，不留下仅内存生效的固定值。
TEST(IEC104LinkManagerHelperTest, FailedPersistenceKeepsOldFixedConfiguration) {
  FakeDataCenterState state;
  // 已存在目录不是合法数据库文件，确定性触发 SQLite 打开失败，不依赖权限设置。
  LinkManager mgr("IEC104", std::filesystem::temp_directory_path());
  mgr.setDataCenterStub(MakeStub(&state));
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("fixed", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTableConfigured = true;
  runtime.fixedRefreshTags.insert("preserved");
  runtime.simulationValues["preserved"].set_double_value(3);
  IEC104Proto::UpsertPointTableRequest request;
  request.set_conn_name("fixed");
  request.set_replace(true);
  auto* point = request.add_points();
  point->set_tag("fixed");
  point->set_ioa(0x4001);
  point->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  point->set_fixed_value_enabled(true);
  point->set_fixed_value(10);
  ASSERT_TRUE(runtime.pointTable.Upsert(request.points(), true).ok());
  mgr.linksByName_.emplace("fixed", std::move(runtime));
  point->set_fixed_value(20);
  EXPECT_FALSE(mgr.UpsertPointTable(request).ok());
  const auto& unchanged = mgr.linksByName_.at("fixed");
  EXPECT_EQ(unchanged.pointTable.FindByTag("fixed")->fixedValue, 10);
  EXPECT_TRUE(unchanged.fixedRefreshTags.contains("preserved"));
  EXPECT_FALSE(unchanged.fixedRefreshTags.contains("fixed"));
  EXPECT_TRUE(unchanged.simulationValues.contains("preserved"));
}

// 验证：遥测数值未越过死区时，品质或时标变化仍会触发上报。
TEST(IEC104ReportPolicyTest, QualityOrTimestampChangeBypassesDeadband) {
  const IEC104::detail::LastReportedTelemetry last{
      .value = mskdsp::numeric::Decimal20::Parse("10").value(),
      .quality = DataCenterProto::QUALITY_GOOD,
      .tsMs = 100,
  };

  EXPECT_FALSE(IEC104::detail::ShouldReportTelemetry(10.1, 1.0, DataCenterProto::QUALITY_GOOD, 100, last));
  EXPECT_TRUE(IEC104::detail::ShouldReportTelemetry(10.1, 1.0, DataCenterProto::QUALITY_UNCERTAIN, 100, last));
  EXPECT_TRUE(IEC104::detail::ShouldReportTelemetry(10.1, 1.0, DataCenterProto::QUALITY_GOOD, 101, last));
  EXPECT_TRUE(IEC104::detail::ShouldReportTelemetry(11.0, 1.0, DataCenterProto::QUALITY_GOOD, 100, last));
}

// 验证：Decimal20 遥测值精确达到死区边界时会触发上报。
TEST(IEC104ReportPolicyTest, DecimalValueAtDeadbandBoundaryReports) {
  const IEC104::detail::LastReportedTelemetry last{
      .value = mskdsp::numeric::Decimal20::Parse(
                   "0.10000000000000000001")
                   .value(),
      .quality = DataCenterProto::QUALITY_GOOD,
      .tsMs = 100,
  };
  const auto current = mskdsp::numeric::Decimal20::Parse(
                           "0.30000000000000000001")
                           .value();
  const auto deadband = mskdsp::numeric::Decimal20::Parse("0.2").value();

  EXPECT_TRUE(IEC104::detail::ShouldReportTelemetry(
      current, deadband, DataCenterProto::QUALITY_GOOD, 100, last));
}

// 验证：遥测值及时标相同，实际品质位变化仍绕过死区，同品质时继续按死区过滤。
TEST(IEC104ReportPolicyTest, TelemetryWireQualityChangeBypassesDeadband) {
  const IEC104::detail::LastReportedTelemetry last{
      .value = mskdsp::numeric::Decimal20::Parse("100").value(),
      .quality = DataCenterProto::QUALITY_UNCERTAIN,
      .tsMs = 1000,
      .wireQuality = 0x40,
  };
  EXPECT_TRUE(IEC104::detail::ShouldReportTelemetry(
      100.0, 1.0, DataCenterProto::QUALITY_UNCERTAIN, 1000, last, 0x20));
  EXPECT_FALSE(IEC104::detail::ShouldReportTelemetry(
      100.0, 1.0, DataCenterProto::QUALITY_UNCERTAIN, 1000, last, 0x40));
  EXPECT_TRUE(IEC104::detail::ShouldReportTelemetry(
      100.0, 1.0, DataCenterProto::QUALITY_GOOD, 1000, last, 0));
}

// 验证：IEC104 链路启动后，遥信首条更新仅建立分合基线。
TEST(IEC104ReportPolicyTest, SinglePointFirstUpdateDoesNotReport) {
  EXPECT_FALSE(IEC104::detail::SinglePointChanged(false, std::nullopt));
  EXPECT_FALSE(IEC104::detail::SinglePointChanged(true, std::nullopt));
}

// 验证：分合状态不变时，两种历史品质的遥信均不判为变位。
TEST(IEC104ReportPolicyTest, SinglePointUnchangedStateIsFiltered) {
  const IEC104::detail::LastReportedSinglePoint lastOff{
      .value = false,
      .quality = DataCenterProto::QUALITY_GOOD,
  };
  const IEC104::detail::LastReportedSinglePoint lastOn{
      .value = true,
      .quality = DataCenterProto::QUALITY_BAD,
  };

  EXPECT_FALSE(IEC104::detail::SinglePointChanged(false, lastOff));
  EXPECT_FALSE(IEC104::detail::SinglePointChanged(true, lastOn));
}

// 验证：遥信分转合与合转分都判为变位。
TEST(IEC104ReportPolicyTest, SinglePointStateChangeReports) {
  const IEC104::detail::LastReportedSinglePoint lastOff{
      .value = false,
      .quality = DataCenterProto::QUALITY_GOOD,
  };
  const IEC104::detail::LastReportedSinglePoint lastOn{
      .value = true,
      .quality = DataCenterProto::QUALITY_GOOD,
  };

  EXPECT_TRUE(IEC104::detail::SinglePointChanged(true, lastOff));
  EXPECT_TRUE(IEC104::detail::SinglePointChanged(false, lastOn));
}

// 验证：validateLinkConfig 对缺失/非法字段返回错误。
TEST(IEC104LinkManagerHelperTest, ValidateLinkConfigRejectsInvalidFields) {
  IEC104Proto::LinkConfig config;
  auto st = LinkManager::validateLinkConfig(config);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  config.set_conn_name("conn");
  st = LinkManager::validateLinkConfig(config);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  config.set_role(IEC104Proto::ROLE_CLIENT);
  st = LinkManager::validateLinkConfig(config);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  config.mutable_remote()->set_ip("127.0.0.1");
  config.mutable_remote()->set_port(0);
  st = LinkManager::validateLinkConfig(config);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  config.mutable_remote()->set_port(2404);
  config.set_ca(70000);
  st = LinkManager::validateLinkConfig(config);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：ROLE_SERVER 配置白名单主站 IP 时必须使用合法 IP 地址。
TEST(IEC104LinkManagerHelperTest, ValidateServerClientIpWhitelist) {
  IEC104Proto::LinkConfig config;
  config.set_conn_name("server");
  config.set_role(IEC104Proto::ROLE_SERVER);
  config.mutable_local()->set_ip("0.0.0.0");
  config.mutable_local()->set_port(2404);

  // 未配置 remote.ip 时保持兼容，允许服务端不启用来源限制。
  auto st = LinkManager::validateLinkConfig(config);
  EXPECT_TRUE(st.ok());

  config.mutable_remote()->set_ip("192.168.1.10");
  st = LinkManager::validateLinkConfig(config);
  EXPECT_TRUE(st.ok());

  config.mutable_remote()->set_ip("not-an-ip");
  st = LinkManager::validateLinkConfig(config);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  config.mutable_remote()->set_ip("0.0.0.0");
  st = LinkManager::validateLinkConfig(config);
  EXPECT_TRUE(st.ok());

  config.mutable_remote()->set_ip("::");
  st = LinkManager::validateLinkConfig(config);
  EXPECT_TRUE(st.ok());
}

// 验证：normalizeStationRole 会根据传输角色补默认站点角色。
TEST(IEC104LinkManagerHelperTest, NormalizeStationRoleDefaults) {
  IEC104Proto::LinkConfig config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_UNSPECIFIED);
  EXPECT_EQ(LinkManager::normalizeStationRole(config), IEC104Proto::STATION_ROLE_MASTER);

  config.set_role(IEC104Proto::ROLE_SERVER);
  EXPECT_EQ(LinkManager::normalizeStationRole(config), IEC104Proto::STATION_ROLE_SLAVE);
}

// 验证：listenEndpointsConflict 在端口一致且任一通配时冲突。
TEST(IEC104LinkManagerHelperTest, ListenEndpointsConflictDetectsAny) {
  LinkManager::ListenEndpoint a{true, "0.0.0.0", 2404};
  LinkManager::ListenEndpoint b{false, "127.0.0.1", 2404};
  EXPECT_TRUE(LinkManager::listenEndpointsConflict(a, b));

  b.port = 2405;
  EXPECT_FALSE(LinkManager::listenEndpointsConflict(a, b));
}

// 验证：makeListenEndpoint 对空端口或非法 IP 返回错误。
TEST(IEC104LinkManagerHelperTest, MakeListenEndpointValidatesInput) {
  IEC104Proto::Endpoint ep;
  LinkManager::ListenEndpoint out;

  auto st = LinkManager::makeListenEndpoint(ep, &out);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);

  ep.set_port(2404);
  ep.set_ip("not-an-ip");
  st = LinkManager::makeListenEndpoint(ep, &out);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：checkSystemListenAvailable 在本地端口可用时返回 OK。
TEST(IEC104LinkManagerHelperTest, CheckSystemListenAvailableSucceeds) {
  LinkManager::ListenEndpoint ep;
  ep.any = true;
  ep.ip = "0.0.0.0";
  ep.port = 0;
  auto st = LinkManager::checkSystemListenAvailable(ep);
  EXPECT_TRUE(st.ok());
}

// 验证：handleClientPointValue 在找不到链路时返回 NOT_FOUND。
TEST(IEC104LinkManagerHelperTest, HandleClientPointValueNotFound) {
  LinkManager mgr("IEC104");
  PointValue pv;
  pv.ioa = 1;
  auto st = mgr.handleClientPointValue("missing", pv);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：handleClientPointValue 类型不匹配时忽略发布。
TEST(IEC104LinkManagerHelperTest, HandleClientPointValueIgnoresTypeMismatch) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 1;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  PointValue pv;
  pv.ioa = 100;
  pv.type = IEC104Proto::POINT_TYPE_SINGLE;
  auto st = mgr.handleClientPointValue("conn", pv);
  EXPECT_TRUE(st.ok());

  DataCenterProto::GetLatestResponse resp;
  DataCenterProto::GetLatestRequest req;
  req.set_conn_id(1);
  EXPECT_TRUE(state.GetLatest(req, &resp).ok());
  EXPECT_EQ(resp.updates_size(), 0);
}

// 验证：handleClientPointValue 死区过滤后不发布。
TEST(IEC104LinkManagerHelperTest, HandleClientPointValueDeadbandSkipsPublish) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 2;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.lastReportedByTag["float-tag"] =
      mskdsp::numeric::Decimal20::Parse("21.1").value();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  PointValue pv;
  pv.ioa = 100;
  pv.type = IEC104Proto::POINT_TYPE_FLOAT;
  pv.doubleValue = 10.0;
  auto st = mgr.handleClientPointValue("conn", pv);
  EXPECT_TRUE(st.ok());

  DataCenterProto::GetLatestResponse resp;
  DataCenterProto::GetLatestRequest req;
  req.set_conn_id(2);
  EXPECT_TRUE(state.GetLatest(req, &resp).ok());
  EXPECT_EQ(resp.updates_size(), 0);
}

// 验证：handleClientPointValue 发布浮点与单点并更新缓存。
TEST(IEC104LinkManagerHelperTest, HandleClientPointValuePublishesFloatAndSingle) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 3;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  PointValue pv;
  pv.ioa = 100;
  pv.type = IEC104Proto::POINT_TYPE_FLOAT;
  pv.doubleValue = 10.0;
  pv.quality = 0;
  auto st = mgr.handleClientPointValue("conn", pv);
  EXPECT_TRUE(st.ok());

  pv.ioa = 200;
  pv.type = IEC104Proto::POINT_TYPE_SINGLE;
  pv.boolValue = true;
  pv.quality = 0x80;
  st = mgr.handleClientPointValue("conn", pv);
  EXPECT_TRUE(st.ok());

  DataCenterProto::GetLatestResponse resp;
  DataCenterProto::GetLatestRequest req;
  req.set_conn_id(3);
  ASSERT_TRUE(state.GetLatest(req, &resp).ok());
  EXPECT_EQ(resp.updates_size(), 2);
}

// 验证：handleCommandValue 在非从站时忽略同步执行。
TEST(IEC104LinkManagerHelperTest, HandleCommandValueSkipsWhenNotSlave) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 4;
  const auto connId = runtime.connId;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_MASTER);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  CommandValue cv;
  cv.ioa = 100;
  cv.type = IEC104Proto::POINT_TYPE_FLOAT;
  cv.doubleValue = 12.0;
  auto result = mgr.handleCommandValue("conn", cv);
  EXPECT_TRUE(result.accepted);
  EXPECT_EQ(state.GetCommandCount(connId, "float-tag"), 0u);
}

// 验证：handleCommandValue 在从站下同步执行设点/遥控。
TEST(IEC104LinkManagerHelperTest, HandleCommandValueExecutesOnSlave) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 5;
  const auto connId = runtime.connId;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  CommandValue cv;
  cv.ioa = 102;
  cv.type = IEC104Proto::POINT_TYPE_FLOAT;
  cv.doubleValue = 8.0;
  auto result = mgr.handleCommandValue("conn", cv);
  EXPECT_TRUE(result.accepted);
  EXPECT_EQ(state.GetCommandCount(connId, "remote-adjust-tag"), 1u);

  cv.ioa = 201;
  cv.type = IEC104Proto::POINT_TYPE_SINGLE;
  cv.boolValue = true;
  result = mgr.handleCommandValue("conn", cv);
  EXPECT_TRUE(result.accepted);
  EXPECT_EQ(state.GetCommandCount(connId, "remote-control-tag"), 1u);
}

// 验证：handleCommandValue 将双点遥控状态以 int64 1/2 传给 DataCenter。
TEST(IEC104LinkManagerHelperTest, HandleCommandValueMapsDoubleControlToInt64) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  EXPECT_CALL(*stub, ExecuteCommand(::testing::_, ::testing::_, ::testing::_))
      .WillOnce(::testing::Invoke([&state](grpc::ClientContext*,
                                          const DataCenterProto::ExecuteCommandRequest& request,
                                          DataCenterProto::ExecuteCommandResponse* response) {
        EXPECT_EQ(request.src().tag(), "double-control-tag");
        EXPECT_EQ(request.value().kind_case(), DataCenterProto::PointValue::kIntValue);
        EXPECT_EQ(request.value().int_value(), 2);
        return state.ExecuteCommand(request, response);
      }));

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 51;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  CommandValue cv;
  cv.ioa = 202;
  cv.type = IEC104Proto::POINT_TYPE_SINGLE;
  cv.remoteControlType = IEC104Proto::REMOTE_CONTROL_TYPE_DOUBLE;
  cv.controlValue = 2;
  cv.boolValue = true;
  const auto result = mgr.handleCommandValue("conn", cv);
  EXPECT_TRUE(result.accepted);
}

// 验证：handleCommandValue 拒绝把遥信点当作遥控命令目标。
TEST(IEC104LinkManagerHelperTest, HandleCommandValueRejectsTeleindicationTarget) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 52;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  CommandValue cv;
  cv.ioa = 200;
  cv.type = IEC104Proto::POINT_TYPE_SINGLE;
  cv.boolValue = true;
  const auto result = mgr.handleCommandValue("conn", cv);
  EXPECT_FALSE(result.accepted);
  EXPECT_EQ(state.GetCommandCount(52, "single-tag"), 0u);
}

// 验证：handleCommandValue 会把 DataCenter 同步命令拒绝转换为业务拒绝结果。
TEST(IEC104LinkManagerHelperTest, HandleCommandValueReturnsRejectedWhenDataCenterRejects) {
  FakeDataCenterState state;
  state.RejectCommandForTag("remote-adjust-tag", "总量超过上限");
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 6;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  CommandValue cv;
  cv.ioa = 102;
  cv.type = IEC104Proto::POINT_TYPE_FLOAT;
  cv.doubleValue = 8.0;
  auto result = mgr.handleCommandValue("conn", cv);
  EXPECT_FALSE(result.accepted);
  EXPECT_EQ(result.reason, "总量超过上限");
}

// 验证：handleTimeSyncCommand 收到无效时间戳时不调用系统设时。
TEST(IEC104LinkManagerHelperTest, HandleTimeSyncCommandIgnoresInvalidTs) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  bool systemTimeSetterCalled = false;
  mgr.systemTimeSetter_ = [&systemTimeSetterCalled](int64_t) {
    systemTimeSetterCalled = true;
    return grpc::Status::OK;
  };

  LinkManager::LinkRuntime runtime;
  runtime.connId = 6;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  auto st = mgr.handleTimeSyncCommand("conn", 0);
  EXPECT_TRUE(st.ok());
  EXPECT_FALSE(systemTimeSetterCalled);
  EXPECT_EQ(state.GetPublishCount(6, "__time_sync__"), 0u);
}

// 验证：从站收到有效对时后无条件设置系统时间且不发布对时事件。
TEST(IEC104LinkManagerHelperTest, HandleTimeSyncCommandSetsSystemClockWithoutPublishingEvent) {
  FakeDataCenterState state;
  state.FailPublishForTag("__time_sync__");
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  int64_t requestedTsMs = 0;
  mgr.systemTimeSetter_ = [&requestedTsMs](int64_t tsMs) {
    requestedTsMs = tsMs;
    return grpc::Status::OK;
  };

  LinkManager::LinkRuntime runtime;
  runtime.connId = 8;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  auto st = mgr.handleTimeSyncCommand("conn", 1710000000123);
  EXPECT_TRUE(st.ok());
  EXPECT_EQ(requestedTsMs, 1710000000123);
  EXPECT_EQ(state.GetPublishCount(8, "__time_sync__"), 0u);
  EXPECT_EQ(state.GetFailedPublishCount(8, "__time_sync__"), 0u);
}

// 验证：系统设时失败时对时业务失败，且不发布任何对时事件。
TEST(IEC104LinkManagerHelperTest, HandleTimeSyncCommandRejectsSystemClockFailure) {
  FakeDataCenterState state;
  state.FailPublishForTag("__time_sync__");
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  int64_t requestedTsMs = 0;
  mgr.systemTimeSetter_ = [&requestedTsMs](int64_t tsMs) {
    requestedTsMs = tsMs;
    return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, "测试设时权限不足");
  };

  LinkManager::LinkRuntime runtime;
  runtime.connId = 9;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  auto st = mgr.handleTimeSyncCommand("conn", 1710000000123);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::PERMISSION_DENIED);
  EXPECT_EQ(requestedTsMs, 1710000000123);
  EXPECT_EQ(state.GetPublishCount(9, "__time_sync__"), 0u);
  EXPECT_EQ(state.GetFailedPublishCount(9, "__time_sync__"), 0u);
}

// 验证：总召省略无样本点，按信息对象类型筛选明细品质，并在新样本显式清零后恢复。
TEST(IEC104LinkManagerHelperTest, InterrogationMapsExplicitQualityByPointType) {
  FakeDataCenterState state;
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(MakeStub(&state));
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("quality-flags", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("quality-flags", std::move(runtime));
  EXPECT_TRUE(mgr.buildInterrogationSnapshot("quality-flags").empty());

  DataCenterProto::PublishRequest telemetry;
  telemetry.set_conn_id(7);
  telemetry.set_tag("float-tag");
  telemetry.mutable_value()->set_double_value(201.0);
  telemetry.set_ts_ms(1000);
  telemetry.set_quality_flags(0x800000FFu);
  ASSERT_TRUE(state.Publish(telemetry).ok());
  DataCenterProto::PublishRequest indication;
  indication.set_conn_id(7);
  indication.set_tag("single-tag");
  indication.mutable_value()->set_bool_value(true);
  indication.set_ts_ms(1000);
  indication.set_quality_flags(0x800000FFu);
  ASSERT_TRUE(state.Publish(indication).ok());
  const auto snapshot = mgr.buildInterrogationSnapshot(
      "quality-flags", {"float-tag", "single-tag", "float-tag-2"});
  ASSERT_EQ(snapshot.size(), 2u);
  EXPECT_EQ(snapshot[0].ioa, 100u);
  EXPECT_DOUBLE_EQ(snapshot[0].doubleValue, 100.0);
  EXPECT_EQ(snapshot[0].quality, 0xF1);
  EXPECT_EQ(snapshot[0].tsMs, 1000);
  EXPECT_EQ(snapshot[1].ioa, 200u);
  EXPECT_TRUE(snapshot[1].boolValue);
  EXPECT_EQ(snapshot[1].quality, 0xF0);

  telemetry.set_quality_flags(0);
  ASSERT_TRUE(state.Publish(telemetry).ok());
  const auto restored = mgr.buildInterrogationSnapshot("quality-flags", {"float-tag"});
  ASSERT_EQ(restored.size(), 1u);
  EXPECT_EQ(restored.front().quality, 0);
}

// 验证：buildInterrogationSnapshot 能根据最新值生成快照并处理异常数据。
TEST(IEC104LinkManagerHelperTest, BuildInterrogationSnapshotBuildsValues) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("conn", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  mgr.linksByName_.emplace("conn", std::move(runtime));

  DataCenterProto::PublishRequest pubFloat;
  pubFloat.set_conn_id(7);
  pubFloat.set_tag("float-tag");
  pubFloat.mutable_value()->set_double_value(21.0);
  pubFloat.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state.Publish(pubFloat).ok());

  DataCenterProto::PublishRequest pubBool;
  pubBool.set_conn_id(7);
  pubBool.set_tag("single-tag");
  pubBool.mutable_value()->set_bool_value(true);
  pubBool.set_quality(DataCenterProto::QUALITY_BAD);
  ASSERT_TRUE(state.Publish(pubBool).ok());

  DataCenterProto::PublishRequest pubNaN;
  pubNaN.set_conn_id(7);
  pubNaN.set_tag("float-tag-2");
  pubNaN.mutable_value()->set_double_value(std::numeric_limits<double>::quiet_NaN());
  pubNaN.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state.Publish(pubNaN).ok());

  auto snapshot = mgr.buildInterrogationSnapshot("conn");
  EXPECT_FALSE(snapshot.empty());
}

// 验证：DataCenter 工程量经 IOA16386/16387 的 scale=1000 反向换算为 IEC104 原始 FLOAT，并保留质量、时间戳和 tag 到 IOA 映射。
TEST(IEC104LinkManagerHelperTest, DataCenter工程量映射到IEC104原始FLOAT并保留元数据) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);

  LinkManager::LinkRuntime runtime;
  runtime.connId = 77;
  runtime.config = MakeClientConfig("agc-boundary", IEC104Proto::STATION_ROLE_SLAVE);
  IEC104Proto::UpsertPointTableRequest tableRequest;
  auto *totalMeas = tableRequest.add_points();
  totalMeas->set_tag("AGC全站有功出力");
  totalMeas->set_ioa(16386);
  totalMeas->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  totalMeas->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  totalMeas->set_scale(1000.0);
  auto *controlReturn = tableRequest.add_points();
  controlReturn->set_tag("调节返回值");
  controlReturn->set_ioa(16387);
  controlReturn->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  controlReturn->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  controlReturn->set_scale(1000.0);
  ASSERT_TRUE(runtime.pointTable.Upsert(tableRequest.points(), true).ok());
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("agc-boundary", std::move(runtime));

  DataCenterProto::PublishRequest totalPublish;
  totalPublish.set_conn_id(77);
  totalPublish.set_tag("AGC全站有功出力");
  totalPublish.mutable_value()->set_decimal_value("143.614");
  totalPublish.set_quality(DataCenterProto::QUALITY_GOOD);
  totalPublish.set_ts_ms(1001);
  ASSERT_TRUE(state.Publish(totalPublish).ok());

  DataCenterProto::PublishRequest returnPublish;
  returnPublish.set_conn_id(77);
  returnPublish.set_tag("调节返回值");
  returnPublish.mutable_value()->set_decimal_value("143.577");
  returnPublish.set_quality(DataCenterProto::QUALITY_BAD);
  returnPublish.set_ts_ms(1002);
  ASSERT_TRUE(state.Publish(returnPublish).ok());

  const auto snapshot = mgr.buildInterrogationSnapshot("agc-boundary");
  ASSERT_EQ(snapshot.size(), 2u);
  const auto findByIoa = [&snapshot](uint32_t ioa) -> const PointValue * {
    for (const auto &point : snapshot) {
      if (point.ioa == ioa) {
        return &point;
      }
    }
    return nullptr;
  };

  const auto *totalPoint = findByIoa(16386);
  ASSERT_NE(totalPoint, nullptr);
  EXPECT_NEAR(totalPoint->doubleValue, 0.143614, 1e-7);
  float totalFloat = static_cast<float>(totalPoint->doubleValue);
  uint32_t totalBits = 0;
  std::memcpy(&totalBits, &totalFloat, sizeof(totalFloat));
  EXPECT_EQ(totalBits, 0x3E130F8Cu);
  EXPECT_EQ(totalPoint->quality, 0x00);
  EXPECT_EQ(totalPoint->tsMs, 1001);
  const auto totalMeta = mgr.linksByName_.at("agc-boundary").pointTable.FindByIoa(16386);
  ASSERT_TRUE(totalMeta.has_value());
  EXPECT_EQ(totalPoint->type, IEC104Proto::POINT_TYPE_FLOAT);
  EXPECT_EQ(totalMeta->tag, "AGC全站有功出力");
  EXPECT_EQ(totalMeta->scale.ToFixedString(), "1000.00000000000000000000");

  const auto *returnPoint = findByIoa(16387);
  ASSERT_NE(returnPoint, nullptr);
  EXPECT_NEAR(returnPoint->doubleValue, 0.143577, 1e-7);
  float returnFloat = static_cast<float>(returnPoint->doubleValue);
  uint32_t returnBits = 0;
  std::memcpy(&returnBits, &returnFloat, sizeof(returnFloat));
  EXPECT_EQ(returnBits, 0x3E1305D9u);
  EXPECT_EQ(returnPoint->quality, 0x80);
  EXPECT_EQ(returnPoint->tsMs, 1002);
  const auto returnMeta = mgr.linksByName_.at("agc-boundary").pointTable.FindByIoa(16387);
  ASSERT_TRUE(returnMeta.has_value());
  EXPECT_EQ(returnPoint->type, IEC104Proto::POINT_TYPE_FLOAT);
  EXPECT_EQ(returnMeta->tag, "调节返回值");
  EXPECT_EQ(returnMeta->scale.ToFixedString(), "1000.00000000000000000000");
}

// 验证：无 DataCenter Route 时遥测按 IOA 升序连续递增，并且重复查询不会改变快照。
TEST(IEC104LinkManagerHelperTest, GeneratesAndKeepsSimulationValuesWithoutRoute) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.config = MakeClientConfig("sim", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.config.set_role(IEC104Proto::ROLE_SERVER);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("sim", std::move(runtime));

  IEC104Proto::SimulationSnapshot randomGenerated;
  IEC104Proto::SimulationRequest randomRequest;
  randomRequest.set_conn_name("sim");
  ASSERT_TRUE(mgr.GenerateSimulationValues(randomRequest, &randomGenerated).ok());
  ASSERT_EQ(randomGenerated.points_size(), 3);
  EXPECT_GE(randomGenerated.points(0).double_value(), 0.0);
  EXPECT_LE(randomGenerated.points(0).double_value(), 100.0);
  EXPECT_GE(randomGenerated.points(1).double_value(), 0.0);
  EXPECT_LE(randomGenerated.points(1).double_value(), 100.0);

  IEC104Proto::SimulationSnapshot generated;
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("sim");
  request.set_mode(IEC104Proto::SIMULATION_MODE_INCREMENT);
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  ASSERT_EQ(generated.points_size(), 3);

  ASSERT_EQ(generated.points(0).tag(), "float-tag");
  ASSERT_DOUBLE_EQ(generated.points(0).double_value(), 1.0);
  ASSERT_EQ(generated.points(1).tag(), "float-tag-2");
  ASSERT_DOUBLE_EQ(generated.points(1).double_value(), 2.0);
  EXPECT_TRUE(generated.points(2).has_bool_value());

  // 标签顺序与 IOA 顺序相反时，递增值仍绑定 IOA 升序，而不是标签字典序。
  auto reorderedTable = MakePointTable();
  IEC104Proto::UpsertPointTableRequest replaceRequest;
  auto *latePoint = replaceRequest.add_points();
  latePoint->set_tag("a-telemetry");
  latePoint->set_ioa(4003);
  latePoint->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  auto *earlyPoint = replaceRequest.add_points();
  earlyPoint->set_tag("z-telemetry");
  earlyPoint->set_ioa(4001);
  earlyPoint->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  ASSERT_TRUE(reorderedTable.Upsert(replaceRequest.points(), true).ok());

  LinkManager::LinkRuntime reorderedRuntime;
  reorderedRuntime.config = MakeClientConfig("sim-reordered", IEC104Proto::STATION_ROLE_SLAVE);
  reorderedRuntime.config.set_role(IEC104Proto::ROLE_SERVER);
  reorderedRuntime.pointTable = std::move(reorderedTable);
  reorderedRuntime.pointTableConfigured = true;
  mgr.linksByName_.emplace("sim-reordered", std::move(reorderedRuntime));

  IEC104Proto::SimulationSnapshot reordered;
  IEC104Proto::SimulationRequest reorderedRequest;
  reorderedRequest.set_conn_name("sim-reordered");
  reorderedRequest.set_mode(IEC104Proto::SIMULATION_MODE_INCREMENT);
  ASSERT_TRUE(mgr.GenerateSimulationValues(reorderedRequest, &reordered).ok());
  ASSERT_EQ(reordered.points_size(), 2);
  EXPECT_EQ(reordered.points(0).tag(), "z-telemetry");
  EXPECT_DOUBLE_EQ(reordered.points(0).double_value(), 1.0);
  EXPECT_EQ(reordered.points(1).tag(), "a-telemetry");
  EXPECT_DOUBLE_EQ(reordered.points(1).double_value(), 2.0);

  IEC104Proto::SimulationSnapshot loaded;
  ASSERT_TRUE(mgr.GetSimulationSnapshot("sim", &loaded).ok());
  EXPECT_EQ(loaded.SerializeAsString(), generated.SerializeAsString());
}

// 验证：无会话时手动应用仍对比真实基线并持久化变位，重复发送或仅品质变化不新增 SOE。
TEST(IEC104LinkManagerHelperTest, ApplySimulationAppendsOneSoePerChangeAndUpdatesSingleBaseline) {
  ScopedSimulationTempDir dir;
  for (const bool pointWithTime : {false, true}) {
    SCOPED_TRACE(pointWithTime);
    FakeDataCenterState state;
    auto stub = MakeStub(&state);
    LinkManager mgr("IEC104");
    mgr.setDataCenterStub(stub);
    mgr.soeStore_ = std::make_unique<IEC104::IEC104SoeStore>(
        dir.path() / (pointWithTime ? "with_time.db" : "without_time.db"));
    IEC104::SoeAppendResult realEvent;
    ASSERT_TRUE(mgr.soeStore_->Append("sim-apply", 200, false, 1234, 0, &realEvent).ok());

    LinkManager::LinkRuntime runtime;
    runtime.config = MakeClientConfig("sim-apply", IEC104Proto::STATION_ROLE_SLAVE);
    runtime.config.set_point_with_time(pointWithTime);
    runtime.config.set_soe_replay_enabled(true);
    runtime.soeReplayGeneration = 7;
    runtime.state = IEC104Proto::LINK_STATE_RUNNING;
    runtime.pointTable = MakePointTable();
    runtime.transport = std::make_unique<IEC104::TcpLink>(runtime.config);
    runtime.lastReportedSingleByTag["single-tag"] = {false, DataCenterProto::QUALITY_GOOD};
    mgr.linksByName_.emplace("sim-apply", std::move(runtime));
    EXPECT_CALL(*stub, GetLatest(::testing::_, ::testing::_, ::testing::_)).Times(0);

    IEC104Proto::SimulationRequest request;
    request.set_conn_name("sim-apply");
    request.set_mode(IEC104Proto::SIMULATION_MODE_INCREMENT);
    request.set_bool_mode(IEC104Proto::SIMULATION_BOOL_MODE_ALL_TRUE);
    IEC104Proto::SimulationSnapshot generated;
    ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
    ASSERT_EQ(generated.points_size(), 3);
    auto &single = mgr.linksByName_.at("sim-apply").simulationValues.at("single-tag");
    single.set_quality(0x80);
    single.set_ts_ms(1710000000123);
    std::vector<IEC104::SoeRecord> history;
    ASSERT_TRUE(mgr.soeStore_->LoadRecent("sim-apply", &history).ok());
    ASSERT_EQ(history.size(), 1);

    // 这里只验证应用接口的持久化与基线副作用；实际报文类型由回环连接测试覆盖。
    for (int click = 0; click < 2; ++click) {
      SCOPED_TRACE(click);
      ASSERT_TRUE(mgr.ApplySimulationValues("sim-apply").ok());
      ASSERT_TRUE(mgr.soeStore_->LoadRecent("sim-apply", &history).ok());
      ASSERT_EQ(history.size(), 2);
      EXPECT_EQ(history.front().eventSequence, realEvent.record.eventSequence);
      EXPECT_FALSE(history.front().state);
      EXPECT_EQ(history.front().tsMs, 1234);
      EXPECT_FALSE(history.front().acknowledged);
      EXPECT_GT(history.back().eventSequence, realEvent.record.eventSequence);
      EXPECT_EQ(history.back().ioa, 200);
      EXPECT_TRUE(history.back().state);
      EXPECT_EQ(history.back().tsMs, 1710000000123);
      EXPECT_EQ(history.back().quality, 0x80);
      EXPECT_FALSE(history.back().acknowledged);
      const auto baseline = mgr.lastReportedSinglePoint("sim-apply", "single-tag");
      ASSERT_TRUE(baseline.has_value());
      EXPECT_TRUE(baseline->value);
      EXPECT_EQ(baseline->quality, DataCenterProto::QUALITY_BAD);
    }

    single.set_quality(0);
    ASSERT_TRUE(mgr.ApplySimulationValues("sim-apply").ok());
    ASSERT_TRUE(mgr.soeStore_->LoadRecent("sim-apply", &history).ok());
    ASSERT_EQ(history.size(), 2);
    std::vector<IEC104::SoeRecord> replay;
    ASSERT_TRUE(mgr.soeStore_->LoadReplayable("sim-apply", 7, &replay).ok());
    ASSERT_EQ(replay.size(), 1);
    EXPECT_EQ(replay.front().eventSequence, history.back().eventSequence);

    ASSERT_TRUE(mgr.ClearSimulationValues("sim-apply").ok());
    const auto baseline = mgr.lastReportedSinglePoint("sim-apply", "single-tag");
    ASSERT_TRUE(baseline.has_value());
    EXPECT_EQ(baseline->quality, DataCenterProto::QUALITY_GOOD);
    EXPECT_TRUE(IEC104::detail::SinglePointChanged(false, baseline));
  }
}

// 验证：首发只建立基线，未激活的周期发送不推进基线，手动变位只为开启 SOE 的点新增事件。
TEST_F(IEC104ManualSimulationTest, AppliesChangesOnlyToEnabledSoeHistoryAfterInactivePeriodicSend) {
  ScopedSimulationTempDir dir;
  mgr.soeStore_ = std::make_unique<IEC104::IEC104SoeStore>(dir.path() / "manual.db");
  auto &link = mgr.linksByName_.at("manual");
  link.state = IEC104Proto::LINK_STATE_RUNNING;
  link.transport = std::make_unique<IEC104::TcpLink>(link.config);
  IEC104Proto::UpsertPointTableRequest extra;
  auto *disabled = extra.add_points();
  disabled->set_tag("no-soe");
  disabled->set_ioa(203);
  disabled->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  disabled->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION);
  disabled->set_soe_enabled(false);
  ASSERT_TRUE(link.pointTable.Upsert(extra.points(), false).ok());

  AddSingle(true);
  AddSingle(true)->set_tag("no-soe");
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  EXPECT_TRUE(link.lastReportedSingleByTag.empty());
  ASSERT_TRUE(mgr.ApplySimulationValues("manual").ok());
  std::vector<IEC104::SoeRecord> history;
  ASSERT_TRUE(mgr.soeStore_->LoadRecent("manual", &history).ok());
  EXPECT_TRUE(history.empty());

  for (auto &point : *request.mutable_points()) {
    point.set_bool_value(false);
  }
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  {
    std::lock_guard lock(mgr.mu_);
    std::vector<PointValue> events;
    EXPECT_EQ(mgr.sendSimulationValuesLocked("manual", link, true, events).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    EXPECT_TRUE(events.empty());
  }
  ASSERT_TRUE(mgr.soeStore_->LoadRecent("manual", &history).ok());
  EXPECT_TRUE(history.empty());
  EXPECT_TRUE(link.lastReportedSingleByTag.at("single-tag").value);
  EXPECT_TRUE(link.lastReportedSingleByTag.at("no-soe").value);

  ASSERT_TRUE(mgr.ApplySimulationValues("manual").ok());
  ASSERT_TRUE(mgr.soeStore_->LoadRecent("manual", &history).ok());
  ASSERT_EQ(history.size(), 1);
  EXPECT_EQ(history.front().ioa, 200);
  EXPECT_FALSE(history.front().state);
  EXPECT_FALSE(link.lastReportedSingleByTag.at("single-tag").value);
  EXPECT_FALSE(link.lastReportedSingleByTag.at("no-soe").value);
}

// 验证：SOE 写入失败后普通遥信仍推进基线，重试保留最初的变位时标和品质。
TEST_F(IEC104ManualSimulationTest, RetriesFailedSoeWithoutLosingOriginalEvent) {
  ScopedSimulationTempDir dir;
  auto &link = mgr.linksByName_.at("manual");
  link.state = IEC104Proto::LINK_STATE_RUNNING;
  link.transport = std::make_unique<IEC104::TcpLink>(link.config);
  link.lastReportedSingleByTag["single-tag"] = {false, DataCenterProto::QUALITY_GOOD};
  AddSingle(true);
  ASSERT_TRUE(mgr.SetSimulationValues(request, &response).ok());
  auto &point = link.simulationValues.at("single-tag");
  point.set_ts_ms(1710000000123);
  point.set_quality(0x80);
  // 目录不能用作 SQLite 文件。
  mgr.soeStore_ = std::make_unique<IEC104::IEC104SoeStore>(dir.path());
  ASSERT_TRUE(mgr.ApplySimulationValues("manual").ok());
  EXPECT_TRUE(link.lastReportedSingleByTag.at("single-tag").value);

  mgr.soeStore_ = std::make_unique<IEC104::IEC104SoeStore>(dir.path() / "retry.db");
  point.set_ts_ms(1710000000999);
  point.set_quality(0);
  ASSERT_TRUE(mgr.ApplySimulationValues("manual").ok());
  ASSERT_TRUE(mgr.ApplySimulationValues("manual").ok());
  std::vector<IEC104::SoeRecord> history;
  ASSERT_TRUE(mgr.soeStore_->LoadRecent("manual", &history).ok());
  ASSERT_EQ(history.size(), 1u);
  EXPECT_TRUE(history.front().state);
  EXPECT_EQ(history.front().quality, 0x80);
  EXPECT_EQ(history.front().tsMs, 1710000000123);
}

// 验证：后续遥测超出短浮点范围时，整批应用失败且不落盘、不更新遥信基线。
TEST(IEC104LinkManagerHelperTest, ApplySimulationRejectsInvalidFloatBeforeChangingSingleBaselines) {
  ScopedSimulationTempDir dir;
  LinkManager mgr("IEC104");
  mgr.soeStore_ = std::make_unique<IEC104::IEC104SoeStore>(dir.path() / "config.db");
  LinkManager::LinkRuntime runtime;
  runtime.config = MakeClientConfig("sim-invalid", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.state = IEC104Proto::LINK_STATE_RUNNING;
  runtime.transport = std::make_unique<IEC104::TcpLink>(runtime.config);

  IEC104Proto::UpsertPointTableRequest table;
  for (const auto &tag : {"a-single-existing", "b-single-new"}) {
    auto *point = table.add_points();
    point->set_tag(tag);
    point->set_ioa(static_cast<uint32_t>(table.points_size()));
    point->set_type(IEC104Proto::POINT_TYPE_SINGLE);
    point->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEINDICATION);
    auto &simulation = runtime.simulationValues[tag];
    simulation.set_bool_value(true);
    simulation.set_quality(0x80);
    simulation.set_ts_ms(1234);
  }
  auto *badFloat = table.add_points();
  badFloat->set_tag("z-invalid-float");
  badFloat->set_ioa(100);
  badFloat->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  badFloat->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_TELEMETRY);
  badFloat->set_scale_decimal("100");
  ASSERT_TRUE(runtime.pointTable.Upsert(table.points(), true).ok());
  runtime.simulationValues["z-invalid-float"].set_double_value(1e39);
  runtime.lastReportedSingleByTag["a-single-existing"] = {false, DataCenterProto::QUALITY_GOOD};
  mgr.linksByName_.emplace("sim-invalid", std::move(runtime));

  const auto status = mgr.ApplySimulationValues("sim-invalid");
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  std::vector<IEC104::SoeRecord> history;
  ASSERT_TRUE(mgr.soeStore_->LoadRecent("sim-invalid", &history).ok());
  EXPECT_TRUE(history.empty());
  const auto baseline = mgr.lastReportedSinglePoint("sim-invalid", "a-single-existing");
  ASSERT_TRUE(baseline.has_value());
  EXPECT_FALSE(baseline->value);
  EXPECT_EQ(baseline->quality, DataCenterProto::QUALITY_GOOD);
  EXPECT_FALSE(mgr.lastReportedSinglePoint("sim-invalid", "b-single-new").has_value());
}

// 验证：模拟快照只包含遥测和遥信，遥调、遥控点不会生成或发送模拟点值。
TEST(IEC104LinkManagerHelperTest, SimulationValuesExcludeRemoteAdjustAndRemoteControl) {
  LinkManager mgr("IEC104");
  LinkManager::LinkRuntime runtime;
  runtime.config = MakeClientConfig("sim-business", IEC104Proto::STATION_ROLE_SLAVE);
  auto table = MakePointTable();
  IEC104Proto::UpsertPointTableRequest commandPoints;
  auto* remoteAdjust = commandPoints.add_points();
  remoteAdjust->set_tag("remote-adjust");
  remoteAdjust->set_ioa(0x6201);
  remoteAdjust->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  remoteAdjust->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST);
  auto* remoteControl = commandPoints.add_points();
  remoteControl->set_tag("remote-control");
  remoteControl->set_ioa(0x6001);
  remoteControl->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  remoteControl->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_CONTROL);
  ASSERT_TRUE(table.Upsert(commandPoints.points(), false).ok());
  runtime.pointTable = std::move(table);
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("sim-business", std::move(runtime));

  IEC104Proto::SimulationSnapshot generated;
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("sim-business");
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  EXPECT_EQ(generated.points_size(), 3);
  EXPECT_EQ(FindSimulationPoint(generated, "remote-adjust"), nullptr);
  EXPECT_EQ(FindSimulationPoint(generated, "remote-control"), nullptr);
}

// 验证：总召原样返回模拟值，未模拟的遥调点仍按点表换算。
TEST(IEC104LinkManagerHelperTest, InterrogationMergesSimulationWithUnsimulatedRealValues) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 12;
  runtime.config = MakeClientConfig("sim-merge", IEC104Proto::STATION_ROLE_SLAVE);
  auto table = MakePointTable();
  IEC104Proto::UpsertPointTableRequest commandPoint;
  auto* remoteAdjust = commandPoint.add_points();
  remoteAdjust->set_tag("remote-adjust");
  remoteAdjust->set_ioa(0x6201);
  remoteAdjust->set_type(IEC104Proto::POINT_TYPE_FLOAT);
  remoteAdjust->set_business_type(IEC104Proto::POINT_BUSINESS_TYPE_REMOTE_ADJUST);
  ASSERT_TRUE(table.Upsert(commandPoint.points(), false).ok());
  runtime.pointTable = std::move(table);
  runtime.pointTableConfigured = true;
  IEC104Proto::SimulationPoint simulation;
  simulation.set_tag("float-tag");
  simulation.set_type(IEC104Proto::POINT_TYPE_FLOAT);
  simulation.set_double_value(11.0);
  runtime.simulationValues.emplace("float-tag", simulation);
  mgr.linksByName_.emplace("sim-merge", std::move(runtime));

  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(12);
  publish.set_tag("remote-adjust");
  publish.mutable_value()->set_double_value(15.0);
  publish.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state.Publish(publish).ok());

  const auto snapshot = mgr.buildInterrogationSnapshot("sim-merge");
  ASSERT_EQ(snapshot.size(), 2u);
  EXPECT_EQ(snapshot[0].ioa, 100u);
  EXPECT_DOUBLE_EQ(snapshot[0].doubleValue, 11.0);
  EXPECT_EQ(snapshot[1].ioa, 0x6201u);
  EXPECT_DOUBLE_EQ(snapshot[1].doubleValue, 15.0);
}

// 验证：遥信模拟方式可以把所有 SINGLE 点统一置为 true 或 false。
TEST(IEC104LinkManagerHelperTest, SimulationValuesSetAllSingleValues) {
  LinkManager mgr("IEC104");
  LinkManager::LinkRuntime runtime;
  runtime.config = MakeClientConfig("sim-single", IEC104Proto::STATION_ROLE_SLAVE);
  auto table = MakePointTable();
  IEC104Proto::UpsertPointTableRequest secondSingleRequest;
  auto *secondSingle = secondSingleRequest.add_points();
  secondSingle->set_tag("single-tag-2");
  secondSingle->set_ioa(203);
  secondSingle->set_type(IEC104Proto::POINT_TYPE_SINGLE);
  ASSERT_TRUE(table.Upsert(secondSingleRequest.points(), false).ok());
  runtime.pointTable = std::move(table);
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("sim-single", std::move(runtime));

  IEC104Proto::SimulationSnapshot generated;
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("sim-single");
  request.set_bool_mode(IEC104Proto::SIMULATION_BOOL_MODE_ALL_TRUE);
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  ASSERT_EQ(generated.points_size(), 4);
  const auto *single = FindSimulationPoint(generated, "single-tag");
  ASSERT_NE(single, nullptr);
  ASSERT_TRUE(single->has_bool_value());
  EXPECT_TRUE(single->bool_value());
  const auto *second = FindSimulationPoint(generated, "single-tag-2");
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(second->has_bool_value());
  EXPECT_TRUE(second->bool_value());

  request.set_bool_mode(IEC104Proto::SIMULATION_BOOL_MODE_ALL_FALSE);
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  ASSERT_EQ(generated.points_size(), 4);
  single = FindSimulationPoint(generated, "single-tag");
  ASSERT_NE(single, nullptr);
  ASSERT_TRUE(single->has_bool_value());
  EXPECT_FALSE(single->bool_value());
  second = FindSimulationPoint(generated, "single-tag-2");
  ASSERT_NE(second, nullptr);
  ASSERT_TRUE(second->has_bool_value());
  EXPECT_FALSE(second->bool_value());
}

// 验证：取反模式优先使用已有模拟快照中的遥信值。
TEST(IEC104LinkManagerHelperTest, SimulationValuesInvertExistingSnapshot) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 9;
  runtime.config = MakeClientConfig("sim-invert-snapshot", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  IEC104Proto::SimulationPoint existing;
  existing.set_tag("single-tag");
  existing.set_type(IEC104Proto::POINT_TYPE_SINGLE);
  existing.set_bool_value(true);
  runtime.simulationValues.emplace("single-tag", existing);
  mgr.linksByName_.emplace("sim-invert-snapshot", std::move(runtime));

  IEC104Proto::SimulationSnapshot generated;
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("sim-invert-snapshot");
  request.set_bool_mode(IEC104Proto::SIMULATION_BOOL_MODE_INVERT_CURRENT);
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  ASSERT_EQ(generated.points_size(), 3);
  const auto *single = FindSimulationPoint(generated, "single-tag");
  ASSERT_NE(single, nullptr);
  ASSERT_TRUE(single->has_bool_value());
  EXPECT_FALSE(single->bool_value());
}

// 验证：没有模拟快照时，取反模式读取 DataCenter 当前遥信值。
TEST(IEC104LinkManagerHelperTest, SimulationValuesInvertDataCenterLatestValue) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(10);
  publish.set_tag("single-tag");
  publish.mutable_value()->set_bool_value(false);
  publish.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state.Publish(publish).ok());

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 10;
  runtime.config = MakeClientConfig("sim-invert-latest", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("sim-invert-latest", std::move(runtime));

  IEC104Proto::SimulationSnapshot generated;
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("sim-invert-latest");
  request.set_bool_mode(IEC104Proto::SIMULATION_BOOL_MODE_INVERT_CURRENT);
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  ASSERT_EQ(generated.points_size(), 3);
  const auto *single = FindSimulationPoint(generated, "single-tag");
  ASSERT_NE(single, nullptr);
  ASSERT_TRUE(single->has_bool_value());
  EXPECT_TRUE(single->bool_value());
}

// 验证：取反模式没有模拟值且 DataCenter 无当前值时返回错误并保持原快照为空。
TEST(IEC104LinkManagerHelperTest, SimulationValuesInvertRejectsMissingCurrentValue) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 11;
  runtime.config = MakeClientConfig("sim-invert-missing", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("sim-invert-missing", std::move(runtime));

  IEC104Proto::SimulationSnapshot generated;
  generated.set_conn_name("sentinel");
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("sim-invert-missing");
  request.set_bool_mode(IEC104Proto::SIMULATION_BOOL_MODE_INVERT_CURRENT);
  const auto status = mgr.GenerateSimulationValues(request, &generated);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  IEC104Proto::SimulationSnapshot loaded;
  ASSERT_TRUE(mgr.GetSimulationSnapshot("sim-invert-missing", &loaded).ok());
  EXPECT_TRUE(loaded.points().empty());
}

// 验证：从站客户端可以生成、查询并清除固定模拟值。
TEST(IEC104LinkManagerHelperTest, SimulationValuesAllowSlaveClient) {
  LinkManager mgr("IEC104");
  LinkManager::LinkRuntime runtime;
  runtime.config = MakeClientConfig("slave-client", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("slave-client", std::move(runtime));

  IEC104Proto::SimulationRequest request;
  request.set_conn_name("slave-client");
  request.set_mode(IEC104Proto::SIMULATION_MODE_INCREMENT);

  IEC104Proto::SimulationSnapshot generated;
  ASSERT_TRUE(mgr.GenerateSimulationValues(request, &generated).ok());
  ASSERT_EQ(generated.points_size(), 3);

  IEC104Proto::SimulationSnapshot loaded;
  ASSERT_TRUE(mgr.GetSimulationSnapshot("slave-client", &loaded).ok());
  EXPECT_EQ(loaded.SerializeAsString(), generated.SerializeAsString());

  ASSERT_TRUE(mgr.ClearSimulationValues("slave-client").ok());
  ASSERT_TRUE(mgr.GetSimulationSnapshot("slave-client", &loaded).ok());
  EXPECT_EQ(loaded.points_size(), 0);
}

// 验证：模拟接口拒绝主站链路。
TEST(IEC104LinkManagerHelperTest, SimulationValuesRejectMasterStation) {
  LinkManager mgr("IEC104");
  LinkManager::LinkRuntime runtime;
  runtime.config = MakeClientConfig("master", IEC104Proto::STATION_ROLE_MASTER);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  mgr.linksByName_.emplace("master", std::move(runtime));

  IEC104Proto::SimulationSnapshot response;
  IEC104Proto::SimulationRequest request;
  request.set_conn_name("master");
  auto st = mgr.GenerateSimulationValues(request, &response);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：总召优先使用模拟值并直接上送，不读取 DataCenter 最新值。
TEST(IEC104LinkManagerHelperTest, InterrogationUsesSimulationSnapshotFirst) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 7;
  runtime.config = MakeClientConfig("sim", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.config.set_role(IEC104Proto::ROLE_SERVER);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  IEC104Proto::SimulationPoint point;
  point.set_tag("float-tag");
  point.set_type(IEC104Proto::POINT_TYPE_FLOAT);
  point.set_double_value(11.0);
  runtime.simulationValues.emplace("float-tag", point);
  mgr.linksByName_.emplace("sim", std::move(runtime));

  state.FailGetLatestForConn(7);
  auto snapshot = mgr.buildInterrogationSnapshot("sim");
  ASSERT_EQ(snapshot.size(), 1u);
  EXPECT_EQ(snapshot.front().ioa, 100u);
  EXPECT_DOUBLE_EQ(snapshot.front().doubleValue, 11.0);
}

// 验证：清除模拟值后总召恢复 DataCenter 最新值路径。
TEST(IEC104LinkManagerHelperTest, ClearSimulationValuesRestoresDataCenterSnapshot) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManager mgr("IEC104");
  mgr.setDataCenterStub(stub);
  LinkManager::LinkRuntime runtime;
  runtime.connId = 8;
  runtime.config = MakeClientConfig("sim", IEC104Proto::STATION_ROLE_SLAVE);
  runtime.config.set_role(IEC104Proto::ROLE_SERVER);
  runtime.pointTable = MakePointTable();
  runtime.pointTableConfigured = true;
  IEC104Proto::SimulationPoint point;
  point.set_tag("float-tag");
  point.set_type(IEC104Proto::POINT_TYPE_FLOAT);
  point.set_double_value(11.0);
  runtime.simulationValues.emplace("float-tag", point);
  mgr.linksByName_.emplace("sim", std::move(runtime));

  DataCenterProto::PublishRequest publish;
  publish.set_conn_id(8);
  publish.set_tag("float-tag");
  publish.mutable_value()->set_double_value(7.0);
  publish.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state.Publish(publish).ok());
  ASSERT_TRUE(mgr.ClearSimulationValues("sim").ok());

  state.FailGetLatestForConn(8);
  EXPECT_TRUE(mgr.buildInterrogationSnapshot("sim").empty());
}
