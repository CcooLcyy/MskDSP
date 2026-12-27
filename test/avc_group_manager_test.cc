#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AVCGroupManager.h"
#include "DataCenter_mock.grpc.pb.h"
#include "mskdsp/Decimal20.hpp"
#include "mskdsp/AgvcControlMode.hpp"
#include "support/AgvcSetpoint.hpp"
#include "support/FakeDataCenter.hpp"

namespace {
using AVC::GroupManager;

using ::testing::_;
using ::testing::Invoke;

// 异步等待预算：CI 上 ctest 会并行执行多个测试，被等待的工作线程可能被延迟调度，
// 因此给出较宽的轮询预算（500 次 × 10ms = 5s）来容忍调度延迟；它只影响"等多久"，
// 条件始终不满足时仍然判定失败，不改变任何断言语义。
constexpr int kAsyncWaitIterations = 500;

class ScopedTempDir {
public:
  ScopedTempDir() {
    auto base = std::filesystem::current_path();
    auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    path_ = base / ("avc_group_manager_test_tmp_" + std::to_string(ts));
    std::filesystem::create_directories(path_);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path& path() const {
    return path_;
  }

private:
  std::filesystem::path path_;
};

AVCProto::UpsertGroupRequest MakeVoltageGroupReq(const char* groupName) {
  AVCProto::UpsertGroupRequest req;
  req.set_create_only(true);
  auto* cfg = req.mutable_config();
  cfg->set_group_name(groupName);
  cfg->mutable_voltage_meas()->set_tag("V_MEAS");
  cfg->mutable_voltage_meas()->set_unit("pu");
  cfg->mutable_voltage_cmd()->set_tag("V_CMD");
  cfg->mutable_voltage_cmd()->set_unit("pu");
  cfg->mutable_voltage_control()->set_kp(100.0);
  cfg->mutable_voltage_control()->set_deadband(0.0);

  auto* inv1 = cfg->add_members();
  inv1->set_member_name("inv-1");
  inv1->set_controllable(true);
  inv1->set_weight(1.0);
  inv1->set_q_min_kvar(0.0);
  inv1->set_q_max_kvar(100.0);
  inv1->mutable_q_meas()->set_tag("INV1_Q_MEAS");
  inv1->mutable_q_meas()->set_unit("kVar");
  inv1->mutable_q_set()->mutable_signal()->set_tag("INV1_Q_SET");
  inv1->mutable_q_set()->mutable_signal()->set_unit("kVar");
  inv1->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);

  auto* inv2 = cfg->add_members();
  inv2->set_member_name("inv-2");
  inv2->set_controllable(true);
  inv2->set_weight(1.0);
  inv2->set_q_min_kvar(0.0);
  inv2->set_q_max_kvar(100.0);
  inv2->mutable_q_meas()->set_tag("INV2_Q_MEAS");
  inv2->mutable_q_meas()->set_unit("kVar");
  inv2->mutable_q_set()->mutable_signal()->set_tag("INV2_Q_SET");
  inv2->mutable_q_set()->mutable_signal()->set_unit("kVar");
  inv2->mutable_q_set()->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);

  return req;
}

AVCProto::UpsertGroupRequest MakeQTotalGroupReq(const char* groupName) {
  auto req = MakeVoltageGroupReq(groupName);
  auto* cmd = req.mutable_config()->mutable_q_total_cmd();
  cmd->mutable_signal()->set_tag("Q_CMD");
  cmd->mutable_signal()->set_unit("kVar");
  cmd->set_mode(AVCProto::VALUE_MODE_ABSOLUTE);
  return req;
}

void PublishDoublePoint(FakeDataCenterState* state, uint32_t connId, const char* tag, double value) {
  ASSERT_NE(state, nullptr);
  DataCenterProto::PublishRequest req;
  req.set_conn_id(connId);
  req.set_tag(tag);
  req.mutable_value()->set_double_value(value);
  req.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state->Publish(req).ok());
}

void PublishLocalMeasurement(FakeDataCenterState& state, uint32_t connId, const char* tag, double value, int64_t stamp) {
  DataCenterProto::PublishRequest request;
  request.set_conn_id(connId);
  request.set_tag(tag);
  request.mutable_value()->set_double_value(value);
  request.set_ts_ms(stamp);
  request.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state.Publish(request).ok());
}

int64_t MeasurementTime() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

AVCProto::ApplyLocalVoltagePolicyRequest MakeLocalPolicyRequest(const std::string& groupName) {
  AVCProto::ApplyLocalVoltagePolicyRequest request;
  request.set_group_name(groupName);
  auto* policy = request.mutable_policy();
  policy->set_kp("2");
  policy->set_measurement_resolution("0.1");
  auto* band = policy->add_bands();
  band->set_end_minute(1440);
  band->set_lower_voltage("228");
  band->set_upper_voltage("235");
  return request;
}

DataCenterProto::ExecuteCommandRequest MakeRemoteModeCommand(const std::string& groupName, bool remote) {
  DataCenterProto::ExecuteCommandRequest command;
  command.mutable_dst()->set_conn_name(groupName);
  command.mutable_dst()->set_tag("AVC远方操作");
  command.mutable_value()->set_bool_value(remote);
  return command;
}

std::optional<double> PointValueAsDouble(const DataCenterProto::PointValue& value) {
  if (value.has_double_value()) {
    return value.double_value();
  }
  if (value.has_decimal_value()) {
    auto decimal = mskdsp::numeric::Decimal20::Parse(value.decimal_value());
    if (!decimal.has_value()) {
      return std::nullopt;
    }
    auto boundary = decimal->ToDouble();
    if (!boundary.has_value()) {
      return std::nullopt;
    }
    return *boundary;
  }
  return std::nullopt;
}

DataCenterProto::ExecuteCommandResponse ExecuteBoolCommand(
    GroupManager* manager, const char* groupName, uint32_t connId, const char* tag, bool value) {
  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_name(groupName);
  request.mutable_dst()->set_conn_id(connId);
  request.mutable_dst()->set_tag(tag);
  request.mutable_value()->set_bool_value(value);
  request.set_quality(DataCenterProto::QUALITY_GOOD);
  DataCenterProto::ExecuteCommandResponse response;
  EXPECT_TRUE(manager->ExecuteCommand(request, &response).ok());
  return response;
}

DataCenterProto::ExecuteCommandResponse ExecuteQTotalCommand(
    GroupManager* manager, const char* groupName, uint32_t connId, double value) {
  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_name(groupName);
  request.mutable_dst()->set_conn_id(connId);
  request.mutable_dst()->set_tag("Q_CMD");
  request.mutable_value()->set_double_value(value);
  request.set_quality(DataCenterProto::QUALITY_GOOD);
  DataCenterProto::ExecuteCommandResponse response;
  EXPECT_TRUE(manager->ExecuteCommand(request, &response).ok());
  return response;
}

bool WaitForLatestDouble(const FakeDataCenterState& state, uint32_t connId, const char* tag, double expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1) {
      const auto value = PointValueAsDouble(resp.updates(0).value());
      if (value.has_value() && std::fabs(*value - expected) <= 1e-6) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForLatestDoubleWithQuality(
    const FakeDataCenterState& state, uint32_t connId, const char* tag, double expected, DataCenterProto::Quality quality) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1) {
      const auto value = PointValueAsDouble(resp.updates(0).value());
      if (value.has_value() && std::fabs(*value - expected) <= 1e-6 && resp.updates(0).quality() == quality) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForLatestDoubleWithQualityAndTs(
    const FakeDataCenterState& state, uint32_t connId, const char* tag, double expected, DataCenterProto::Quality quality, int64_t tsMs) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1) {
      const auto value = PointValueAsDouble(resp.updates(0).value());
      if (value.has_value() && std::fabs(*value - expected) <= 1e-6 && resp.updates(0).quality() == quality &&
          resp.updates(0).ts_ms() == tsMs) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForLatestDecimal(
    const FakeDataCenterState& state, uint32_t connId, const char* tag,
    std::string_view expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1 &&
        resp.updates(0).value().has_decimal_value() &&
        resp.updates(0).value().decimal_value() == expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForLatestBool(const FakeDataCenterState& state, uint32_t connId, const char* tag, bool expected,
                       std::optional<DataCenterProto::Quality> quality = std::nullopt) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1 && resp.updates(0).value().has_bool_value() &&
        resp.updates(0).value().bool_value() == expected && (!quality || resp.updates(0).quality() == *quality)) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForPublishCount(const FakeDataCenterState& state, uint32_t connId, const char* tag, size_t expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    if (state.GetPublishCount(connId, tag) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForSubscriptionCount(const FakeDataCenterState& state, uint32_t connId, size_t expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    if (state.GetSubscriptionCount(connId) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct TimedValue {
  Clock::time_point at;
  double value;
};

class PublishTrace {
 public:
  void Record(const DataCenterProto::PublishRequest& request, Clock::time_point at) {
    if (request.tag() != "INV1_Q_SET" && request.tag() != "总无功目标" && request.tag() != "电压偏差" &&
        request.tag() != "调节返回值") {
      return;
    }
    const auto value = PointValueAsDouble(request.value());
    if (value.has_value()) {
      std::lock_guard lock(mu_);
      events_[request.tag()].push_back({at, *value});
      cv_.notify_all();
    }
  }

  std::optional<TimedValue> WaitFor(const std::string& tag, size_t index) {
    std::unique_lock lock(mu_);
    if (!cv_.wait_for(lock, 10s, [&] { return events_[tag].size() > index; })) {
      return std::nullopt;
    }
    return events_[tag][index];
  }

  size_t Count(const std::string& tag) {
    std::lock_guard lock(mu_);
    return events_[tag].size();
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::unordered_map<std::string, std::vector<TimedValue>> events_;
};

class AvcCycleTest : public testing::Test {
 protected:
  static constexpr auto kGroupName = "g-avc-cycle";

  AvcCycleTest() {
    manager.setDataCenterStub(stub);
    ON_CALL(*stub, Publish(_, _, _))
        .WillByDefault(Invoke([this](grpc::ClientContext*, const DataCenterProto::PublishRequest& request,
                                     DataCenterProto::Empty*) {
          auto status = state.Publish(request);
          if (status.ok()) {
            trace.Record(request, Clock::now());
            if (request.tag() == "INV1_Q_SET" && injectTargetsOnFirstPublish) {
              injectTargetsOnFirstPublish = false;
              PublishDoublePoint(&state, request.conn_id(), "Q_CMD", 40.0);
              PublishDoublePoint(&state, request.conn_id(), "Q_CMD", 60.0);
              EXPECT_TRUE(WaitForLatestDouble(state, request.conn_id(), "调节返回值", 60.0));
            }
            if (request.tag() == "总无功实测" && injectTargetOnFirstMeasurement) {
              injectTargetOnFirstMeasurement = false;
              PublishDoublePoint(&state, request.conn_id(), "Q_CMD", 60.0);
              // 订阅线程更新命令版本后才发布调节返回值，首轮计算在此等待更新完成。
              EXPECT_TRUE(trace.WaitFor("调节返回值", 1));
            }
          }
          return status;
        }));
  }

  void TearDown() override {
    (void)manager.StopGroup(kGroupName);
  }

  AVCProto::UpsertGroupRequest MakeCyclicGroup(bool voltageMode) {
    auto request = voltageMode ? MakeVoltageGroupReq(kGroupName) : MakeQTotalGroupReq(kGroupName);
    auto* config = request.mutable_config();
    config->mutable_members()->RemoveLast();
    config->set_control_mode(AGVC::kPeriodicAllocation<AVCProto::ControlMode>);
    config->set_calculation_execution_period_seconds(1.0);
    config->set_command_control_period_seconds(4.0);
    return request;
  }

  FakeDataCenterState state;
  PublishTrace trace;
  // 在控制组启动前设置，由控制线程的发布回调独占读写。
  bool injectTargetsOnFirstPublish = false;
  bool injectTargetOnFirstMeasurement = false;
  decltype(MakeStub(&state)) stub = MakeStub(&state);
  GroupManager manager{"AVC"};
};

}  // namespace

// 验证：就地重应用策略不绕过反馈门槛，回远方后不重放切换前的命令。
TEST_F(AvcCycleTest, LocalVoltagePolicyWaitsForFreshVoltageAndReactiveFeedback) {
  auto group = MakeCyclicGroup(true);
  AVCProto::GroupInfo groupInfo;
  ASSERT_TRUE(manager.UpsertGroup(group, &groupInfo).ok());
  const auto connId = groupInfo.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));

  auto request = MakeLocalPolicyRequest(kGroupName);
  AVCProto::LocalVoltagePolicyInfo info;
  EXPECT_EQ(manager.ApplyLocalVoltagePolicy(request, &info).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  DataCenterProto::ExecuteCommandResponse response;
  ASSERT_TRUE(manager.ExecuteCommand(MakeRemoteModeCommand(kGroupName, false), &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(manager.ApplyLocalVoltagePolicy(request, &info).ok());

  std::this_thread::sleep_for(2ms);
  const auto initial = MeasurementTime();
  PublishLocalMeasurement(state, connId, "V_MEAS", 236.0, initial);
  PublishLocalMeasurement(state, connId, "INV1_Q_MEAS", 50.0, initial);
  const auto first = trace.WaitFor("INV1_Q_SET", 0);
  ASSERT_TRUE(first);
  EXPECT_NEAR(first->value, 45.2, 1e-9);
  const auto feedbackDeadline = Clock::now() + 5s;
  while (Clock::now() < feedbackDeadline) {
    ASSERT_TRUE(manager.GetLocalVoltagePolicy(kGroupName, &info).ok());
    if (info.state() == AVCProto::LOCAL_VOLTAGE_POLICY_STATE_WAITING_FEEDBACK) {
      break;
    }
    std::this_thread::sleep_for(10ms);
  }
  ASSERT_EQ(info.state(), AVCProto::LOCAL_VOLTAGE_POLICY_STATE_WAITING_FEEDBACK);
  request.mutable_policy()->mutable_bands(0)->set_upper_voltage("233.9");
  ASSERT_TRUE(manager.ApplyLocalVoltagePolicy(request, &info).ok());
  std::this_thread::sleep_for(2ms);
  PublishLocalMeasurement(state, connId, "V_MEAS", 234.0, MeasurementTime());
  PublishLocalMeasurement(state, connId, "INV1_Q_MEAS", 45.2, initial);
  std::this_thread::sleep_until(first->at + 5200ms);
  EXPECT_EQ(trace.Count("INV1_Q_SET"), 1u);

  PublishLocalMeasurement(state, connId, "INV1_Q_MEAS", 45.2, MeasurementTime());
  const auto second = trace.WaitFor("INV1_Q_SET", 1);
  ASSERT_TRUE(second);
  EXPECT_NEAR(second->value, 42.6, 1e-9);
  EXPECT_GE(second->at - first->at, 4s);

  PublishDoublePoint(&state, connId, "V_CMD", 240.0);
  ASSERT_TRUE(manager.ExecuteCommand(MakeRemoteModeCommand(kGroupName, true), &response).ok());
  ASSERT_TRUE(manager.GetLocalVoltagePolicy(kGroupName, &info).ok());
  EXPECT_EQ(info.state(), AVCProto::LOCAL_VOLTAGE_POLICY_STATE_DISABLED);
  EXPECT_TRUE(info.has_policy());
  std::this_thread::sleep_for(5s);
  EXPECT_EQ(trace.Count("INV1_Q_SET"), 2u);
  PublishLocalMeasurement(state, connId, "V_CMD", 234.3, MeasurementTime());
  const auto remote = trace.WaitFor("INV1_Q_SET", 2);
  ASSERT_TRUE(remote);
  EXPECT_NEAR(remote->value, 75.2, 1e-9);
}

// 验证：应用失败和普通配置更新不覆盖生效策略，持久化恢复不自动接管远方控制。
TEST(AvcGroupManagerTest, LocalVoltagePolicySurvivesFailedSaveAndGroupUpsert) {
  ScopedTempDir temporary;
  const auto dbPath = temporary.path() / "config.db";
  const auto savedDb = temporary.path() / "saved.db";
  constexpr auto groupName = "g-avc-local-persisted";
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  auto groupRequest = MakeVoltageGroupReq(groupName);
  auto policyRequest = MakeLocalPolicyRequest(groupName);
  AVCProto::LocalVoltagePolicyInfo info;
  {
    GroupManager manager("AVC", dbPath);
    manager.setDataCenterStub(stub);
    AVCProto::GroupInfo groupInfo;
    ASSERT_TRUE(manager.UpsertGroup(groupRequest, &groupInfo).ok());
    DataCenterProto::ExecuteCommandResponse response;
    ASSERT_TRUE(manager.ExecuteCommand(MakeRemoteModeCommand(groupName, false), &response).ok());
    ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
    ASSERT_TRUE(manager.ApplyLocalVoltagePolicy(policyRequest, &info).ok());
    std::filesystem::rename(dbPath, savedDb);
    std::filesystem::create_directory(dbPath);
    policyRequest.mutable_policy()->set_kp("3");
    EXPECT_FALSE(manager.ApplyLocalVoltagePolicy(policyRequest, &info).ok());
    ASSERT_TRUE(manager.GetLocalVoltagePolicy(groupName, &info).ok());
    EXPECT_EQ(info.policy().kp(), "2");
    std::filesystem::remove(dbPath);
    std::filesystem::rename(savedDb, dbPath);

    ASSERT_TRUE(manager.StopGroup(groupName).ok());
    groupRequest.set_create_only(false);
    groupRequest.mutable_config()->mutable_local_voltage_policy()->CopyFrom(policyRequest.policy());
    ASSERT_TRUE(manager.UpsertGroup(groupRequest, &groupInfo).ok());
    ASSERT_TRUE(manager.GetLocalVoltagePolicy(groupName, &info).ok());
    EXPECT_EQ(info.policy().kp(), "2");
    ASSERT_TRUE(manager.StopGroup(groupName).ok());
  }
  GroupManager restored("AVC", dbPath);
  restored.setDataCenterStub(stub);
  ASSERT_TRUE(restored.LoadPersistedConfig().ok());
  ASSERT_TRUE(restored.GetLocalVoltagePolicy(groupName, &info).ok());
  EXPECT_EQ(info.policy().kp(), "2");
  EXPECT_EQ(info.state(), AVCProto::LOCAL_VOLTAGE_POLICY_STATE_DISABLED);
  ASSERT_TRUE(restored.StopGroup(groupName).ok());
}

// 验证：create_only UpsertGroup 会向 DataCenter 取/建 conn_id，并在配置合法时自动启动控制组内功能。
TEST(AvcGroupManagerTest, UpsertGroupCreateOnlyReturnsConnIdAndAutoStartsReadyGroup) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);
  auto req = MakeVoltageGroupReq("g-1");

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  EXPECT_NE(info.conn_id(), 0u);
  EXPECT_EQ(info.state(), AVCProto::GROUP_STATE_RUNNING);
  EXPECT_TRUE(state.HasConnection("AVC", "g-1"));
  ASSERT_TRUE(mgr.StopGroup("g-1").ok());
}

// 验证：电压与总无功指令在摘要中仍互斥，成员只通过详情或原有完整列表返回。
TEST(AvcGroupManagerTest, SummaryPreservesBothCommandModesWithoutCopyingMembers) {
  for (const bool voltage : {true, false}) {
    FakeDataCenterState state;
    GroupManager mgr("AVC");
    mgr.setDataCenterStub(MakeStub(&state));
    const auto request = voltage ? MakeVoltageGroupReq("summary") : MakeQTotalGroupReq("summary");
    AVCProto::GroupInfo info;
    ASSERT_TRUE(mgr.UpsertGroup(request, &info).ok());
    AVCProto::ListGroupsResponse list;
    ASSERT_TRUE(mgr.ListGroups(&list, true).ok());
    ASSERT_EQ(list.groups_size(), 1);
    const auto& summary = list.groups(0);
    EXPECT_EQ(summary.config().group_name(), "summary");
    EXPECT_EQ(summary.config().has_voltage_cmd(), voltage);
    EXPECT_EQ(summary.config().has_q_total_cmd(), !voltage);
    EXPECT_EQ(summary.config().voltage_meas().unit(), "pu");
    AVCProto::GroupInfo single;
    ASSERT_TRUE(mgr.GetGroup("summary", &single, true).ok());
    EXPECT_EQ(single.SerializeAsString(), summary.SerializeAsString());
    EXPECT_EQ(summary.state(), info.state());
    EXPECT_EQ(summary.default_points_size(), info.default_points_size());
    EXPECT_EQ(summary.summary_member_count(), 2u);
    EXPECT_TRUE(summary.config().members().empty());
    ASSERT_TRUE(mgr.GetGroup("summary", &info).ok());
    EXPECT_FALSE(info.has_summary_member_count());
    EXPECT_EQ(info.config().members_size(), 2);
    ASSERT_TRUE(mgr.ListGroups(&list).ok());
    ASSERT_EQ(list.groups_size(), 1);
    EXPECT_EQ(list.groups(0).SerializeAsString(), info.SerializeAsString());
    ASSERT_TRUE(mgr.StopGroup("summary").ok());
  }
}

// 验证：Decimal20 总无功命令经过倍率、分配、响应和 DataCenter 发布后仍保持固定 20 位文本。
TEST(AvcGroupManagerTest, DecimalCommandRemainsExactThroughResponseAndPublishing) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);
  auto groupRequest = MakeQTotalGroupReq("g-decimal");
  auto* config = groupRequest.mutable_config();
  config->mutable_q_total_cmd()->mutable_signal()->set_scale_decimal("0.1");
  config->mutable_q_total_cmd()->mutable_signal()->set_offset_decimal("0.2");
  config->mutable_members(0)->set_weight_decimal("1");
  config->mutable_members(1)->set_weight_decimal("2");

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(groupRequest, &info).ok());

  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_name("g-decimal");
  request.mutable_dst()->set_conn_id(info.conn_id());
  request.mutable_dst()->set_tag("Q_CMD");
  request.mutable_value()->set_decimal_value("1.00000000000000000000");
  request.set_quality(DataCenterProto::QUALITY_GOOD);
  DataCenterProto::ExecuteCommandResponse response;
  ASSERT_TRUE(mgr.ExecuteCommand(request, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(response.requested_value_decimal(), "0.30000000000000000000");
  EXPECT_EQ(response.accepted_value_decimal(), "0.30000000000000000000");
  EXPECT_EQ(response.lower_limit_decimal(), "0.00000000000000000000");
  EXPECT_EQ(response.upper_limit_decimal(), "200.00000000000000000000");
  EXPECT_TRUE(WaitForLatestDecimal(
      state, info.conn_id(), "INV1_Q_SET", "0.10000000000000000000"));
  EXPECT_TRUE(WaitForLatestDecimal(
      state, info.conn_id(), "INV2_Q_SET", "0.20000000000000000000"));

  ASSERT_TRUE(mgr.StopGroup("g-decimal").ok());
}

// 验证：总无功指令不能错投到电压组或同名新连接，普通远方与上位机指令共用闭锁状态。
TEST(AvcGroupManagerTest, UpperReactiveSetpointKeepsRemoteBindingAndDirectionBlocks) {
  constexpr auto kGroup = "g-upper-q";
  FakeDataCenterState state;
  GroupManager manager("AVC");
  manager.setDataCenterStub(MakeStub(&state));
  AVCProto::GroupInfo info;
  auto group = MakeQTotalGroupReq(kGroup);
  group.mutable_config()->mutable_members(0)->set_q_min_kvar(-40);
  group.mutable_config()->mutable_members(1)->set_q_min_kvar(-20);
  ASSERT_TRUE(manager.UpsertGroup(group, &info).ok());
  const auto id = info.conn_id();
  auto request = MakeUpperSetpoint(DataCenterProto::AgvcSetpointSpec::REACTIVE_POWER, kGroup, id, "Q_CMD", "kVar", "-60");
  request.mutable_agvc_setpoint_spec()->set_control_mode(info.config().control_mode());
  DataCenterProto::ExecuteCommandResponse response;
  auto stale = request;
  stale.mutable_agvc_setpoint_spec()->set_kind(DataCenterProto::AgvcSetpointSpec::VOLTAGE);
  ASSERT_TRUE(manager.ExecuteCommand(stale, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  stale = request;
  stale.mutable_dst()->set_conn_id(id + 1);
  ASSERT_TRUE(manager.ExecuteCommand(stale, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(state.GetPublishCount(id, "调节返回值"), 0u);

  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED) << response.reason();
  EXPECT_TRUE(WaitForLatestDouble(state, id, "调节返回值", -60));
  EXPECT_TRUE(WaitForLatestBool(state, id, "AVC减闭锁", true, DataCenterProto::QUALITY_GOOD));
  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, id, 0).status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestBool(state, id, "AVC减闭锁", false, DataCenterProto::QUALITY_GOOD));
  request.mutable_value()->set_decimal_value("200");
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestBool(state, id, "AVC增闭锁", true, DataCenterProto::QUALITY_GOOD));
  request.mutable_value()->set_decimal_value("201");
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  EXPECT_EQ(response.reject_code(), DataCenterProto::COMMAND_REJECT_OVER_UPPER_LIMIT);
  EXPECT_TRUE(WaitForLatestDouble(state, id, "调节返回值", 200));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：电压组仅可下发绝对目标电压，回显电压与响应中的总无功目标各自保留原单位。
TEST(AvcGroupManagerTest, UpperVoltageSetpointEchoesVoltageAndReturnsReactivePower) {
  constexpr auto kGroup = "g-upper-voltage";
  FakeDataCenterState state;
  GroupManager manager("AVC");
  manager.setDataCenterStub(MakeStub(&state));
  AVCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeVoltageGroupReq(kGroup), &info).ok());
  const auto id = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, id, 1));
  PublishDoublePoint(&state, id, "V_MEAS", 0.9);
  PublishDoublePoint(&state, id, "INV1_Q_MEAS", 2);
  PublishDoublePoint(&state, id, "INV2_Q_MEAS", 3);
  ASSERT_TRUE(WaitForLatestDouble(state, id, "总无功实测", 5));
  auto request = MakeUpperSetpoint(DataCenterProto::AgvcSetpointSpec::VOLTAGE, kGroup, id, "V_CMD", "pu", "1");
  request.mutable_agvc_setpoint_spec()->set_control_mode(info.config().control_mode());
  request.mutable_agvc_setpoint_spec()->set_delta(true);
  DataCenterProto::ExecuteCommandResponse response;
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  request.mutable_agvc_setpoint_spec()->set_delta(false);
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED) << response.reason();
  EXPECT_EQ(response.accepted_value_decimal(), "15.00000000000000000000");
  EXPECT_TRUE(WaitForLatestDouble(state, id, "调节返回值", 1));
  EXPECT_TRUE(WaitForLatestDouble(state, id, "INV1_Q_SET", 7.5));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：UpsertGroup 返回 AVC 自动生成的默认点列表，供上位机直接发现并配置路由。
TEST(AvcGroupManagerTest, UpsertGroupReturnsDefaultPointInfos) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext*, const DataCenterProto::UpsertConnTagsRequest& request,
                         DataCenterProto::Empty*) {
        EXPECT_NE(request.conn_id(), 0u);
        EXPECT_TRUE(request.replace());
        const std::unordered_set<std::string> tags(request.tags().begin(), request.tags().end());
        EXPECT_TRUE(tags.contains("AVC增闭锁"));
        EXPECT_TRUE(tags.contains("AVC减闭锁"));
        return grpc::Status::OK;
      }));

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-default-points"), &info).ok());
  ASSERT_EQ(info.default_points_size(), 14);

  std::unordered_map<std::string, AVCProto::DefaultPointKind> defaultPoints;
  for (const auto& point : info.default_points()) {
    defaultPoints.emplace(point.tag(), point.kind());
  }
  EXPECT_EQ(defaultPoints["理论可调无功下限"], AVCProto::DEFAULT_POINT_KIND_THEORETICAL_LOWER);
  EXPECT_EQ(defaultPoints["理论可调无功上限"], AVCProto::DEFAULT_POINT_KIND_THEORETICAL_UPPER);
  EXPECT_EQ(defaultPoints["当前可调无功下限"], AVCProto::DEFAULT_POINT_KIND_DYNAMIC_LOWER);
  EXPECT_EQ(defaultPoints["当前可调无功上限"], AVCProto::DEFAULT_POINT_KIND_DYNAMIC_UPPER);
  EXPECT_EQ(defaultPoints["调节返回值"], AVCProto::DEFAULT_POINT_KIND_COMMAND_ECHO);
  EXPECT_EQ(defaultPoints["当前电压"], AVCProto::DEFAULT_POINT_KIND_CURRENT_VOLTAGE);
  EXPECT_EQ(defaultPoints["总无功目标"], AVCProto::DEFAULT_POINT_KIND_TOTAL_Q_TARGET);
  EXPECT_EQ(defaultPoints["总无功实测"], AVCProto::DEFAULT_POINT_KIND_TOTAL_Q_MEAS);
  EXPECT_EQ(defaultPoints["总无功偏差"], AVCProto::DEFAULT_POINT_KIND_TOTAL_Q_ERROR);
  EXPECT_EQ(defaultPoints["电压偏差"], AVCProto::DEFAULT_POINT_KIND_VOLTAGE_ERROR);
  EXPECT_EQ(defaultPoints["AVC功能投入"], AVCProto::DEFAULT_POINT_KIND_FUNCTION_ENABLE);
  EXPECT_EQ(defaultPoints["AVC远方操作"], AVCProto::DEFAULT_POINT_KIND_REMOTE_OPERATION);
  EXPECT_EQ(defaultPoints["AVC增闭锁"], AVCProto::DEFAULT_POINT_KIND_INCREASE_BLOCK);
  EXPECT_EQ(defaultPoints["AVC减闭锁"], AVCProto::DEFAULT_POINT_KIND_DECREASE_BLOCK);
  EXPECT_TRUE(info.function_enabled());
  EXPECT_TRUE(info.remote_enabled());

  ASSERT_TRUE(mgr.StopGroup("g-default-points").ok());
}

// 验证：新建控制组的增减闭锁质量未知，闭锁点拒绝写入且标签不能被用户命令点复用。
TEST(AvcGroupManagerTest, DirectionBlockPointsAreReadOnlyAndInitiallyUnknown) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AVC");
  manager.setDataCenterStub(stub);
  constexpr auto kGroup = "g-block-read-only";
  AVCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeQTotalGroupReq(kGroup), &info).ok());

  for (const char* tag : {"AVC增闭锁", "AVC减闭锁"}) {
    ASSERT_TRUE(WaitForLatestBool(state, info.conn_id(), tag, false, DataCenterProto::QUALITY_BAD));
    const auto response = ExecuteBoolCommand(&manager, kGroup, info.conn_id(), tag, true);
    EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
    EXPECT_EQ(response.reject_code(), DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
    EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), tag, false, DataCenterProto::QUALITY_BAD));

    auto invalid = MakeQTotalGroupReq("g-block-reserved");
    invalid.mutable_config()->mutable_q_total_cmd()->mutable_signal()->set_tag(tag);
    AVCProto::GroupInfo unused;
    EXPECT_EQ(manager.UpsertGroup(invalid, &unused).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：绝对设点到限即发布闭锁，反向解除，停止和重启控制组保留设点且配置替换清除旧判据。
TEST(AvcGroupManagerTest, DirectionBlocksTrackPublishedTargetsAndGroupLifecycle) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AVC");
  manager.setDataCenterStub(stub);
  constexpr auto kGroup = "g-block-lifecycle";
  auto request = MakeQTotalGroupReq(kGroup);
  request.mutable_config()->mutable_members(0)->set_q_min_kvar(-40.0);
  request.mutable_config()->mutable_members(1)->set_q_min_kvar(-20.0);
  AVCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();

  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, connId, 200.0).status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestBool(state, connId, "AVC增闭锁", true, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", false, DataCenterProto::QUALITY_GOOD));
  const auto rejected = ExecuteQTotalCommand(&manager, kGroup, connId, 201.0);
  EXPECT_EQ(rejected.reject_code(), DataCenterProto::COMMAND_REJECT_OVER_UPPER_LIMIT);
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC增闭锁", true, DataCenterProto::QUALITY_GOOD));

  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, connId, -60.0).status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", true, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC增闭锁", false, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", true, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StartGroup(kGroup).ok());
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", true, DataCenterProto::QUALITY_GOOD));

  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, connId, 0.0).status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", false, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  request.set_create_only(false);
  request.mutable_config()->mutable_members(0)->set_q_max_kvar(80.0);
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_EQ(info.conn_id(), connId);
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC增闭锁", false, DataCenterProto::QUALITY_BAD));
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", false, DataCenterProto::QUALITY_BAD));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：首次发布失败保持未知，后续失败保留该成员上次成功设点，失败目标不能提前置闭锁。
TEST(AvcGroupManagerTest, DirectionBlocksIgnoreUnpublishedMemberTargets) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AVC");
  manager.setDataCenterStub(stub);
  constexpr auto kGroup = "g-block-publish-failure";
  AVCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeQTotalGroupReq(kGroup), &info).ok());
  const auto connId = info.conn_id();

  state.FailPublishForTag("INV2_Q_SET");
  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, connId, 200.0).status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV1_Q_SET", 100.0));
  EXPECT_GT(state.GetFailedPublishCount(connId, "INV2_Q_SET"), 0u);
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC增闭锁", false, DataCenterProto::QUALITY_BAD));
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", false, DataCenterProto::QUALITY_BAD));

  state.AllowPublishForTag("INV2_Q_SET");
  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, connId, 200.0).status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestBool(state, connId, "AVC增闭锁", true, DataCenterProto::QUALITY_GOOD));

  state.FailPublishForTag("INV2_Q_SET");
  const auto failedCount = state.GetFailedPublishCount(connId, "INV2_Q_SET");
  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, connId, 0.0).status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_GT(state.GetFailedPublishCount(connId, "INV2_Q_SET"), failedCount);
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV1_Q_SET", 0.0));
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV2_Q_SET", 100.0));
  ASSERT_TRUE(WaitForLatestBool(state, connId, "AVC增闭锁", false, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", false, DataCenterProto::QUALITY_GOOD));

  state.AllowPublishForTag("INV2_Q_SET");
  ASSERT_EQ(ExecuteQTotalCommand(&manager, kGroup, connId, 0.0).status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AVC减闭锁", true, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：AVC 功能投入与远方操作控制点接受 BOOL 命令、发布当前状态，并对普通目标命令执行门控。
TEST(AvcGroupManagerTest, ControlStateCommandsPublishStateAndGateTargetCommands) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-control-state"), &info).ok());
  ASSERT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC功能投入", true));
  ASSERT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC远方操作", true));

  DataCenterProto::ExecuteCommandRequest disableFunction;
  disableFunction.mutable_dst()->set_conn_name("g-control-state");
  disableFunction.mutable_dst()->set_tag("AVC功能投入");
  disableFunction.mutable_value()->set_bool_value(false);
  DataCenterProto::ExecuteCommandResponse response;
  ASSERT_TRUE(mgr.ExecuteCommand(disableFunction, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC功能投入", false));

  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));
  PublishDoublePoint(&state, info.conn_id(), "V_CMD", 1.0);
  PublishDoublePoint(&state, info.conn_id(), "V_MEAS", 0.9);
  PublishDoublePoint(&state, info.conn_id(), "INV1_Q_MEAS", 0.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_Q_MEAS", 0.0);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "当前电压", 0.9));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "总无功实测", 0.0));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "总无功目标"), 0u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_Q_SET"), 0u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_Q_SET"), 0u);

  DataCenterProto::ExecuteCommandRequest target;
  target.mutable_dst()->set_conn_name("g-control-state");
  target.mutable_dst()->set_tag("V_CMD");
  target.mutable_value()->set_double_value(1.0);
  ASSERT_TRUE(mgr.ExecuteCommand(target, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(response.reason(), "AVC 功能未投入");

  DataCenterProto::ExecuteCommandRequest disableRemote;
  disableRemote.mutable_dst()->set_conn_name("g-control-state");
  disableRemote.mutable_dst()->set_tag("AVC远方操作");
  disableRemote.mutable_value()->set_bool_value(false);
  ASSERT_TRUE(mgr.ExecuteCommand(disableRemote, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC远方操作", false));

  AVCProto::GroupInfo summary;
  ASSERT_TRUE(mgr.GetGroup("g-control-state", &summary, true).ok());
  EXPECT_EQ(summary.state(), AVCProto::GROUP_STATE_RUNNING);
  EXPECT_FALSE(summary.function_enabled());
  EXPECT_FALSE(summary.remote_enabled());
  EXPECT_EQ(summary.conn_id(), info.conn_id());
  EXPECT_EQ(summary.config().group_name(), "g-control-state");
  EXPECT_EQ(summary.config().voltage_meas().unit(), "pu");
  EXPECT_TRUE(summary.config().members().empty());

  DataCenterProto::ExecuteCommandRequest enableFunction;
  enableFunction.mutable_dst()->set_conn_name("g-control-state");
  enableFunction.mutable_dst()->set_tag("AVC功能投入");
  enableFunction.mutable_value()->set_bool_value(true);
  ASSERT_TRUE(mgr.ExecuteCommand(enableFunction, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(response.reason(), "AVC 当前不允许远方操作");

  ASSERT_TRUE(mgr.StopGroup("g-control-state").ok());
  ASSERT_TRUE(mgr.GetGroup("g-control-state", &summary, true).ok());
  EXPECT_EQ(summary.state(), AVCProto::GROUP_STATE_STOPPED);
}

// 验证：AVC 控制组重启或幂等启动时保留运行态控制状态并重新发布 BOOL 状态点。
TEST(AvcGroupManagerTest, RestartAndIdempotentStartRepublishRuntimeControlStates) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-control-restart"), &info).ok());
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AVC功能投入", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AVC远方操作", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(mgr.StopGroup("g-control-restart").ok());

  const auto functionPublishCount = state.GetPublishCount(info.conn_id(), "AVC功能投入");
  const auto remotePublishCount = state.GetPublishCount(info.conn_id(), "AVC远方操作");
  ASSERT_TRUE(mgr.StartGroup("g-control-restart").ok());
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "AVC功能投入", functionPublishCount + 1));
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "AVC远方操作", remotePublishCount + 1));
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC功能投入", false));
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC远方操作", false));

  const auto runningFunctionPublishCount = state.GetPublishCount(info.conn_id(), "AVC功能投入");
  const auto runningRemotePublishCount = state.GetPublishCount(info.conn_id(), "AVC远方操作");
  ASSERT_TRUE(mgr.StartGroup("g-control-restart").ok());
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "AVC功能投入", runningFunctionPublishCount + 1));
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "AVC远方操作", runningRemotePublishCount + 1));

  AVCProto::GroupInfo current;
  ASSERT_TRUE(mgr.GetGroup("g-control-restart", &current).ok());
  EXPECT_FALSE(current.function_enabled());
  EXPECT_FALSE(current.remote_enabled());
  ASSERT_TRUE(mgr.StopGroup("g-control-restart").ok());
}

// 验证：默认限值点会注册到 DataCenter 标签注册表并在不可控缺测时先发布 BAD 质量，量测到来后转为 GOOD。
TEST(AvcGroupManagerTest, UpsertGroupRegistersAndPublishesDefaultLimitPoints) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);
  auto req = MakeVoltageGroupReq("g-default-limit");
  req.mutable_config()->mutable_members(0)->set_controllable(false);
  req.mutable_config()->mutable_members(1)->set_q_min_kvar(10.0);
  req.mutable_config()->mutable_members(1)->set_q_max_kvar(80.0);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_NE(info.conn_id(), 0u);

  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "理论可调无功下限", 10.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "理论可调无功上限", 80.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调无功下限", 10.0, DataCenterProto::QUALITY_BAD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调无功上限", 80.0, DataCenterProto::QUALITY_BAD));

  PublishDoublePoint(&state, info.conn_id(), "INV1_Q_MEAS", 20.0);
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调无功下限", 30.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调无功上限", 100.0, DataCenterProto::QUALITY_GOOD));

  ASSERT_TRUE(mgr.StopGroup("g-default-limit").ok());
}

// 验证：目标电压模式在输入点更新后会发布当前电压、总无功结果点和工程量口径的成员无功设定。
TEST(AvcGroupManagerTest, VoltageModePublishesTelemetryAndMemberSetpoints) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  auto groupReq = MakeVoltageGroupReq("g-voltage");
  groupReq.mutable_config()->mutable_members(0)->mutable_q_set()->mutable_signal()->set_scale(2.0);
  groupReq.mutable_config()->mutable_members(0)->mutable_q_set()->mutable_signal()->set_offset(5.0);
  groupReq.mutable_config()->mutable_members(1)->mutable_q_set()->mutable_signal()->set_scale(2.0);
  groupReq.mutable_config()->mutable_members(1)->mutable_q_set()->mutable_signal()->set_offset(5.0);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(groupReq, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  PublishDoublePoint(&state, info.conn_id(), "V_CMD", 1.0);
  PublishDoublePoint(&state, info.conn_id(), "V_MEAS", 0.9);
  PublishDoublePoint(&state, info.conn_id(), "INV1_Q_MEAS", 0.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_Q_MEAS", 0.0);

  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "当前电压", 0.9));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "总无功实测", 0.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "总无功目标", 10.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "总无功偏差", 10.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "电压偏差", 0.1));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_Q_SET", 5.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_Q_SET", 5.0));

  ASSERT_TRUE(mgr.StopGroup("g-voltage").ok());
}

// 验证：重复下发相同目标电压命令时仍应重新触发目标电压控制分配。
TEST(AvcGroupManagerTest, VoltageModeRepeatedSameCommandRetriggersMemberSetpointPublish) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-voltage-repeat"), &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  PublishDoublePoint(&state, info.conn_id(), "V_CMD", 1.0);
  PublishDoublePoint(&state, info.conn_id(), "V_MEAS", 0.9);
  PublishDoublePoint(&state, info.conn_id(), "INV1_Q_MEAS", 0.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_Q_MEAS", 0.0);

  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_Q_SET", 5.0));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_Q_SET", 5.0));

  const auto inv1PublishCount = state.GetPublishCount(info.conn_id(), "INV1_Q_SET");
  const auto inv2PublishCount = state.GetPublishCount(info.conn_id(), "INV2_Q_SET");

  PublishDoublePoint(&state, info.conn_id(), "V_CMD", 1.0);

  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV1_Q_SET", inv1PublishCount + 1));
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV2_Q_SET", inv2PublishCount + 1));

  ASSERT_TRUE(mgr.StopGroup("g-voltage-repeat").ok());
}

// 验证：目标和量测不再更新时，死区外的持续电压偏差仍按周期计算。
TEST_F(AvcCycleTest, VoltageCycleRecalculatesWithoutNewInput) {
  auto request = MakeCyclicGroup(true);
  request.mutable_config()->mutable_voltage_control()->set_deadband(0.01);
  AVCProto::GroupInfo info;
  const auto status = manager.UpsertGroup(request, &info);
  ASSERT_TRUE(status.ok()) << status.error_message();
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  PublishDoublePoint(&state, info.conn_id(), "V_MEAS", 0.9);
  PublishDoublePoint(&state, info.conn_id(), "INV1_Q_MEAS", 0.0);
  PublishDoublePoint(&state, info.conn_id(), "V_CMD", 1.0);
  const auto firstSetpoint = trace.WaitFor("INV1_Q_SET", 0);
  ASSERT_TRUE(firstSetpoint);
  EXPECT_NEAR(firstSetpoint->value, 10.0, 1e-9);

  const auto firstError = trace.WaitFor("电压偏差", 0);
  const auto secondError = trace.WaitFor("电压偏差", 1);
  ASSERT_TRUE(firstError);
  ASSERT_TRUE(secondError);
  EXPECT_NEAR(firstError->value, 0.1, 1e-9);
  EXPECT_NEAR(secondError->value, firstError->value, 1e-9);
  // 用结果点观察计算时允许少量发布耗时差与线程调度延迟。
  EXPECT_GE(secondError->at - firstError->at, 950ms);
  EXPECT_LT(secondError->at - firstError->at, 2s);
}

// 验证：成员发布返回前收到多个新目标时，下一轮仍遵守命令间隔并只下发最新目标。
TEST_F(AvcCycleTest, NewTargetsDuringPublishKeepCommandInterval) {
  injectTargetsOnFirstPublish = true;
  AVCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeCyclicGroup(false), &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));
  PublishDoublePoint(&state, info.conn_id(), "INV1_Q_MEAS", 0.0);
  PublishDoublePoint(&state, info.conn_id(), "Q_CMD", 20.0);

  const auto first = trace.WaitFor("INV1_Q_SET", 0);
  const auto second = trace.WaitFor("INV1_Q_SET", 1);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_NEAR(first->value, 20.0, 1e-9);
  EXPECT_NEAR(second->value, 60.0, 1e-9);
  EXPECT_GE(second->at - first->at, 4s);
}

// 验证：首轮输出前收到新命令，立即重算且首次总目标和成员设定均使用最新命令。
TEST_F(AvcCycleTest, FirstCalculationRetriesWhenCommandChangesBeforeOutput) {
  constexpr auto calculationPeriod = 6s;
  injectTargetOnFirstMeasurement = true;
  auto request = MakeCyclicGroup(false);
  request.mutable_config()->set_calculation_execution_period_seconds(calculationPeriod.count());
  AVCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  // 使用绝对总无功命令触发首轮，避免量测提前唤醒控制线程。
  PublishDoublePoint(&state, info.conn_id(), "Q_CMD", 20.0);
  const auto latestCommand = trace.WaitFor("调节返回值", 1);
  ASSERT_TRUE(latestCommand);
  EXPECT_NEAR(latestCommand->value, 60.0, 1e-9);

  const auto firstTarget = trace.WaitFor("总无功目标", 0);
  ASSERT_TRUE(firstTarget);
  EXPECT_NEAR(firstTarget->value, 60.0, 1e-9);
  EXPECT_GE(firstTarget->at, latestCommand->at);

  const auto firstSetpoint = trace.WaitFor("INV1_Q_SET", 0);
  ASSERT_TRUE(firstSetpoint);
  EXPECT_NEAR(firstSetpoint->value, 60.0, 1e-9);
  EXPECT_LT(firstSetpoint->at - latestCommand->at, calculationPeriod);
}

// 验证：停组后保存新周期并启动，首轮不等待完整周期，后续按新周期计算和限频。
TEST_F(AvcCycleTest, RestartUsesUpdatedCalculationAndCommandPeriods) {
  auto request = MakeCyclicGroup(false);
  AVCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  PublishDoublePoint(&state, connId, "INV1_Q_MEAS", 0.0);
  PublishDoublePoint(&state, connId, "Q_CMD", 20.0);
  const auto initial = trace.WaitFor("INV1_Q_SET", 0);
  ASSERT_TRUE(initial);
  EXPECT_NEAR(initial->value, 20.0, 1e-9);
  ASSERT_TRUE(manager.StopGroup(kGroupName).ok());
  const auto previousSetpoints = trace.Count("INV1_Q_SET");
  const auto previousCalculations = trace.Count("总无功目标");

  PublishDoublePoint(&state, connId, "Q_CMD", 40.0);
  request.set_create_only(false);
  request.mutable_config()->set_calculation_execution_period_seconds(3.0);
  request.mutable_config()->set_command_control_period_seconds(6.0);
  const auto restartedAt = Clock::now();
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_EQ(info.conn_id(), connId);
  ASSERT_TRUE(manager.StartGroup(kGroupName).ok());
  const auto firstAfterRestart = trace.WaitFor("INV1_Q_SET", previousSetpoints);
  ASSERT_TRUE(firstAfterRestart);
  EXPECT_NEAR(firstAfterRestart->value, 40.0, 1e-9);
  EXPECT_LT(firstAfterRestart->at - restartedAt, 3s);

  PublishDoublePoint(&state, connId, "Q_CMD", 60.0);
  const auto firstCalculation = trace.WaitFor("总无功目标", previousCalculations);
  const auto secondCalculation = trace.WaitFor("总无功目标", previousCalculations + 1);
  ASSERT_TRUE(firstCalculation);
  ASSERT_TRUE(secondCalculation);
  EXPECT_NEAR(firstCalculation->value, 40.0, 1e-9);
  EXPECT_NEAR(secondCalculation->value, 60.0, 1e-9);
  EXPECT_GE(secondCalculation->at - firstCalculation->at, 2950ms);
  EXPECT_LT(secondCalculation->at - firstCalculation->at, 4500ms);

  const auto secondAfterRestart = trace.WaitFor("INV1_Q_SET", previousSetpoints + 1);
  ASSERT_TRUE(secondAfterRestart);
  EXPECT_NEAR(secondAfterRestart->value, 60.0, 1e-9);
  EXPECT_GE(secondAfterRestart->at - firstAfterRestart->at, 6s);
}

// 验证：总无功模式在命令更新后会发布总无功结果点，但不会发布电压偏差点。
TEST(AvcGroupManagerTest, QTotalModePublishesReactiveTelemetryWithoutVoltageError) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeQTotalGroupReq("g-q"), &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  PublishDoublePoint(&state, info.conn_id(), "Q_CMD", 20.0);
  PublishDoublePoint(&state, info.conn_id(), "V_MEAS", 0.98);
  PublishDoublePoint(&state, info.conn_id(), "INV1_Q_MEAS", 2.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_Q_MEAS", 3.0);

  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "当前电压", 0.98));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "总无功实测", 5.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "总无功目标", 20.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "总无功偏差", 15.0));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "电压偏差"), 0u);

  ASSERT_TRUE(mgr.StopGroup("g-q").ok());
}

// 验证：命令点更新会将工程量回显到“调节返回值”默认点，并保留质量与时间戳。
TEST(AvcGroupManagerTest, CommandEchoPublishesEngineeringValueQualityAndTimestamp) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  auto groupReq = MakeQTotalGroupReq("g-echo");
  groupReq.mutable_config()->mutable_q_total_cmd()->mutable_signal()->set_scale(2.0);
  groupReq.mutable_config()->mutable_q_total_cmd()->mutable_signal()->set_offset(5.0);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(groupReq, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  DataCenterProto::PublishRequest req;
  req.set_conn_id(info.conn_id());
  req.set_tag("Q_CMD");
  req.mutable_value()->set_int_value(12);
  req.set_quality(DataCenterProto::QUALITY_BAD);
  req.set_ts_ms(123456);
  ASSERT_TRUE(state.Publish(req).ok());

  EXPECT_TRUE(WaitForLatestDoubleWithQualityAndTs(
      state, info.conn_id(), "调节返回值", 29.0, DataCenterProto::QUALITY_BAD, 123456));

  ASSERT_TRUE(mgr.StopGroup("g-echo").ok());
}

// 验证：RenameGroup 成功后保留 conn_id，旧名字失效，新名字可继续查询。
TEST(AvcGroupManagerTest, RenameGroupKeepsConnId) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);
  auto req = MakeVoltageGroupReq("g-old");

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-old").ok());

  AVCProto::GroupInfo renamed;
  ASSERT_TRUE(mgr.RenameGroup("g-old", "g-new", &renamed).ok());
  EXPECT_EQ(renamed.conn_id(), info.conn_id());
  EXPECT_FALSE(state.HasConnection("AVC", "g-old"));
  EXPECT_TRUE(state.HasConnection("AVC", "g-new"));
}

// 验证：RenameGroup 在 old_group_name 与 new_group_name 相同时按幂等返回当前 GroupInfo。
TEST(AvcGroupManagerTest, RenameGroupSameNameIsIdempotent) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-idempotent"), &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-idempotent").ok());

  AVCProto::GroupInfo renamed;
  ASSERT_TRUE(mgr.RenameGroup("g-idempotent", "g-idempotent", &renamed).ok());
  EXPECT_EQ(renamed.conn_id(), info.conn_id());
  EXPECT_EQ(renamed.config().group_name(), "g-idempotent");
  EXPECT_EQ(renamed.state(), AVCProto::GROUP_STATE_STOPPED);
  EXPECT_TRUE(state.HasConnection("AVC", "g-idempotent"));
}

// 验证：运行态不允许 RenameGroup。
TEST(AvcGroupManagerTest, RenameGroupRejectsRunningGroup) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-running"), &info).ok());

  AVCProto::GroupInfo renamed;
  auto status = mgr.RenameGroup("g-running", "g-running-2", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  ASSERT_TRUE(mgr.StopGroup("g-running").ok());
}

// 验证：待删除态不允许 RenameGroup。
TEST(AvcGroupManagerTest, RenameGroupRejectsPendingDeleteGroup) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("g-pending");
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-pending"), &info).ok());
  auto deleteStatus = mgr.DeleteGroup("g-pending");
  ASSERT_EQ(deleteStatus.error_code(), grpc::StatusCode::INTERNAL);

  AVCProto::GroupInfo renamed;
  auto status = mgr.RenameGroup("g-pending", "g-pending-2", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：RenameGroup 的目标组名已存在时返回 ALREADY_EXISTS。
TEST(AvcGroupManagerTest, RenameGroupRejectsExistingTargetName) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo infoA;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-a"), &infoA).ok());
  ASSERT_TRUE(mgr.StopGroup("g-a").ok());

  AVCProto::GroupInfo infoB;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-b"), &infoB).ok());
  ASSERT_TRUE(mgr.StopGroup("g-b").ok());

  AVCProto::GroupInfo renamed;
  auto status = mgr.RenameGroup("g-a", "g-b", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：RenameGroup 在旧控制组不存在时返回 NOT_FOUND。
TEST(AvcGroupManagerTest, RenameGroupReturnsNotFoundWhenOldGroupMissing) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo renamed;
  auto status = mgr.RenameGroup("missing-group", "missing-group-2", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：DeleteGroup 会调用 DataCenter.DeleteConnection，并移除本地 group 配置。
TEST(AvcGroupManagerTest, DeleteGroupCallsDataCenterDeleteAndRemovesLocal) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-del"), &info).ok());
  ASSERT_TRUE(state.HasConnection("AVC", "g-del"));

  ASSERT_TRUE(mgr.DeleteGroup("g-del").ok());
  EXPECT_FALSE(state.HasConnection("AVC", "g-del"));

  AVCProto::GroupInfo got;
  auto status = mgr.GetGroup("g-del", &got);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：当 DataCenter 删除失败时，DeleteGroup 标记 PENDING_DELETE 且保留本地配置以便重试。
TEST(AvcGroupManagerTest, DeleteGroupFailureMarksPendingDeleteAndKeepsLocal) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("g-fail");
  auto stub = MakeStub(&state);

  GroupManager mgr("AVC");
  mgr.setDataCenterStub(stub);

  AVCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeVoltageGroupReq("g-fail"), &info).ok());

  auto status = mgr.DeleteGroup("g-fail");
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INTERNAL);

  AVCProto::GroupInfo got;
  ASSERT_TRUE(mgr.GetGroup("g-fail", &got).ok());
  EXPECT_EQ(got.state(), AVCProto::GROUP_STATE_PENDING_DELETE);
  EXPECT_FALSE(got.last_error().empty());
}

// 验证：持久化恢复后会重新取回 conn_id，并自动启动满足条件的控制组。
TEST(AvcGroupManagerTest, LoadPersistedConfigRestoresConnIdAndAutoStartsGroup) {
  ScopedTempDir tempDir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto configDbPath = tempDir.path() / "conf/config.db";
  std::filesystem::create_directories(configDbPath.parent_path());

  {
    GroupManager writer("AVC", configDbPath);
    writer.setDataCenterStub(stub);

    AVCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(MakeVoltageGroupReq("g-restore"), &info).ok());
    ASSERT_TRUE(writer.StopGroup("g-restore").ok());
  }

  GroupManager reader("AVC", configDbPath);
  reader.setDataCenterStub(stub);
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());

  AVCProto::GroupInfo info;
  ASSERT_TRUE(reader.GetGroup("g-restore", &info).ok());
  EXPECT_EQ(info.state(), AVCProto::GROUP_STATE_RUNNING);
  EXPECT_TRUE(info.function_enabled());
  EXPECT_TRUE(info.remote_enabled());
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC功能投入", true));
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AVC远方操作", true));
  ASSERT_TRUE(reader.StopGroup("g-restore").ok());
}
