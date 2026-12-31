#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "AGCDefaultPoints.h"
#include "AGCGroupManager.h"
#include "AgcWriteRegistry.h"
#include "DataCenter_mock.grpc.pb.h"
#include "mskdsp/AgvcControlMode.hpp"
#include "support/AgvcSetpoint.hpp"
#include "support/FakeDataCenter.hpp"

namespace AGC {

// 平移本轮观察和成员发布记录，仍由正常控制路径处理到期和去重。
struct GroupManagerTestAccess {
  static void AdvanceSetpointTime(GroupManager &manager, const char *name, std::chrono::seconds elapsed) {
    std::lock_guard lock(manager.mu_);
    auto &group = manager.groupsByName_.at(name);
    group.powerFeedback.startedAt -= elapsed;
    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    for (auto &member : group.powerFeedback.members) {
      if (member.sentAtMs > 0) member.sentAtMs -= elapsedMs;
      if (member.observedAtMs > 0) member.observedAtMs -= elapsedMs;
      if (member.beforeAtMs > 0) member.beforeAtMs -= elapsedMs;
    }
    for (auto &publishedAt : group.lastMemberSetpointPublishedAt) publishedAt -= elapsed;
  }

  static size_t ReceivedFeedback(GroupManager &manager, const char *name) {
    std::lock_guard lock(manager.mu_);
    return manager.groupsByName_.at(name).powerFeedback.received;
  }
};

}  // AGC 命名空间结束

// 通信输入使用源采集时间，不能把旧快照当成新心跳。
static void PublishCommunication(FakeDataCenterState *state, uint32_t connId,
                                 const char *tag, int value,
                                 DataCenterProto::Quality quality = DataCenterProto::QUALITY_GOOD,
                                 int64_t ageMs = 0) {
  DataCenterProto::PublishRequest request;
  request.set_conn_id(connId);
  request.set_tag(tag);
  request.mutable_value()->set_int_value(value);
  request.set_quality(quality);
  request.set_ts_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count() - ageMs);
  ASSERT_TRUE(state->Publish(request).ok());
}

namespace {
using AGC::GroupManager;

using ::testing::_;
using ::testing::Invoke;

// 异步等待预算：CI 上 ctest 会并行执行多个测试，被等待的工作线程可能被延迟调度，
// 因此给出较宽的轮询预算（500 次 × 10ms = 5s）来容忍调度延迟；它只影响"等多久"，
// 条件始终不满足时仍然判定失败，不改变任何断言语义。
constexpr int kAsyncWaitIterations = 500;

// 用显式屏障控制订阅注册时序；超时只防止测试挂起，不靠延迟制造竞态。
class InputSubscriptionBarrier {
public:
  void ArriveAndWait() {
    std::unique_lock<std::mutex> lock(mu_);
    arrived_ = true;
    cv_.notify_all();
    cv_.wait(lock, [this] { return released_; });
  }

  bool WaitForArrival() {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::seconds(5), [this] { return arrived_; });
  }

  void Release() {
    std::lock_guard<std::mutex> lock(mu_);
    released_ = true;
    cv_.notify_all();
  }

  void WaitForRelease() {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::seconds(5), [this] { return released_; });
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool arrived_{false};
  bool released_{false};
};

class ScopedTempDir {
public:
  ScopedTempDir() {
    auto base = std::filesystem::current_path();
    auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    path_ = base / ("agc_group_manager_test_tmp_" + std::to_string(ts));
    std::filesystem::create_directories(path_);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path &path() const {
    return path_;
  }

private:
  std::filesystem::path path_;
};

AGCProto::UpsertGroupRequest MakeGroupReq(const char *groupName) {
  AGCProto::UpsertGroupRequest req;
  req.set_create_only(true);
  auto *cfg = req.mutable_config();
  cfg->set_group_name(groupName);
  cfg->mutable_p_cmd()->mutable_signal()->set_tag("P_CMD");
  cfg->mutable_p_cmd()->mutable_signal()->set_unit("kW");
  cfg->mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);

  cfg->mutable_outputs()->mutable_p_total_meas()->set_tag("P_TOTAL");
  cfg->mutable_outputs()->mutable_p_total_meas()->set_unit("kW");

  auto *inv1 = cfg->add_members();
  inv1->set_member_name("inv-1");
  inv1->set_controllable(true);
  inv1->set_capacity_kw(50);
  inv1->set_weight(50);
  inv1->mutable_p_meas()->set_tag("INV1_P_MEAS");
  inv1->mutable_p_meas()->set_unit("kW");
  inv1->mutable_p_set()->mutable_signal()->set_tag("INV1_P_SET");
  inv1->mutable_p_set()->mutable_signal()->set_unit("kW");
  inv1->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);

  auto *inv2 = cfg->add_members();
  inv2->set_member_name("inv-2");
  inv2->set_controllable(true);
  inv2->set_capacity_kw(100);
  inv2->set_weight(100);
  inv2->mutable_p_meas()->set_tag("INV2_P_MEAS");
  inv2->mutable_p_meas()->set_unit("kW");
  inv2->mutable_p_set()->mutable_signal()->set_tag("INV2_P_SET");
  inv2->mutable_p_set()->mutable_signal()->set_unit("kW");
  inv2->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);

  return req;
}

AGCProto::UpsertGroupRequest MakeFourMemberGroupReq(const char *groupName) {
  auto req = MakeGroupReq(groupName);
  auto *config = req.mutable_config();
  config->clear_members();
  config->mutable_outputs()->mutable_p_total_meas()->set_scale(2.0);
  config->mutable_outputs()->mutable_p_total_meas()->set_offset(5.0);

  constexpr const char *kMeasTags[] = {
      "INV1_P_MEAS", "INV2_P_MEAS", "INV3_P_MEAS", "INV4_P_MEAS"};
  constexpr const char *kSetTags[] = {
      "INV1_P_SET", "INV2_P_SET", "INV3_P_SET", "INV4_P_SET"};
  constexpr const char *kMemberNames[] = {"inv-1", "inv-2", "inv-3", "inv-4"};
  for (int index = 0; index < 4; ++index) {
    auto *member = config->add_members();
    member->set_member_name(kMemberNames[index]);
    member->set_controllable(true);
    member->set_capacity_kw(150.0);
    member->set_weight(1.0);
    member->mutable_p_meas()->set_tag(kMeasTags[index]);
    member->mutable_p_meas()->set_unit("kW");
    member->mutable_p_set()->mutable_signal()->set_tag(kSetTags[index]);
    member->mutable_p_set()->mutable_signal()->set_unit("kW");
    member->mutable_p_set()->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
  }
  return req;
}

void PublishDoublePoint(FakeDataCenterState *state, uint32_t connId, const char *tag, double value,
                        int64_t tsMs = 0) {
  ASSERT_NE(state, nullptr);
  DataCenterProto::PublishRequest req;
  req.set_conn_id(connId);
  req.set_tag(tag);
  req.mutable_value()->set_double_value(value);
  req.set_quality(DataCenterProto::QUALITY_GOOD);
  req.set_ts_ms(tsMs);
  ASSERT_TRUE(state->Publish(req).ok());
}

void PublishDecimalPoint(FakeDataCenterState *state, uint32_t connId, const char *tag, std::string value) {
  ASSERT_NE(state, nullptr);
  DataCenterProto::PublishRequest req;
  req.set_conn_id(connId);
  req.set_tag(tag);
  req.mutable_value()->set_decimal_value(std::move(value));
  req.set_quality(DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(state->Publish(req).ok());
}

void PublishBoolPoint(FakeDataCenterState *state, uint32_t connId, const char *tag, bool value,
                      DataCenterProto::Quality quality = DataCenterProto::QUALITY_GOOD) {
  DataCenterProto::PublishRequest req;
  req.set_conn_id(connId);
  req.set_tag(tag);
  req.mutable_value()->set_bool_value(value);
  req.set_quality(quality);
  ASSERT_TRUE(state->Publish(req).ok());
}

bool PointValueToDoubleForTest(const DataCenterProto::PointValue &value, double *out) {
  if (out == nullptr) {
    return false;
  }
  if (value.has_double_value()) {
    *out = value.double_value();
    return true;
  }
  if (!value.has_decimal_value()) {
    return false;
  }
  auto decimal = mskdsp::numeric::Decimal20::Parse(value.decimal_value());
  if (!decimal.has_value()) {
    return false;
  }
  auto boundary = decimal->ToDouble();
  if (!boundary.has_value()) {
    return false;
  }
  *out = *boundary;
  return true;
}

bool WaitForLatestDecimal(const FakeDataCenterState &state, uint32_t connId, const char *tag, std::string_view expected) {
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

bool WaitForLatestDouble(const FakeDataCenterState &state, uint32_t connId, const char *tag, double expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    double actual = 0.0;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1 &&
        PointValueToDoubleForTest(resp.updates(0).value(), &actual)) {
      if (std::fabs(actual - expected) <= 1e-6) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

using ControlPublishCounts = std::array<size_t, 3>;

ControlPublishCounts CaptureControlPublishCounts(const FakeDataCenterState &state, uint32_t connId) {
  return {state.GetPublishCount(connId, "P_TOTAL"),
          state.GetPublishCount(connId, "INV1_P_SET"),
          state.GetPublishCount(connId, "INV2_P_SET")};
}

// 最终值断言完成后，等待启动产生的事件发布收敛再记录基线，避免将快照中间发布误算成周期重发。
bool WaitForInitialPublishCountsToSettle(
    const FakeDataCenterState &state, uint32_t connId, ControlPublishCounts *counts) {
  auto latest = CaptureControlPublishCounts(state, connId);
  auto stableSince = std::chrono::steady_clock::now();
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto current = CaptureControlPublishCounts(state, connId);
    if (current != latest) {
      latest = current;
      stableSince = std::chrono::steady_clock::now();
    } else if (std::chrono::steady_clock::now() - stableSince >= std::chrono::milliseconds(100)) {
      *counts = current;
      return true;
    }
  }
  return false;
}

bool WaitForLatestBool(const FakeDataCenterState &state, uint32_t connId, const char *tag, bool expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1 && resp.updates(0).value().has_bool_value() &&
        resp.updates(0).value().bool_value() == expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForLatestBoolWithQuality(const FakeDataCenterState &state, uint32_t connId,
                                  const char *tag, bool expected, DataCenterProto::Quality quality) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest request;
    request.set_conn_id(connId);
    request.add_tags(tag);
    DataCenterProto::GetLatestResponse response;
    if (state.GetLatest(request, &response).ok() && response.updates_size() == 1 &&
        response.updates(0).value().has_bool_value() &&
        response.updates(0).value().bool_value() == expected &&
        response.updates(0).quality() == quality) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

// 同步命令应答时两点必须已生效，一次读取快照，不轮询等待下一次调节。
void ExpectDirectionBlocksNow(const FakeDataCenterState &state, uint32_t connId, bool increase, bool decrease) {
  DataCenterProto::GetLatestRequest request;
  request.set_conn_id(connId);
  request.add_tags("AGC增闭锁");
  request.add_tags("AGC减闭锁");
  DataCenterProto::GetLatestResponse response;
  ASSERT_TRUE(state.GetLatest(request, &response).ok());
  ASSERT_EQ(response.updates_size(), 2);
  for (const auto &point : response.updates()) {
    SCOPED_TRACE(point.dst_tag());
    EXPECT_EQ(point.quality(), DataCenterProto::QUALITY_GOOD);
    ASSERT_TRUE(point.value().has_bool_value());
    EXPECT_EQ(point.value().bool_value(), point.dst_tag() == "AGC增闭锁" ? increase : decrease);
  }
}

DataCenterProto::ExecuteCommandResponse ExecuteBoolCommand(
    GroupManager *manager, const std::string &groupName, uint32_t connId, const char *tag, bool value) {
  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_id(connId);
  request.mutable_dst()->set_conn_name(groupName);
  request.mutable_dst()->set_tag(tag);
  request.mutable_value()->set_bool_value(value);
  request.set_quality(DataCenterProto::QUALITY_GOOD);

  DataCenterProto::ExecuteCommandResponse response;
  EXPECT_TRUE(manager->ExecuteCommand(request, &response).ok());
  return response;
}

DataCenterProto::ExecuteCommandResponse ExecuteDoubleCommand(
    GroupManager *manager, const std::string &groupName, uint32_t connId, const char *tag, double value) {
  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_id(connId);
  request.mutable_dst()->set_conn_name(groupName);
  request.mutable_dst()->set_tag(tag);
  request.mutable_value()->set_double_value(value);
  request.set_quality(DataCenterProto::QUALITY_GOOD);

  DataCenterProto::ExecuteCommandResponse response;
  EXPECT_TRUE(manager->ExecuteCommand(request, &response).ok());
  return response;
}

DataCenterProto::ExecuteCommandResponse ExecuteDecimalCommand(
    GroupManager *manager, const std::string &groupName, uint32_t connId, const char *tag, std::string value) {
  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_id(connId);
  request.mutable_dst()->set_conn_name(groupName);
  request.mutable_dst()->set_tag(tag);
  request.mutable_value()->set_decimal_value(std::move(value));
  request.set_quality(DataCenterProto::QUALITY_GOOD);

  DataCenterProto::ExecuteCommandResponse response;
  EXPECT_TRUE(manager->ExecuteCommand(request, &response).ok());
  return response;
}

bool WaitForLatestDoubleWithQuality(
    const FakeDataCenterState &state, uint32_t connId, const char *tag, double expected, DataCenterProto::Quality quality) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    double actual = 0.0;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1 &&
        PointValueToDoubleForTest(resp.updates(0).value(), &actual)) {
      if (std::fabs(actual - expected) <= 1e-6 && resp.updates(0).quality() == quality) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForLatestDoubleWithQualityAndTs(
    const FakeDataCenterState &state, uint32_t connId, const char *tag, double expected, DataCenterProto::Quality quality, int64_t tsMs) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    DataCenterProto::GetLatestRequest req;
    req.set_conn_id(connId);
    req.add_tags(tag);

    DataCenterProto::GetLatestResponse resp;
    double actual = 0.0;
    if (state.GetLatest(req, &resp).ok() && resp.updates_size() == 1 &&
        PointValueToDoubleForTest(resp.updates(0).value(), &actual)) {
      if (std::fabs(actual - expected) <= 1e-6 && resp.updates(0).quality() == quality &&
          resp.updates(0).ts_ms() == tsMs) {
        return true;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForPublishCount(const FakeDataCenterState &state, uint32_t connId, const char *tag, size_t expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    if (state.GetPublishCount(connId, tag) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool WaitForSubscriptionCount(const FakeDataCenterState &state, uint32_t connId, size_t expected) {
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    if (state.GetSubscriptionCount(connId) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

int64_t MeasurementTimeMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

// 复用真实订阅队列，逐次送入带不同采样时间的关联回读，避免同毫秒样本被当作重复帧。
void DeliverPowerSample(FakeDataCenterState &state, const DataCenterProto::PointUpdate &published,
                        double value, int64_t *previousTime,
                        const std::function<void(DataCenterProto::PointUpdate &)> &edit = {}) {
  using namespace std::chrono;
  ASSERT_TRUE(published.has_agc_dispatch());
  if (MeasurementTimeMs() <= *previousTime) {
    std::this_thread::sleep_until(system_clock::time_point(milliseconds(*previousTime + 1)));
  }
  *previousTime = MeasurementTimeMs();
  DataCenterProto::PointUpdate update;
  update.set_dst_conn_id(published.src_conn_id());
  update.set_dst_tag(published.agc_dispatch().measurement_tag());
  update.set_src_conn_id(published.src_conn_id());
  update.set_src_tag(update.dst_tag());
  update.set_ts_ms(*previousTime);
  update.set_quality(DataCenterProto::QUALITY_GOOD);
  update.mutable_value()->set_double_value(value);
  auto *feedback = update.mutable_agc_feedback();
  feedback->set_group_conn_id(update.dst_conn_id());
  feedback->set_measurement_tag(update.dst_tag());
  feedback->set_token(published.agc_dispatch().token());
  feedback->set_route_revision(9);
  if (edit) edit(update);
  state.DeliverUpdate(update);
}

// 在同步命令返回或控制组停止后核对每一笔已成功的命令，包含重复值刷新和补偿。
void ExpectMemberEchoes(const FakeDataCenterState &state, uint32_t connId, const std::string &tag) {
  SCOPED_TRACE(tag);
  const auto commands = state.GetPublishedUpdates(connId, tag);
  const auto echoes = state.GetPublishedUpdates(connId, "AGC单机命令回显/" + tag);
  ASSERT_FALSE(commands.empty());
  ASSERT_EQ(echoes.size(), commands.size());
  for (size_t i = 0; i < commands.size(); ++i) {
    SCOPED_TRACE(i);
    const auto &command = commands[i];
    const auto &echo = echoes[i];
    EXPECT_TRUE(command.has_agc_dispatch());
    EXPECT_FALSE(echo.has_agc_dispatch());
    EXPECT_FALSE(echo.has_agc_feedback());
    EXPECT_EQ(echo.src_conn_id(), connId);
    ASSERT_TRUE(echo.value().has_decimal_value());
    EXPECT_EQ(echo.value().decimal_value(), command.value().decimal_value());
    EXPECT_EQ(echo.quality(), command.quality());
    EXPECT_GT(echo.ts_ms(), 0);
    EXPECT_EQ(echo.ts_ms(), command.ts_ms());
  }
}
}  // namespace

// 验证：按设点原名生成回显，跳过不可控、空设点、重复设点及与旧配置冲突的位置。
TEST(AgcGroupManagerTest, MemberEchoTagsRespectOriginalNamesAndSkipAmbiguousMembers) {
  auto request = MakeFourMemberGroupReq("g-echo-tags");
  auto &config = *request.mutable_config();
  config.mutable_members(0)->mutable_p_set()->mutable_signal()->set_tag(" 逆变器/设定 ");
  config.mutable_members(1)->set_controllable(false);
  config.mutable_members(3)->clear_p_set();
  EXPECT_THAT(AGC::MemberCommandEchoTags(config),
              ::testing::ElementsAre("AGC单机命令回显/ 逆变器/设定 ", "", "AGC单机命令回显/INV3_P_SET", ""));
  config.mutable_members(2)->mutable_p_set()->mutable_signal()->set_tag("INV2_P_SET");
  EXPECT_THAT(AGC::MemberCommandEchoTags(config), ::testing::ElementsAre("AGC单机命令回显/ 逆变器/设定 ", "", "", ""));
  config.mutable_members(1)->set_controllable(true);
  config.mutable_p_cmd()->set_base_tag("AGC单机命令回显/ 逆变器/设定 ");
  EXPECT_THAT(AGC::MemberCommandEchoTags(config), ::testing::ElementsAre("", "", "", ""));
  config.mutable_p_cmd()->clear_base_tag();
  config.mutable_outputs()->mutable_p_total_error()->set_tag("AGC单机命令回显/ 逆变器/设定 ");
  EXPECT_THAT(AGC::MemberCommandEchoTags(config), ::testing::ElementsAre("", "", "", ""));
}

// 验证：原有量测标签优先，更新控制组后只使用新设点的回显标签。
TEST(AgcGroupManagerTest, MemberEchoCannotOverwriteAnExistingMeasurementOrReuseOldConfiguration) {
  constexpr auto kGroup = "g-echo-update";
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq(kGroup);
  request.mutable_config()->mutable_members(1)->mutable_p_meas()->set_tag("AGC单机命令回显/INV1_P_SET");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto id = info.conn_id();
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, id, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(state.GetPublishCount(id, "INV1_P_SET"), 1u);
  EXPECT_EQ(state.GetPublishCount(id, "AGC单机命令回显/INV1_P_SET"), 0u);
  ExpectMemberEchoes(state, id, "INV2_P_SET");
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  request.set_create_only(false);
  request.mutable_config()->mutable_members(0)->mutable_p_set()->mutable_signal()->set_tag("新设点");
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, id, "P_CMD", 90).status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  EXPECT_EQ(state.GetPublishCount(id, "AGC单机命令回显/INV1_P_SET"), 0u);
  ExpectMemberEchoes(state, id, "新设点");
}

// 验证：同名旧写点和新回显不能在一次更新中互换用途，避免沿用另一种点的路由。
TEST(AgcGroupManagerTest, PreventsSwitchingAnExistingTagBetweenWriteAndEcho) {
  constexpr auto kGroup = "g-echo-role";
  for (const bool firstIsEcho : {false, true}) {
    SCOPED_TRACE(firstIsEcho);
    FakeDataCenterState state;
    GroupManager manager("AGC");
    manager.setDataCenterStub(MakeStub(&state));
    auto normal = MakeGroupReq(kGroup);
    auto custom = normal;
    custom.mutable_config()->mutable_members(1)->mutable_p_set()->mutable_signal()->set_tag("AGC单机命令回显/INV1_P_SET");
    const auto &initial = firstIsEcho ? normal : custom;
    auto replacement = firstIsEcho ? custom : normal;
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(initial, &info).ok());
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    replacement.set_create_only(false);
    const auto status = manager.UpsertGroup(replacement, &info);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
    EXPECT_NE(status.error_message().find("AGC单机命令回显/INV1_P_SET"), std::string::npos);
    ASSERT_TRUE(manager.GetGroup(kGroup, &info).ok());
    EXPECT_EQ(info.config().members(1).p_set().signal().tag(), initial.config().members(1).p_set().signal().tag());
  }
}

// 验证：所有控制写优先于单次回显批次，批次失败不改变命令结果、不重发设备写或旧回显。
TEST(AgcGroupManagerTest, MemberEchoBatchFailureDoesNotRetryOrDelayIndividualSetpoints) {
  constexpr auto kGroup = "g-echo-batch";
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  EXPECT_CALL(*stub, BatchPublish(_, _, _))
      .WillOnce(Invoke([&state](grpc::ClientContext *context, const DataCenterProto::BatchPublishRequest &batch,
                                DataCenterProto::Empty *) {
        EXPECT_LT(context->deadline(), std::chrono::system_clock::now() + std::chrono::seconds(1));
        EXPECT_EQ(batch.points_size(), 2);
        for (const auto &echo : batch.points()) {
          EXPECT_EQ(state.GetPublishCount(echo.conn_id(), "INV1_P_SET"), 1u);
          EXPECT_EQ(state.GetPublishCount(echo.conn_id(), "INV2_P_SET"), 1u);
        }
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "模拟回显批次失败");
      }))
      .WillOnce(::testing::DoDefault());
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeGroupReq(kGroup), &info).ok());
  const auto id = info.conn_id();
  for (int repeat = 0; repeat < 2; ++repeat) {
    ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, id, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_EQ(state.GetPublishCount(id, "INV1_P_SET"), 1u);
    EXPECT_EQ(state.GetPublishCount(id, "INV2_P_SET"), 1u);
    EXPECT_EQ(state.GetPublishCount(id, "AGC单机命令回显/INV1_P_SET"), 0u);
    EXPECT_EQ(state.GetPublishCount(id, "AGC单机命令回显/INV2_P_SET"), 0u);
  }
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, id, "P_CMD", 90).status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  EXPECT_EQ(state.GetPublishCount(id, "AGC单机命令回显/INV1_P_SET"), 1u);
  EXPECT_EQ(state.GetPublishCount(id, "AGC单机命令回显/INV2_P_SET"), 1u);
  EXPECT_TRUE(WaitForLatestDouble(state, id, "AGC单机命令回显/INV1_P_SET", 30));
  EXPECT_TRUE(WaitForLatestDouble(state, id, "AGC单机命令回显/INV2_P_SET", 60));
}

// 验证：十进制配置和 PointValue 经 GroupManager 控制链后仍发布固定 20 位 decimal_value。
TEST(AgcGroupManagerTest, DecimalPointValueRemainsExactThroughRealControlChain) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  auto request = MakeGroupReq("g-decimal-chain");
  auto *config = request.mutable_config();
  config->mutable_members(0)->set_capacity_kw_decimal("1");
  config->mutable_members(0)->set_weight_decimal("1");
  config->mutable_members(1)->set_capacity_kw_decimal("1");
  config->mutable_members(1)->set_weight_decimal("2");
  config->mutable_outputs()->mutable_p_total_target()->set_tag("P_TARGET");
  config->mutable_outputs()->mutable_p_total_error()->set_tag("P_ERROR");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  PublishDecimalPoint(&state, info.conn_id(), "INV1_P_MEAS", "0.1");
  PublishDecimalPoint(&state, info.conn_id(), "INV2_P_MEAS", "0.2");
  PublishDecimalPoint(&state, info.conn_id(), "P_CMD", "0.3");

  EXPECT_TRUE(WaitForLatestDecimal(state, info.conn_id(), "P_TOTAL", "0.30000000000000000000"));
  EXPECT_TRUE(WaitForLatestDecimal(state, info.conn_id(), "INV1_P_SET", "0.10000000000000000000"));
  EXPECT_TRUE(WaitForLatestDecimal(state, info.conn_id(), "INV2_P_SET", "0.20000000000000000000"));
  EXPECT_TRUE(WaitForLatestDecimal(state, info.conn_id(), "P_TARGET", "0.30000000000000000000"));

  ASSERT_TRUE(manager.StopGroup("g-decimal-chain").ok());
  ExpectMemberEchoes(state, info.conn_id(), "INV1_P_SET");
  ExpectMemberEchoes(state, info.conn_id(), "INV2_P_SET");
}

// 验证：同步十进制命令响应同时返回精确文本和兼容 double 字段，限值文本不丢失精度。
TEST(AgcGroupManagerTest, DecimalExecuteCommandReturnsExactAndCompatibilityFields) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  auto request = MakeGroupReq("g-decimal-command");
  request.mutable_config()->mutable_members(0)->set_capacity_kw_decimal("0.1");
  request.mutable_config()->mutable_members(0)->set_weight_decimal("1");
  request.mutable_config()->mutable_members(1)->set_capacity_kw_decimal("0.2");
  request.mutable_config()->mutable_members(1)->set_weight_decimal("2");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto response = ExecuteDecimalCommand(
      &manager, "g-decimal-command", info.conn_id(), "P_CMD", "0.3");
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(response.requested_value_decimal(), "0.30000000000000000000");
  EXPECT_EQ(response.accepted_value_decimal(), "0.30000000000000000000");
  EXPECT_EQ(response.lower_limit_decimal(), "0.00000000000000000000");
  EXPECT_EQ(response.upper_limit_decimal(), "0.30000000000000000000");
  EXPECT_DOUBLE_EQ(response.requested_value(), 0.3);
  EXPECT_DOUBLE_EQ(response.accepted_value(), 0.3);

  ASSERT_TRUE(manager.StopGroup("g-decimal-command").ok());
}

// 验证：过期的上位机参数不改变设点，匹配的数值命令与普通远方命令共用回显和增减闭锁。
TEST(AgcGroupManagerTest, UpperSetpointChecksBindingAndSharesRemoteDirectionBlocks) {
  constexpr auto kGroup = "g-upper-power";
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto group = MakeGroupReq(kGroup);
  auto *signal = group.mutable_config()->mutable_p_cmd()->mutable_signal();
  signal->set_scale_decimal("0.5");
  signal->set_offset_decimal("5");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(group, &info).ok());
  const auto id = info.conn_id();
  auto request = MakeUpperSetpoint(DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER, kGroup, id, "P_CMD", "kW", "290");
  auto *spec = request.mutable_agvc_setpoint_spec();
  spec->set_control_mode(info.config().control_mode());
  spec->set_scale_decimal("0.50");
  spec->set_offset_decimal("5");
  DataCenterProto::ExecuteCommandResponse response;
  const auto expectRejected = [&](auto change) {
    auto stale = request;
    change(stale);
    ASSERT_TRUE(manager.ExecuteCommand(stale, &response).ok());
    EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  };
  expectRejected([&](auto &r) { r.mutable_dst()->set_conn_id(id + 1); });
  expectRejected([](auto &r) { r.mutable_agvc_setpoint_spec()->set_delta(true); });
  expectRejected([](auto &r) { r.mutable_agvc_setpoint_spec()->set_scale_decimal("0.50000000000000000001"); });
  expectRejected([](auto &r) { r.mutable_agvc_setpoint_spec()->set_offset_decimal("0"); });
  expectRejected([](auto &r) { r.mutable_agvc_setpoint_spec()->set_unit("MW"); });
  expectRejected([](auto &r) { r.mutable_agvc_setpoint_spec()->set_control_mode(2); });
  expectRejected([](auto &r) {
    r.mutable_dst()->set_tag("AGC远方操作");
    r.mutable_value()->set_bool_value(false);
  });
  EXPECT_EQ(state.GetPublishCount(id, "INV1_P_SET"), 0u);
  EXPECT_EQ(state.GetPublishCount(id, "调节返回值"), 0u);

  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED) << response.reason();
  ExpectDirectionBlocksNow(state, id, true, false);
  EXPECT_TRUE(WaitForLatestDouble(state, id, "调节返回值", 150));
  EXPECT_TRUE(WaitForLatestDouble(state, id, "INV1_P_SET", 50));
  EXPECT_TRUE(WaitForLatestDouble(state, id, "INV2_P_SET", 100));
  ASSERT_EQ(ExecuteDecimalCommand(&manager, kGroup, id, "P_CMD", "110").status(), DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, id, false, false);
  request.mutable_value()->set_decimal_value("-10");
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, id, false, true);
  ASSERT_EQ(ExecuteBoolCommand(&manager, kGroup, id, "AGC远方操作", false).status(), DataCenterProto::COMMAND_ACCEPTED);
  request.mutable_value()->set_decimal_value("110");
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  ExpectDirectionBlocksNow(state, id, false, true);
  EXPECT_TRUE(WaitForLatestDouble(state, id, "调节返回值", 0));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：create_only UpsertGroup 会向 DataCenter 取/建 conn_id，并在配置合法时自动启动控制组内功能。
TEST(AgcGroupManagerTest, UpsertGroupCreateOnlyReturnsConnIdAndAutoStartsReadyGroup) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-1");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  EXPECT_NE(info.conn_id(), 0u);
  EXPECT_EQ(info.state(), AGCProto::GROUP_STATE_RUNNING);
  EXPECT_EQ(info.config().group_name(), "g-1");
  EXPECT_TRUE(info.function_enabled());
  EXPECT_TRUE(info.remote_enabled());
  EXPECT_TRUE(state.HasConnection("AGC", "g-1"));
  ASSERT_TRUE(mgr.StopGroup("g-1").ok());
}

// 验证：摘要不带成员，保留组名、命令模式与状态，不改变详情或默认全量列表。
TEST(AgcGroupManagerTest, SummaryPreservesCommandAndStatusWithoutCopyingMembers) {
  FakeDataCenterState state;
  GroupManager mgr("AGC");
  mgr.setDataCenterStub(MakeStub(&state));
  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("summary"), &info).ok());
  AGCProto::ListGroupsResponse list;
  ASSERT_TRUE(mgr.ListGroups(&list, true).ok());
  ASSERT_EQ(list.groups_size(), 1);
  const auto &summary = list.groups(0);
  EXPECT_EQ(summary.config().group_name(), "summary");
  EXPECT_EQ(summary.config().p_cmd().signal().tag(), "P_CMD");
  EXPECT_EQ(summary.state(), info.state());
  EXPECT_EQ(summary.conn_id(), info.conn_id());
  EXPECT_EQ(summary.default_points_size(), info.default_points_size());
  EXPECT_TRUE(summary.supports_setpoint_refresh_interval());
  EXPECT_EQ(summary.summary_member_count(), 2u);
  EXPECT_TRUE(summary.config().members().empty());
  ASSERT_TRUE(mgr.GetGroup("summary", &info).ok());
  ASSERT_FALSE(info.has_summary_member_count());
  EXPECT_EQ(info.config().members_size(), 2);
  ASSERT_TRUE(mgr.ListGroups(&list).ok());
  ASSERT_EQ(list.groups_size(), 1);
  EXPECT_EQ(list.groups(0).SerializeAsString(), info.SerializeAsString());
  ASSERT_TRUE(mgr.StopGroup("summary").ok());
}

// 验证：UpsertGroup 返回 AGC 自动生成的默认点列表，供上位机直接发现并配置路由。
TEST(AgcGroupManagerTest, UpsertGroupReturnsDefaultPointInfos) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("g-default-points"), &info).ok());
  ASSERT_EQ(info.default_points_size(), 10);

  std::unordered_map<std::string, AGCProto::DefaultPointKind> defaultPoints;
  for (const auto &point : info.default_points()) {
    defaultPoints.emplace(point.tag(), point.kind());
  }
  EXPECT_EQ(defaultPoints["理论可调有功下限"], AGCProto::DEFAULT_POINT_KIND_THEORETICAL_LOWER);
  EXPECT_EQ(defaultPoints["理论可调有功上限"], AGCProto::DEFAULT_POINT_KIND_THEORETICAL_UPPER);
  EXPECT_EQ(defaultPoints["当前可调有功下限"], AGCProto::DEFAULT_POINT_KIND_DYNAMIC_LOWER);
  EXPECT_EQ(defaultPoints["当前可调有功上限"], AGCProto::DEFAULT_POINT_KIND_DYNAMIC_UPPER);
  EXPECT_EQ(defaultPoints["调节返回值"], AGCProto::DEFAULT_POINT_KIND_COMMAND_ECHO);
  EXPECT_EQ(defaultPoints["AGC装机容量"], AGCProto::DEFAULT_POINT_KIND_INSTALLED_CAPACITY);
  EXPECT_EQ(defaultPoints["AGC功能投入"], AGCProto::DEFAULT_POINT_KIND_FUNCTION_ENABLE);
  EXPECT_EQ(defaultPoints["AGC远方操作"], AGCProto::DEFAULT_POINT_KIND_REMOTE_OPERATION);
  EXPECT_EQ(defaultPoints["AGC增闭锁"], AGCProto::DEFAULT_POINT_KIND_INCREASE_BLOCK);
  EXPECT_EQ(defaultPoints["AGC减闭锁"], AGCProto::DEFAULT_POINT_KIND_DECREASE_BLOCK);

  ASSERT_TRUE(mgr.StopGroup("g-default-points").ok());
}

// 验证：新建控制组的闭锁状态为未知，两个闭锁点只读且保留 tag 不能被配置复用。
TEST(AgcGroupManagerTest, DirectionBlocksStartUnknownAndRejectCommandsAndTagReuse) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeGroupReq("g-block-readonly"), &info).ok());
  for (const char *tag : {"AGC增闭锁", "AGC减闭锁"}) {
    EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), tag, false, DataCenterProto::QUALITY_BAD));
    const auto response = ExecuteBoolCommand(&manager, "g-block-readonly", info.conn_id(), tag, true);
    EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
    EXPECT_EQ(response.reject_code(), DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
    EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), tag, false, DataCenterProto::QUALITY_BAD));
    auto invalid = MakeGroupReq(tag);
    invalid.mutable_config()->mutable_p_cmd()->mutable_signal()->set_tag(tag);
    AGCProto::GroupInfo unused;
    EXPECT_EQ(manager.UpsertGroup(invalid, &unused).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }
  ASSERT_TRUE(manager.StopGroup("g-block-readonly").ok());
}

// 验证：接受总目标后立即更新闭锁，拒绝指令与控制组功能启停保留目标，配置替换清为未知。
TEST(AgcGroupManagerTest, DirectionBlocksTrackAcceptedTargetsAndLifecycle) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  auto request = MakeGroupReq("g-block-current");
  auto *config = request.mutable_config();
  config->mutable_members()->RemoveLast();
  config->mutable_members(0)->set_capacity_kw(100);
  config->mutable_members(0)->set_min_kw(10);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  // 不发布任何实测值，验证闭锁不依赖实际出力达到边界。
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-current", info.conn_id(), "P_CMD", 100).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), true, false);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 100));
  const auto rejected = ExecuteDoubleCommand(&manager, "g-block-current", info.conn_id(), "P_CMD", 9);
  EXPECT_EQ(rejected.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(rejected.reject_code(), DataCenterProto::COMMAND_REJECT_BELOW_LOWER_LIMIT);
  ExpectDirectionBlocksNow(state, info.conn_id(), true, false);
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-current", info.conn_id(), "P_CMD", 50).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, false);
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-current", info.conn_id(), "P_CMD", 10).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, true);
  for (const bool enabled : {false, true}) {
    ASSERT_EQ(ExecuteBoolCommand(&manager, "g-block-current", info.conn_id(), "AGC功能投入", enabled).status(),
              DataCenterProto::COMMAND_ACCEPTED);
    ExpectDirectionBlocksNow(state, info.conn_id(), false, true);
  }
  ASSERT_TRUE(manager.StopGroup("g-block-current").ok());
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC减闭锁", true, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StartGroup("g-block-current").ok());
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC减闭锁", true, DataCenterProto::QUALITY_GOOD));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-current", info.conn_id(), "P_CMD", 50).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC减闭锁", false, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StopGroup("g-block-current").ok());
  request.set_create_only(false);
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC增闭锁", false, DataCenterProto::QUALITY_BAD));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC减闭锁", false, DataCenterProto::QUALITY_BAD));
  ASSERT_TRUE(manager.StopGroup("g-block-current").ok());
}

// 验证：部分成员保留上次成功设点时，增闭锁仍跟随刚接受的总目标，同值重试后保持。
TEST(AgcGroupManagerTest, DirectionBlocksFollowAcceptedTargetOnPartialPublishFailure) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeGroupReq("g-block-partial"), &info).ok());
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-partial", info.conn_id(), "P_CMD", 75).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, false);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 50));
  state.FailPublishForTag("INV2_P_SET");
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-partial", info.conn_id(), "P_CMD", 150).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), true, false);
  EXPECT_EQ(state.GetFailedPublishCount(info.conn_id(), "INV2_P_SET"), 1u);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 50));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 50));
  state.AllowPublishForTag("INV2_P_SET");
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-partial", info.conn_id(), "P_CMD", 150).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 100));
  ExpectDirectionBlocksNow(state, info.conn_id(), true, false);
  ASSERT_TRUE(manager.StopGroup("g-block-partial").ok());
  ExpectMemberEchoes(state, info.conn_id(), "INV1_P_SET");
  ExpectMemberEchoes(state, info.conn_id(), "INV2_P_SET");
}

// 验证：首次成员设点发布失败不影响总目标到上限的闭锁值和质量。
TEST(AgcGroupManagerTest, DirectionBlocksStayValidWhenFirstMemberPublishFails) {
  FakeDataCenterState state;
  state.FailPublishForTag("INV2_P_SET");
  auto stub = MakeStub(&state);
  ON_CALL(*stub, Publish(_, _, _)).WillByDefault(Invoke(
      [&state](grpc::ClientContext *, const DataCenterProto::PublishRequest &request, DataCenterProto::Empty *) {
        // 第一台成员开始下发时，闭锁已能从 DataCenter 读到。
        if (request.tag() == "INV1_P_SET") {
          ExpectDirectionBlocksNow(state, request.conn_id(), true, false);
        }
        return state.Publish(request);
      }));
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeGroupReq("g-block-unknown"), &info).ok());
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-unknown", info.conn_id(), "P_CMD", 150).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), true, false);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 50));
  EXPECT_EQ(state.GetFailedPublishCount(info.conn_id(), "INV2_P_SET"), 1u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), 0u);
  ASSERT_TRUE(manager.StopGroup("g-block-unknown").ok());
}

// 验证：周期限频期间主站与上位机的指令均立即更新闭锁，成员设点仍按原周期下发。
TEST(AgcGroupManagerTest, DirectionBlocksUpdateImmediatelyDuringCommandPeriod) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  auto request = MakeGroupReq("g-block-period");
  auto *config = request.mutable_config();
  config->set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  config->set_calculation_execution_period_seconds(1);
  config->set_command_control_period_seconds(30);
  config->mutable_outputs()->mutable_p_total_target()->set_tag("P_TARGET");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-period", info.conn_id(), "P_CMD", 150).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), true, false);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 50));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 100));
  const auto memberOneCount = state.GetPublishCount(info.conn_id(), "INV1_P_SET");
  const auto memberTwoCount = state.GetPublishCount(info.conn_id(), "INV2_P_SET");
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-period", info.conn_id(), "P_CMD", 75).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, false);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TARGET", 75));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), memberOneCount);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), memberTwoCount);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, false);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 50));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 100));

  // 同一限频窗口内明确接受零目标，成员尚未下发时就应减闭锁。
  auto upper = MakeUpperSetpoint(DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER,
                                "g-block-period", info.conn_id(), "P_CMD", "kW", "0");
  upper.mutable_agvc_setpoint_spec()->set_control_mode(info.config().control_mode());
  DataCenterProto::ExecuteCommandResponse response;
  ASSERT_TRUE(manager.ExecuteCommand(upper, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED) << response.reason();
  ExpectDirectionBlocksNow(state, info.conn_id(), false, true);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "调节返回值", 0));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TARGET", 0));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), memberOneCount);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), memberTwoCount);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, true);
  ASSERT_TRUE(manager.StopGroup("g-block-period").ok());
}

// 验证：AGC 在限频窗口内合并高频命令，下一轮只下发最新目标且间隔不少于配置值。
TEST(AgcGroupManagerTest, CyclicBurstPublishesOnlyLatestTargetAfterCommandInterval) {
  using Clock = std::chrono::steady_clock;
  constexpr auto kCommandInterval = std::chrono::seconds(4);
  constexpr auto kPublishTimeout = std::chrono::seconds(10);
  FakeDataCenterState state;
  std::mutex publishTimesMutex;
  std::vector<Clock::time_point> publishTimes;
  auto stub = MakeStub(&state);
  ON_CALL(*stub, Publish(_, _, _)).WillByDefault(Invoke(
      [&](grpc::ClientContext *, const DataCenterProto::PublishRequest &request,
          DataCenterProto::Empty *) {
        if (request.tag() != "INV1_P_SET") {
          return state.Publish(request);
        }
        // 持锁记录成功发布时间，确保观察到发布历史后能读取对应的单调时钟。
        std::lock_guard lock(publishTimesMutex);
        const auto status = state.Publish(request);
        if (status.ok()) {
          publishTimes.push_back(Clock::now());
        }
        return status;
      }));

  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  constexpr auto kGroup = "g-cyclic-burst";
  auto request = MakeGroupReq(kGroup);
  auto *config = request.mutable_config();
  config->set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  config->set_calculation_execution_period_seconds(1);
  config->set_command_control_period_seconds(kCommandInterval.count());
  config->mutable_members()->RemoveLast();
  config->mutable_outputs()->mutable_p_total_target()->set_tag("P_TARGET");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 10).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "INV1_P_SET", 1, kPublishTimeout));

  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 20).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", 20));
  for (int target = 21; target <= 40; ++target) {
    ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", target).status(),
              DataCenterProto::COMMAND_ACCEPTED) << "目标功率 " << target;
  }
  {
    std::lock_guard lock(publishTimesMutex);
    ASSERT_FALSE(publishTimes.empty());
    ASSERT_LT(Clock::now() - publishTimes.front(), kCommandInterval)
        << "全部新目标应在首轮下发后的限频窗口内受理";
  }
  ASSERT_TRUE(state.WaitForPublishCount(connId, "INV1_P_SET", 2, kPublishTimeout));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());

  const auto history = state.GetPublishedUpdates(connId, "INV1_P_SET");
  ASSERT_EQ(history.size(), 2u);
  double firstSetpoint = 0;
  double secondSetpoint = 0;
  ASSERT_TRUE(PointValueToDoubleForTest(history[0].value(), &firstSetpoint));
  ASSERT_TRUE(PointValueToDoubleForTest(history[1].value(), &secondSetpoint));
  EXPECT_DOUBLE_EQ(firstSetpoint, 10);
  EXPECT_DOUBLE_EQ(secondSetpoint, 40);
  ASSERT_EQ(publishTimes.size(), 2u);
  EXPECT_GE(publishTimes[1] - publishTimes[0], kCommandInterval);
}

// 验证：写后汇总按 120 秒判断品质，无标识同值新实测可恢复品质，但不增加反馈计数或触发补偿。
TEST(AgcGroupManagerTest, RollingPowerQualityUsesSampleAgeAndRecoversOnFreshEqualValue) {
  for (const auto &[ageMs, unconfirmed] :
       {std::pair{60'000, false}, std::pair{121'000, false}, std::pair{121'000, true}}) {
    SCOPED_TRACE(ageMs);
    SCOPED_TRACE(unconfirmed);
    FakeDataCenterState state;
    GroupManager manager("AGC");
    manager.setDataCenterStub(MakeStub(&state));
    constexpr auto kGroup = "g-power-sample-age";
    auto request = MakeGroupReq(kGroup);
    request.mutable_config()->mutable_outputs()->mutable_p_total_error()->set_tag("P_ERROR");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    const auto connId = info.conn_id();
    ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
    auto stamp = MeasurementTimeMs() - 100;
    PublishDoublePoint(&state, connId, "INV1_P_MEAS", 40, stamp);
    PublishDoublePoint(&state, connId, "INV2_P_MEAS", 35, stamp - ageMs);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 75));
    ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
    const auto first = state.GetPublishedUpdates(connId, "INV1_P_SET");
    const auto second = state.GetPublishedUpdates(connId, "INV2_P_SET");
    ASSERT_EQ(first.size(), 1u);
    ASSERT_EQ(second.size(), 1u);

    DeliverPowerSample(state, first.front(), 25, &stamp);
    const auto quality = ageMs == 60'000 ? DataCenterProto::QUALITY_GOOD : DataCenterProto::QUALITY_UNCERTAIN;
    ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 60, quality));
    ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_ERROR", 15, quality));
    if (unconfirmed) {
      // 第二台写应答未确认，回读到与旧样本相同的功率。只有源时标更新。
      DeliverPowerSample(state, second.front(), 35, &stamp, [](auto &sample) { sample.clear_agc_feedback(); });
      ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 60, DataCenterProto::QUALITY_GOOD));
      ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_ERROR", 15, DataCenterProto::QUALITY_GOOD));
      EXPECT_EQ(AGC::GroupManagerTestAccess::ReceivedFeedback(manager, kGroup), 1u);
    }
    const auto errors = state.GetPublishCount(connId, "P_ERROR");
    DeliverPowerSample(state, second.front(), 35, &stamp);
    ASSERT_TRUE(WaitForPublishCount(state, connId, "P_ERROR", errors + 1));
    ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 60, DataCenterProto::QUALITY_GOOD));
    ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_ERROR", 15, DataCenterProto::QUALITY_GOOD));
    EXPECT_EQ(AGC::GroupManagerTestAccess::ReceivedFeedback(manager, kGroup), 2u);
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
    EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
  }
}

// 验证：第 45 秒的新实测可计入本轮并滚动汇总，已失效的调节前余量不能用于补偿。
TEST(AgcGroupManagerTest, LateFreshFeedbackUpdatesTotalsWithoutReusingExpiredHeadroom) {
  using namespace std::chrono_literals;
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-late-fresh-feedback";
  auto request = MakeGroupReq(kGroup);
  request.mutable_config()->mutable_outputs()->mutable_p_total_error()->set_tag("P_ERROR");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  auto stamp = MeasurementTimeMs() - 100;
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 40, stamp);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 35, stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 75));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto first = state.GetPublishedUpdates(connId, "INV1_P_SET");
  const auto second = state.GetPublishedUpdates(connId, "INV2_P_SET");
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(second.size(), 1u);
  AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, 45s);
  DeliverPowerSample(state, first.front(), 25, &stamp);
  ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_ERROR", 15, DataCenterProto::QUALITY_GOOD));
  EXPECT_EQ(AGC::GroupManagerTestAccess::ReceivedFeedback(manager, kGroup), 1u);
  DeliverPowerSample(state, second.front(), 40, &stamp);
  ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 65, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_ERROR", 10, DataCenterProto::QUALITY_GOOD));
  EXPECT_EQ(AGC::GroupManagerTestAccess::ReceivedFeedback(manager, kGroup), 2u);
  const auto errors = state.GetPublishCount(connId, "P_ERROR");
  DeliverPowerSample(state, second.front(), 40, &stamp);
  ASSERT_TRUE(WaitForPublishCount(state, connId, "P_ERROR", errors + 1));
  // 观察期结束后，旧标识下的新实测仍能更新总量，不再计入本轮。
  AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, 20s);
  DeliverPowerSample(state, second.front(), 45, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 70));
  EXPECT_EQ(AGC::GroupManagerTestAccess::ReceivedFeedback(manager, kGroup), 0u);
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
  EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
}

// 验证：成员设点独立关联，混合量测只更新总量，持续停滞后才补偿，普通新量测确认恢复后撤回。
TEST(AgcGroupManagerTest, TaggedPowerRepliesRollMeasurementsAndRecoverWithoutBlindRetries) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-follow-power";
  auto request = MakeGroupReq(kGroup);
  request.mutable_config()->mutable_outputs()->mutable_p_total_error()->set_tag("P_ERROR");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  auto stamp = MeasurementTimeMs() - 100;
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 40, stamp);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 35, stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 75));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto first = state.GetPublishedUpdates(connId, "INV1_P_SET");
  const auto second = state.GetPublishedUpdates(connId, "INV2_P_SET");
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(second.size(), 1u);
  ASSERT_TRUE(first[0].has_agc_dispatch());
  ASSERT_TRUE(second[0].has_agc_dispatch());
  EXPECT_EQ(first[0].agc_dispatch().measurement_tag(), "INV1_P_MEAS");
  EXPECT_EQ(second[0].agc_dispatch().measurement_tag(), "INV2_P_MEAS");
  EXPECT_TRUE(first[0].agc_dispatch().absolute());
  ASSERT_TRUE(first[0].agc_dispatch().has_read_target());
  const auto &target = first[0].agc_dispatch().read_target();
  EXPECT_EQ(target.scale_decimal(), "1.00000000000000000000");
  EXPECT_EQ(target.offset_decimal(), "0.00000000000000000000");
  EXPECT_TRUE(target.absolute_target_kw_decimal().empty());
  EXPECT_FALSE(first[0].agc_dispatch().token().empty());
  EXPECT_NE(first[0].agc_dispatch().token(), second[0].agc_dispatch().token());
  EXPECT_EQ(first[0].agc_dispatch().measurement_conn_id(), 0u);
  EXPECT_FALSE(state.GetPublishedUpdates(connId, "P_TOTAL").back().has_agc_dispatch());
  // 第一台已到 25 kW，只回一笔。第二台仍在爬坡，等其连续两笔停在 40 kW 才补偿。
  DeliverPowerSample(state, first[0], 25, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 60));
  DeliverPowerSample(state, second[0], 35, &stamp);
  DeliverPowerSample(state, second[0], 40, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_ERROR", 10));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
  DeliverPowerSample(state, second[0], 40, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 35));
  const auto corrected = state.GetPublishedUpdates(connId, "INV1_P_SET");
  ASSERT_EQ(corrected.size(), 2u);
  EXPECT_NE(first[0].agc_dispatch().token(), corrected.back().agc_dispatch().token());
  DeliverPowerSample(state, corrected.back(), 35, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_ERROR", 0));
  // 未启用量测超时时，失效品质仍要上送，不能把上次有效值伪装成新的好值。
  DeliverPowerSample(state, second[0], 50, &stamp, [](auto &sample) {
    sample.clear_agc_feedback();
    sample.set_quality_flags(DataCenterProto::QUALITY_FLAG_NOT_TOPICAL);
  });
  ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 75, DataCenterProto::QUALITY_UNCERTAIN));
  DeliverPowerSample(state, second[0], 40, &stamp);
  ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 75, DataCenterProto::QUALITY_GOOD));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 2u);
  // 旧轮次标识不再有效，但更新的实际读数仍应计入汇总。
  DeliverPowerSample(state, first[0], 34, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_ERROR", 1));
  DeliverPowerSample(state, second[0], 50, &stamp, [](auto &sample) {
    sample.set_src_conn_id(sample.src_conn_id() + 1);
  });
  ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 84, DataCenterProto::QUALITY_UNCERTAIN));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 2u);
  DeliverPowerSample(state, second[0], 50, &stamp, [](auto &sample) { sample.clear_agc_feedback(); });
  ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "P_TOTAL", 84, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 25));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 3u);
  EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  ExpectMemberEchoes(state, connId, "INV1_P_SET");
  ExpectMemberEchoes(state, connId, "INV2_P_SET");
}

// 验证：首笔实测按成员倍率和偏移换算后命中整数写点的实际编码值，即可参与补偿。
TEST(AgcGroupManagerTest, FirstMeasurementAtEncodedSetpointSufficesForCompensation) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-encoded-power";
  auto request = MakeGroupReq(kGroup);
  auto *measurement = request.mutable_config()->mutable_members(0)->mutable_p_meas();
  measurement->set_scale_decimal("2");
  measurement->set_offset(1);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  auto stamp = MeasurementTimeMs() - 100;
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 19.5, stamp);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 35, stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 75));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto first = state.GetPublishedUpdates(connId, "INV1_P_SET");
  const auto second = state.GetPublishedUpdates(connId, "INV2_P_SET");
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(second.size(), 1u);
  ASSERT_EQ(first.front().value().decimal_value(), "25.00000000000000000000");
  const auto &target = first.front().agc_dispatch().read_target();
  EXPECT_EQ(target.scale_decimal(), "2.00000000000000000000");
  EXPECT_EQ(target.offset_decimal(), "1.00000000000000000000");
  EXPECT_TRUE(target.absolute_target_kw_decimal().empty());
  // 写点步长为 1、偏移为 0.25。请求 25 kW 实际写入 25.25 kW，刚好等于 12.125 × 2 + 1。
  DeliverPowerSample(state, first.front(), 12.125, &stamp, [](auto &sample) {
    auto *grid = sample.mutable_agc_feedback()->mutable_write_grid();
    grid->set_step_decimal("1");
    grid->set_setpoint_decimal("25.25");
    grid->set_increase_steps(65510);
    grid->set_decrease_steps(25);
  });
  DeliverPowerSample(state, second.front(), 39.75, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 65));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
  DeliverPowerSample(state, second.front(), 39.75, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 35.25));
  EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：共用同一个实测标签的成员仍交付原设点，但不提供单台提前停止补读的依据。
TEST(AgcGroupManagerTest, SharedMeasurementTagOmitsReadTarget) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-shared-power";
  auto request = MakeGroupReq(kGroup);
  request.mutable_config()->mutable_members(1)->mutable_p_meas()->set_tag("INV1_P_MEAS");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, info.conn_id(), "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  for (const char *tag : {"INV1_P_SET", "INV2_P_SET"}) {
    const auto writes = state.GetPublishedUpdates(info.conn_id(), tag);
    ASSERT_EQ(writes.size(), 1u);
    EXPECT_EQ(writes.front().agc_dispatch().measurement_tag(), "INV1_P_MEAS");
    EXPECT_FALSE(writes.front().agc_dispatch().has_read_target());
  }
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

struct FourInverterTables {
  mskdsp::agc::WriteRouteSource routes;
  mskdsp::agc::WriteTableSource tables;

  void Bind(uint32_t group, const AGCProto::GroupConfig &config, const char *step) {
    using namespace mskdsp::agc;
    const WritePointSpec point{AGC::Decimal::Parse(step).value(), {}, 0, 65535};
    std::vector<WriteRoute> writes, measurements;
    std::vector<WriteTable> devices;
    uint32_t id = 100;
    for (const auto &member : config.members()) {
      writes.push_back({group, member.p_set().signal().tag(), id, member.member_name(), "写"});
      measurements.push_back({group, member.p_meas().tag(), id, member.member_name(), "读"});
      devices.push_back({id, member.member_name(), {{"写", point}}, {"读"}});
      ++id;
    }
    routes.Replace(std::move(writes), std::move(measurements));
    tables.Replace(std::move(devices));
  }
};

// 验证：即使读写路由完整，旧组、周期、增量、单位不明、二次换算和固定参数都保留原输出。
TEST(AgcGroupManagerTest, MatchedWriteTablesDoNotOverrideExistingControlPolicies) {
  FourInverterTables source;
  auto request = MakeFourMemberGroupReq("g-legacy-grid");
  auto *config = request.mutable_config();
  config->set_control_mode(AGCProto::CONTROL_MODE_PI_EVENT);
  source.Bind(1, *config, "0.66");
  AGC::ControlInput input;
  input.hasCmdRaw = true;
  input.cmdRaw = AGC::Decimal::Parse("9.24").value();
  const auto original = AGC::ComputeControlOutput(*config, input, AGVC::WeightedStrategy{});
  ASSERT_TRUE(original);
  const auto check = [&](bool expected) {
    auto output = *original;
    AGC::ApplyAutomaticSteps(1, *config, input, {}, output);
    EXPECT_EQ(output.writePointRevision != 0, expected);
    EXPECT_EQ(output.detectedStepKw.has_value(), expected);
    EXPECT_EQ(output.memberTargetKw != original->memberTargetKw, expected);
    EXPECT_EQ(output.memberPublishKw, output.memberTargetKw);
    EXPECT_EQ(output.nextLastMemberTargetKw, output.memberTargetKw);
  };
  check(true);
  config->clear_control_mode();
  check(false);
  config->set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  check(false);
  config->set_control_mode(AGCProto::CONTROL_MODE_PI_EVENT);
  auto *set = config->mutable_members(2)->mutable_p_set();
  set->set_mode(AGCProto::VALUE_MODE_DELTA);
  check(false);
  set->set_mode(AGCProto::VALUE_MODE_ABSOLUTE);
  set->mutable_signal()->set_unit("%");
  check(false);
  set->mutable_signal()->set_unit("kW");
  set->mutable_signal()->set_scale_decimal("0.66");
  check(false);
  set->mutable_signal()->clear_scale_decimal();
  input.controlProfile.add_members()->set_max_step_kw(5);
  check(false);
  input.controlProfile.Clear();
  input.controlProfile.set_version(2);
  check(false);
  input.controlProfile.Clear();
  check(true);
}

// 验证：第一次同步命令就按整数写点分档，同一目标过期重算不轮换，下一目标才轮换。
TEST(AgcGroupManagerTest, FirstCommandBalancesWriteStepsAndOnlyRotatesOnNewTargets) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  FourInverterTables source;
  GroupManager manager("AGC", dir.path() / "config.db");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-first-grid";
  auto request = MakeFourMemberGroupReq(kGroup);
  request.mutable_config()->set_control_mode(AGCProto::CONTROL_MODE_PI_EVENT);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto id = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, id, 1));
  source.Bind(id, request.config(), "0.66");
  for (const auto &m : request.config().members()) PublishDoublePoint(&state, id, m.p_meas().tag().c_str(), 40);
  ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TOTAL", 160));
  const auto command = [&](const char *value) {
    return ExecuteDecimalCommand(&manager, kGroup, id, "P_CMD", value);
  };
  const auto first = command("9.24");
  ASSERT_EQ(first.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(first.accepted_value_decimal(), "9.24000000000000000000");
  AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, std::chrono::seconds(65));
  ASSERT_EQ(command("9.24").status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(command("601").status(), DataCenterProto::COMMAND_REJECTED);
  const auto second = command("17.32");
  ASSERT_EQ(second.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(second.requested_value_decimal(), "17.32000000000000000000");
  EXPECT_EQ(second.accepted_value_decimal(), "17.16000000000000000000");
  for (int i = 0; i < 4; ++i) {
    const auto history = state.GetPublishedUpdates(id, request.config().members(i).p_set().signal().tag());
    ASSERT_EQ(history.size(), 2u);
    EXPECT_EQ(history[0].value().decimal_value(), i < 2 ? "2.64000000000000000000" : "1.98000000000000000000");
    EXPECT_EQ(history[1].value().decimal_value(), i < 2 ? "3.96000000000000000000" : "4.62000000000000000000");
  }
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：订阅入口采用相同的分档，点表缺失时整组恢复原分配，换倍率后从下一条命令重新识别。
TEST(AgcGroupManagerTest, SubscriptionUsesLiveTablesWithoutPartialOptimization) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  FourInverterTables source;
  GroupManager manager("AGC", dir.path() / "config.db");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-live-grid";
  auto request = MakeFourMemberGroupReq(kGroup);
  request.mutable_config()->set_control_mode(AGCProto::CONTROL_MODE_PI_EVENT);
  request.mutable_config()->mutable_outputs()->mutable_p_total_target()->set_tag("P_TARGET");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto id = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, id, 1));
  source.Bind(id, request.config(), "0.66");
  for (const auto &m : request.config().members()) PublishDoublePoint(&state, id, m.p_meas().tag().c_str(), 40);
  ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TOTAL", 160));
  PublishDecimalPoint(&state, id, "P_CMD", "17.32");
  ASSERT_TRUE(WaitForLatestDecimal(state, id, "P_TARGET", "17.16000000000000000000"));
  ASSERT_TRUE(WaitForLatestDecimal(state, id, "INV4_P_SET", "3.96000000000000000000"));
  source.tables.Erase(101);
  PublishDoublePoint(&state, id, "INV1_P_MEAS", 41);
  ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TOTAL", 161));
  PublishDecimalPoint(&state, id, "P_CMD", "10");
  for (const auto &m : request.config().members()) {
    ASSERT_TRUE(WaitForLatestDecimal(state, id, m.p_set().signal().tag().c_str(), "2.50000000000000000000"));
    EXPECT_EQ(state.GetPublishCount(id, m.p_set().signal().tag()), 2u);
  }
  source.Bind(id, request.config(), "1");
  PublishDecimalPoint(&state, id, "P_CMD", "18.1");
  EXPECT_TRUE(WaitForLatestDecimal(state, id, "P_TARGET", "18.00000000000000000000"));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：首轮无需重分档也能按两次同档实测补偿，换表后相同回读只能更新汇总。
TEST(AgcGroupManagerTest, NearSteadyFeedbackCannotAdjustAcrossTableRevisions) {
  for (const bool rebind : {false, true}) {
    SCOPED_TRACE(rebind);
    ScopedTempDir dir;
    FakeDataCenterState state;
    FourInverterTables source;
    GroupManager manager("AGC", dir.path() / "config.db");
    manager.setDataCenterStub(MakeStub(&state));
    constexpr auto kGroup = "g-steady-grid";
    auto request = MakeFourMemberGroupReq(kGroup);
    request.mutable_config()->set_control_mode(AGCProto::CONTROL_MODE_PI_EVENT);
    request.mutable_config()->mutable_outputs()->mutable_p_total_target()->set_tag("P_TARGET");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    const auto id = info.conn_id();
    ASSERT_TRUE(WaitForSubscriptionCount(state, id, 1));
    source.Bind(id, request.config(), "0.66");
    auto stamp = MeasurementTimeMs() - 100;
    for (const auto &m : request.config().members()) PublishDoublePoint(&state, id, m.p_meas().tag().c_str(), 10, stamp);
    ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TOTAL", 40));
    ASSERT_EQ(ExecuteDecimalCommand(&manager, kGroup, id, "P_CMD", "18.48").status(), DataCenterProto::COMMAND_ACCEPTED);
    for (const char *reading : {"4.43", "4.42"}) {
      for (const auto &m : request.config().members()) {
        const auto writes = state.GetPublishedUpdates(id, m.p_set().signal().tag());
        ASSERT_EQ(writes.size(), 1u);
        DeliverPowerSample(state, writes.front(), 0, &stamp, [&](auto &sample) {
          sample.mutable_value()->set_decimal_value(reading);
          auto *grid = sample.mutable_agc_feedback()->mutable_write_grid();
          grid->set_step_decimal("0.66");
          grid->set_setpoint_decimal("4.62");
          grid->set_increase_steps(65528);
          grid->set_decrease_steps(7);
        });
      }
      if (std::string_view(reading) == "4.43") {
        ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TOTAL", 17.72));
        if (rebind) source.Bind(id, request.config(), "1");
      }
    }
    ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TOTAL", 17.68));
    if (!rebind) ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TARGET", 19.14));
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    size_t count = 0;
    for (const auto &m : request.config().members()) count += state.GetPublishCount(id, m.p_set().signal().tag());
    EXPECT_EQ(count, rebind ? 4u : 5u);
  }
}

// 验证：按写点整步补偿，撤回后即使实测滞后也不重复扣减，受限成员继续恢复时可逐步撤回。
TEST(AgcGroupManagerTest, RegisterStepsWithdrawOnlyNewRecoveryWhileEarlierWritesArePending) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-power-write-grid";
  auto request = MakeFourMemberGroupReq(kGroup);
  request.mutable_config()->mutable_outputs()->mutable_p_total_target()->set_tag("P_TARGET");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  auto stamp = MeasurementTimeMs() - 100;
  for (int i = 0; i < 4; ++i) {
    PublishDoublePoint(&state, connId, request.config().members(i).p_meas().tag().c_str(), i < 3 ? 50 : 10, stamp);
  }
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 160));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 160).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto writes = [&](int i) {
    return state.GetPublishedUpdates(connId, request.config().members(i).p_set().signal().tag());
  };
  const auto reply = [&](int i, double measured, uint32_t code = 400) {
    const auto history = writes(i);
    ASSERT_FALSE(history.empty());
    const auto &command = history.back();
    ASSERT_EQ(command.value().decimal_value(), code == 400 ? "40.00000000000000000000" : "40.10000000000000000000");
    DeliverPowerSample(state, command, measured, &stamp, [&](auto &sample) {
      sample.mutable_value()->set_decimal_value(std::to_string(measured));
      auto *grid = sample.mutable_agc_feedback()->mutable_write_grid();
      grid->set_step_decimal("0.1");
      grid->set_setpoint_decimal(command.value().decimal_value());
      grid->set_increase_steps(65535u - code);
      grid->set_decrease_steps(code);
    });
  };

  // 第四台差 0.35 kW，前三台各增加一个 0.1 kW 整步，剩余 0.05 kW 不足一步。
  for (int pass = 0; pass < 2; ++pass) {
    for (int i = 0; i < 4; ++i) reply(i, i < 3 ? 40 : 39.65);
  }
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", 160.3));
  for (int i = 0; i < 3; ++i) {
    const auto history = writes(i);
    ASSERT_EQ(history.size(), 2u);
    EXPECT_NE(history[0].agc_dispatch().token(), history[1].agc_dispatch().token());
    reply(i, 40.1, 401);
  }
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 159.95));

  // 实测超过目标 0.15 kW，只能撤回一台。不要依赖同等候选的轮换次序。
  reply(3, 39.85);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", 160.2));
  int withdrawn = -1;
  for (int i = 0; i < 3; ++i) {
    const auto history = writes(i);
    if (history.size() == 2u) continue;
    ASSERT_EQ(history.size(), 3u);
    ASSERT_EQ(withdrawn, -1);
    withdrawn = i;
    EXPECT_NE(history[1].agc_dispatch().token(), history[2].agc_dispatch().token());
  }
  ASSERT_NE(withdrawn, -1);
  // 已收到撤回后的新标识，实际出力仍是 40.1。等本次汇总后，以同步同目标应答确认设定和。
  const auto totals = state.GetPublishCount(connId, "P_TOTAL");
  reply(withdrawn, 40.1);
  ASSERT_TRUE(WaitForPublishCount(state, connId, "P_TOTAL", totals + 1));
  const auto repeated = ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 160);
  ASSERT_EQ(repeated.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(repeated.accepted_value_decimal(), "160.20000000000000000000");
  for (int i = 0; i < 3; ++i) EXPECT_EQ(writes(i).size(), i == withdrawn ? 3u : 2u);

  // 前两次撤回尚未反映在实测中，第四台每次恢复只允许再撤回一个整步。
  reply(3, 39.95);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", 160.1));
  reply(3, 40);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", 160));
  for (int i = 0; i < 3; ++i) reply(i, 40);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 160));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  for (int i = 0; i < 3; ++i) {
    const auto history = writes(i);
    ASSERT_EQ(history.size(), 3u);
    EXPECT_NE(history[1].agc_dispatch().token(), history[2].agc_dispatch().token());
  }
  EXPECT_EQ(writes(3).size(), 1u);
}

// 验证：同一绝对目标在首笔反馈前后均只回显，不重复积分或重启一轮，权限变化与新目标仍生效。
TEST(AgcGroupManagerTest, RepeatedAbsoluteTargetKeepsOriginalFeedbackAndIntegralState) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  GroupManager manager("AGC", dir.path() / "config.db");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-repeated-target";
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeGroupReq(kGroup), &info).ok());
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  AGCProto::GroupControlProfile profile;
  profile.set_group_name(kGroup);
  auto *member = profile.add_members();
  member->set_member_name("inv-1");
  member->set_up_i_gain(0.1);
  member->set_integral_limit_kw(100);
  profile.add_members()->set_member_name("inv-2");
  AGCProto::GroupControlProfile confirmed;
  ASSERT_TRUE(manager.ConfirmControlProfile(profile, &confirmed).ok());
  ASSERT_TRUE(manager.StartGroup(kGroup).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  auto stamp = MeasurementTimeMs() - 100;
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 10, stamp);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 20, stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 30));
  auto command = [&] { return ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75); };
  const auto initial = command();
  ASSERT_EQ(initial.status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 26.5));
  const auto first = state.GetPublishedUpdates(connId, "INV1_P_SET");
  ASSERT_EQ(first.size(), 1u);
  const auto echoes = state.GetPublishCount(connId, "调节返回值");
  for (int i = 0; i < 2; ++i) {
    const auto repeat = command();
    ASSERT_EQ(repeat.status(), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_EQ(repeat.accepted_value_decimal(), initial.accepted_value_decimal());
    PublishDoublePoint(&state, connId, "P_CMD", 75);
    ASSERT_TRUE(WaitForPublishCount(state, connId, "调节返回值", echoes + 2 * (i + 1)));
    DeliverPowerSample(state, first[0], 20 + i, &stamp);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 40 + i));
    EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
    EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
  }
  ASSERT_EQ(ExecuteBoolCommand(&manager, kGroup, connId, "AGC远方操作", false).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(command().status(), DataCenterProto::COMMAND_REJECTED);
  ASSERT_EQ(ExecuteBoolCommand(&manager, kGroup, connId, "AGC远方操作", true).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  PublishDoublePoint(&state, connId, "P_CMD", 90);
  ASSERT_TRUE(WaitForPublishCount(state, connId, "INV1_P_SET", 2));
  EXPECT_NE(state.GetPublishedUpdates(connId, "INV1_P_SET").back().agc_dispatch().token(),
            first.front().agc_dispatch().token());
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：同值刷新默认关闭，可配置短于或长于反馈观察期，不能打断观察或重放增量。
TEST(AgcGroupManagerTest, AbsoluteSetpointRefreshRespectsGroupIntervalAndFeedbackObservation) {
  using namespace std::chrono_literals;
  for (const auto interval : {0u, 5u, 90u}) {
    SCOPED_TRACE(interval);
    ScopedTempDir dir;
    FakeDataCenterState state;
    GroupManager manager("AGC", dir.path() / "config.db");
    manager.setDataCenterStub(MakeStub(&state));
    constexpr auto kGroup = "g-setpoint-refresh";
    auto request = MakeGroupReq(kGroup);
    if (interval != 0) request.mutable_config()->set_setpoint_refresh_interval_seconds(interval);
    auto *delta = request.mutable_config()->mutable_members(1)->mutable_p_set();
    delta->set_mode(AGCProto::VALUE_MODE_DELTA);
    delta->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    EXPECT_TRUE(info.supports_setpoint_refresh_interval());
    EXPECT_TRUE(info.config().has_setpoint_refresh_interval_seconds());
    ASSERT_EQ(info.config().setpoint_refresh_interval_seconds(), interval);
    const auto connId = info.conn_id();
    ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
    const auto command = [&](double value) {
      return ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", value).status();
    };
    ASSERT_EQ(command(75), DataCenterProto::COMMAND_ACCEPTED);
    const auto initial = state.GetPublishedUpdates(connId, "INV1_P_SET");
    ASSERT_EQ(initial.size(), 1u);
    int64_t stamp = 0;
    DeliverPowerSample(state, initial.front(), 25, &stamp);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 25));

    AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, 10s);
    ASSERT_EQ(command(75), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
    AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, 25s);
    ASSERT_EQ(command(75), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
    // 已过 35 秒时仍在观察，第 65 秒可检查到期的同值刷新。
    AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, 30s);
    ASSERT_EQ(command(75), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), interval == 5 ? 2u : 1u);
    if (interval == 90) {
      AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, 25s);
      ASSERT_EQ(command(75), DataCenterProto::COMMAND_ACCEPTED);
      ASSERT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 2u);
      // 刷新成功后，下一轮观察结束时距上次发布只有 65 秒。
      AGC::GroupManagerTestAccess::AdvanceSetpointTime(manager, kGroup, 65s);
      ASSERT_EQ(command(75), DataCenterProto::COMMAND_ACCEPTED);
      EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 2u);
    }
    const auto writes = state.GetPublishedUpdates(connId, "INV1_P_SET");
    ASSERT_EQ(writes.size(), interval == 0 ? 1u : 2u);
    if (interval != 0) {
      EXPECT_EQ(writes.back().value().decimal_value(), initial.front().value().decimal_value());
      EXPECT_NE(writes.back().agc_dispatch().token(), initial.front().agc_dispatch().token());
    }
    EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
    ASSERT_EQ(command(90), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), writes.size() + 1);
    EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 2u);
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    ExpectMemberEchoes(state, connId, "INV1_P_SET");
    ExpectMemberEchoes(state, connId, "INV2_P_SET");
  }
}

// 验证：新总目标先行，迟到的旧标识只更新总实测，不触发增量成员重发。
TEST(AgcGroupManagerTest, NewCommandSupersedesObservationButStillMeasuresOldGeneration) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-new-generation";
  auto request = MakeGroupReq(kGroup);
  auto *secondMember = request.mutable_config()->mutable_members(1)->mutable_p_set();
  secondMember->set_mode(AGCProto::VALUE_MODE_DELTA);
  secondMember->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  auto first = state.GetPublishedUpdates(connId, "INV1_P_SET");
  auto second = state.GetPublishedUpdates(connId, "INV2_P_SET");
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(second.size(), 1u);
  ASSERT_TRUE(second[0].has_agc_dispatch());
  EXPECT_FALSE(second[0].agc_dispatch().absolute());
  int64_t stamp = 0;
  DeliverPowerSample(state, first[0], 25, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 25));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 90).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto next = state.GetPublishedUpdates(connId, "INV1_P_SET");
  ASSERT_EQ(next.size(), 2u);
  ASSERT_NE(first[0].agc_dispatch().token(), next[1].agc_dispatch().token());
  DeliverPowerSample(state, second[0], 50, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 75));
  DeliverPowerSample(state, next[1], 30, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 80));
  EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 2u);
  // 第二台的绝对目标从 50 到 60 再到 70，两次相邻增量相同也必须分别交付。
  // 本次发布失败后重试仍应从成功发布的 60 算 +10，不得把未发布的 70 当作基准。
  state.FailPublishForTag("INV2_P_SET");
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 105).status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(state.GetFailedPublishCount(connId, "INV2_P_SET"), 1u);
  state.AllowPublishForTag("INV2_P_SET");
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 105).status(), DataCenterProto::COMMAND_ACCEPTED);
  const auto history = state.GetPublishedUpdates(connId, "INV2_P_SET");
  ASSERT_EQ(history.size(), 3u);
  EXPECT_EQ(history[1].value().decimal_value(), "10.00000000000000000000");
  EXPECT_EQ(history[2].value().decimal_value(), "10.00000000000000000000");
  EXPECT_FALSE(history[2].agc_dispatch().absolute());
  EXPECT_EQ(history[1].agc_dispatch().read_target().absolute_target_kw_decimal(), "60.00000000000000000000");
  EXPECT_EQ(history[2].agc_dispatch().read_target().absolute_target_kw_decimal(), "70.00000000000000000000");
  EXPECT_NE(history[1].agc_dispatch().token(), history[2].agc_dispatch().token());
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：写后实测不等下一次周期计算即可上送，反馈事件不绕过最短命令间隔。
TEST(AgcGroupManagerTest, CyclicFeedbackPublishesTotalWithoutAdvancingAllocationClock) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  constexpr auto kGroup = "g-cyclic-feedback";
  auto request = MakeGroupReq(kGroup);
  request.mutable_config()->set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  request.mutable_config()->set_calculation_execution_period_seconds(15);
  request.mutable_config()->set_command_control_period_seconds(15);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForPublishCount(state, connId, "INV2_P_SET", 1u));
  const auto first = state.GetPublishedUpdates(connId, "INV1_P_SET");
  const auto second = state.GetPublishedUpdates(connId, "INV2_P_SET");
  ASSERT_EQ(first.size(), 1u);
  ASSERT_EQ(second.size(), 1u);
  int64_t stamp = 0;
  DeliverPowerSample(state, first.front(), 25, &stamp);
  DeliverPowerSample(state, second.front(), 40, &stamp);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 65));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 75).status(), DataCenterProto::COMMAND_ACCEPTED);
  DeliverPowerSample(state, second.front(), 45, &stamp, [](auto &sample) { sample.clear_agc_feedback(); });
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 70));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 1u);
  EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：DELTA 成员发布零增量时，遥信仍依据绝对目标到上限，不会误判减闭锁。
TEST(AgcGroupManagerTest, DirectionBlocksUseAbsoluteTargetWhenPublishedDeltaIsZero) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  auto request = MakeGroupReq("g-block-delta");
  auto *config = request.mutable_config();
  config->mutable_members()->RemoveLast();
  auto *set = config->mutable_members(0)->mutable_p_set();
  set->set_mode(AGCProto::VALUE_MODE_DELTA);
  set->set_delta_base(AGCProto::DELTA_BASE_CURRENT_MEAS);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 50);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 50));
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-delta", info.conn_id(), "P_CMD", 50).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 0));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC增闭锁", true, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC减闭锁", false, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StopGroup("g-block-delta").ok());
  ExpectMemberEchoes(state, info.conn_id(), "INV1_P_SET");
}

// 验证：闭锁遥信发布失败后，相同设定值重试即使不重发成员设点也能补发闭锁。
TEST(AgcGroupManagerTest, DirectionBlockPublishFailureRetriesWithoutChangingSetpoint) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  std::atomic<bool> failStatus{true};
  ON_CALL(*stub, Publish(_, _, _)).WillByDefault(Invoke(
      [&state, &failStatus](grpc::ClientContext *, const DataCenterProto::PublishRequest &request,
                           DataCenterProto::Empty *) {
        if (request.tag() == "AGC增闭锁" && request.value().has_bool_value() &&
            request.value().bool_value() && failStatus.load()) {
          return grpc::Status(grpc::StatusCode::UNAVAILABLE, "测试模拟闭锁遥信发布失败");
        }
        return state.Publish(request);
      }));
  GroupManager manager("AGC");
  manager.setDataCenterStub(stub);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(MakeGroupReq("g-block-retry"), &info).ok());
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-retry", info.conn_id(), "P_CMD", 150).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 100));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC增闭锁", false, DataCenterProto::QUALITY_BAD));
  const auto publishCount = state.GetPublishCount(info.conn_id(), "INV2_P_SET");
  failStatus.store(false);
  ASSERT_EQ(ExecuteDoubleCommand(&manager, "g-block-retry", info.conn_id(), "P_CMD", 150).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), publishCount);
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC增闭锁", true, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StopGroup("g-block-retry").ok());
}

// 验证：新进程恢复持久化配置时不把旧遥信或输入快照当成已接受的总目标，初始质量为 BAD。
TEST(AgcGroupManagerTest, DirectionBlocksResetToUnknownOnPersistenceRestore) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto configDbPath = dir.path() / "config.db";
  uint32_t connId = 0;
  {
    GroupManager writer("AGC", configDbPath);
    writer.setDataCenterStub(stub);
    AGCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(MakeGroupReq("g-block-restore"), &info).ok());
    connId = info.conn_id();
    ASSERT_EQ(ExecuteDoubleCommand(&writer, "g-block-restore", connId, "P_CMD", 150).status(),
              DataCenterProto::COMMAND_ACCEPTED);
    ASSERT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC增闭锁", true, DataCenterProto::QUALITY_GOOD));
    ASSERT_TRUE(writer.StopGroup("g-block-restore").ok());
  }
  // 让恢复后的订阅确实收到旧命令快照，并以不同的成员设点确认快照已处理。
  PublishDoublePoint(&state, connId, "P_CMD", 75);
  GroupManager reader("AGC", configDbPath);
  reader.setDataCenterStub(stub);
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());
  AGCProto::GroupInfo info;
  ASSERT_TRUE(reader.GetGroup("g-block-restore", &info).ok());
  EXPECT_EQ(info.default_points_size(), 10);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 50));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC增闭锁", false, DataCenterProto::QUALITY_BAD));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC减闭锁", false, DataCenterProto::QUALITY_BAD));
  ASSERT_TRUE(reader.StopGroup("g-block-restore").ok());
}

// 验证：控制组创建后两个控制状态默认启用，并以 BOOL 点发布到 DataCenter 供上位机回读。
TEST(AgcGroupManagerTest, ControlStatesDefaultToEnabledAndPublishBoolReadback) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("g-control-defaults"), &info).ok());
  EXPECT_TRUE(info.function_enabled());
  EXPECT_TRUE(info.remote_enabled());
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AGC功能投入", true));
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AGC远方操作", true));

  ASSERT_TRUE(mgr.StopGroup("g-control-defaults").ok());
}

// 验证：两个控制点仅接受 BOOL，切换成功后会更新 GroupInfo 并发布最终状态回读。
TEST(AgcGroupManagerTest, ControlPointCommandsRequireBoolAndPublishFinalState) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("g-control-command"), &info).ok());

  auto invalid = ExecuteDoubleCommand(&mgr, "g-control-command", info.conn_id(), "AGC功能投入", 0.0);
  EXPECT_EQ(invalid.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(invalid.reject_code(), DataCenterProto::COMMAND_REJECT_UNSUPPORTED_POINT);
  EXPECT_EQ(invalid.reason(), "AGC 控制点仅接受 BOOL 类型");

  auto functionDisabled = ExecuteBoolCommand(&mgr, "g-control-command", info.conn_id(), "AGC功能投入", false);
  EXPECT_EQ(functionDisabled.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(functionDisabled.reject_code(), DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AGC功能投入", false));

  auto remoteDisabled = ExecuteBoolCommand(&mgr, "g-control-command", info.conn_id(), "AGC远方操作", false);
  EXPECT_EQ(remoteDisabled.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(remoteDisabled.reject_code(), DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AGC远方操作", false));

  auto functionBlocked = ExecuteBoolCommand(&mgr, "g-control-command", info.conn_id(), "AGC功能投入", true);
  EXPECT_EQ(functionBlocked.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(functionBlocked.reject_code(), DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
  EXPECT_EQ(functionBlocked.reason(), "AGC 当前不允许远方操作");

  auto remoteEnabled = ExecuteBoolCommand(&mgr, "g-control-command", info.conn_id(), "AGC远方操作", true);
  EXPECT_EQ(remoteEnabled.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AGC远方操作", true));

  AGCProto::GroupInfo current;
  ASSERT_TRUE(mgr.GetGroup("g-control-command", &current).ok());
  EXPECT_FALSE(current.function_enabled());
  EXPECT_TRUE(current.remote_enabled());

  ASSERT_TRUE(mgr.StopGroup("g-control-command").ok());
}

// 验证：功能退出或远方操作关闭时同步总有功命令被拒绝，并沿用通用拒绝状态与文本原因。
TEST(AgcGroupManagerTest, ControlStatesRejectSynchronousPowerCommand) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("g-control-gates"), &info).ok());

  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-gates", info.conn_id(), "AGC功能投入", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  auto functionRejected = ExecuteDoubleCommand(&mgr, "g-control-gates", info.conn_id(), "P_CMD", 60.0);
  EXPECT_EQ(functionRejected.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(functionRejected.reject_code(), DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
  EXPECT_EQ(functionRejected.reason(), "AGC 功能未投入");

  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-gates", info.conn_id(), "AGC功能投入", true).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-gates", info.conn_id(), "AGC远方操作", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  auto remoteRejected = ExecuteDoubleCommand(&mgr, "g-control-gates", info.conn_id(), "P_CMD", 60.0);
  EXPECT_EQ(remoteRejected.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(remoteRejected.reject_code(), DataCenterProto::COMMAND_REJECT_UNSPECIFIED);
  EXPECT_EQ(remoteRejected.reason(), "AGC 当前不允许远方操作");

  ASSERT_TRUE(mgr.StopGroup("g-control-gates").ok());
}

// 验证：功能退出后订阅输入仍更新量测汇总，但不再发布成员控制设定；重新投入后恢复控制。
TEST(AgcGroupManagerTest, FunctionDisabledBlocksSubscribedControlOutputButKeepsMeasurement) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("g-function-disabled"), &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-function-disabled", info.conn_id(), "AGC功能投入", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);

  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 20.0);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 30.0));
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), 0u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), 0u);

  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-function-disabled", info.conn_id(), "AGC功能投入", true).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 20.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 40.0));

  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-function-disabled", info.conn_id(), "AGC功能投入", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-function-disabled", info.conn_id(), "AGC功能投入", true).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV1_P_SET", 2u));
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV2_P_SET", 2u));

  ASSERT_TRUE(mgr.StopGroup("g-function-disabled").ok());
}

// 验证：控制状态在同一运行时停止再启动后保持不变，并在启动时重新发布当前 BOOL 状态。
TEST(AgcGroupManagerTest, RestartKeepsRuntimeControlStatesAndRepublishesThem) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("g-control-restart"), &info).ok());
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AGC功能投入", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AGC远方操作", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(mgr.StopGroup("g-control-restart").ok());
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AGC远方操作", true).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AGC功能投入", true).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AGC功能投入", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_EQ(
      ExecuteBoolCommand(&mgr, "g-control-restart", info.conn_id(), "AGC远方操作", false).status(),
      DataCenterProto::COMMAND_ACCEPTED);
  const auto functionPublishCount = state.GetPublishCount(info.conn_id(), "AGC功能投入");
  const auto remotePublishCount = state.GetPublishCount(info.conn_id(), "AGC远方操作");

  ASSERT_TRUE(mgr.StartGroup("g-control-restart").ok());
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "AGC功能投入", functionPublishCount + 1));
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "AGC远方操作", remotePublishCount + 1));
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AGC功能投入", false));
  EXPECT_TRUE(WaitForLatestBool(state, info.conn_id(), "AGC远方操作", false));

  AGCProto::GroupInfo current;
  ASSERT_TRUE(mgr.GetGroup("g-control-restart", &current).ok());
  EXPECT_FALSE(current.function_enabled());
  EXPECT_FALSE(current.remote_enabled());

  ASSERT_TRUE(mgr.StopGroup("g-control-restart").ok());
}

// 验证：控制状态不写入持久化配置，新的 GroupManager 恢复后按 true/true 初始化并发布。
TEST(AgcGroupManagerTest, RestoreResetsRuntimeControlStatesToEnabled) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto configDbPath = dir.path() / "config.db";
  uint32_t connId = 0;

  {
    GroupManager writer("AGC", configDbPath);
    writer.setDataCenterStub(stub);
    AGCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(MakeGroupReq("g-control-restore"), &info).ok());
    connId = info.conn_id();
    ASSERT_EQ(
        ExecuteBoolCommand(&writer, "g-control-restore", connId, "AGC功能投入", false).status(),
        DataCenterProto::COMMAND_ACCEPTED);
    ASSERT_EQ(
        ExecuteBoolCommand(&writer, "g-control-restore", connId, "AGC远方操作", false).status(),
        DataCenterProto::COMMAND_ACCEPTED);
    ASSERT_TRUE(writer.StopGroup("g-control-restore").ok());
  }

  GroupManager reader("AGC", configDbPath);
  reader.setDataCenterStub(stub);
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());
  AGCProto::GroupInfo restored;
  ASSERT_TRUE(reader.GetGroup("g-control-restore", &restored).ok());
  EXPECT_TRUE(restored.function_enabled());
  EXPECT_TRUE(restored.remote_enabled());
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AGC功能投入", true));
  EXPECT_TRUE(WaitForLatestBool(state, connId, "AGC远方操作", true));

  ASSERT_TRUE(reader.StopGroup("g-control-restore").ok());
}

// 验证：任一成员缺少正的额定容量时，AGC 拒绝创建控制组。
TEST(AgcGroupManagerTest, UpsertGroupRejectsMissingMemberCapacity) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-missing-capacity");
  req.mutable_config()->mutable_members(1)->set_capacity_kw(0.0);

  AGCProto::GroupInfo info;
  const auto status = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_THAT(status.error_message(), ::testing::HasSubstr("inv-2"));
}

// 验证：成员额定容量必须是有限数值，NaN/Inf 不能绕过配置校验。
TEST(AgcGroupManagerTest, UpsertGroupRejectsNonFiniteMemberCapacity) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-non-finite-capacity");
  req.mutable_config()->mutable_members(0)->set_capacity_kw(std::numeric_limits<double>::infinity());

  AGCProto::GroupInfo info;
  const auto status = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_THAT(status.error_message(), ::testing::HasSubstr("inv-1"));
}

// 验证：AGC装机容量默认点发布所有成员额定容量之和。
TEST(AgcGroupManagerTest, PublishesInstalledCapacityDefaultPoint) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  AGCProto::GroupInfo info;
  auto req = MakeGroupReq("g-installed-capacity");
  req.mutable_config()->mutable_members(1)->set_controllable(false);
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());

  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "AGC装机容量", 150.0));
  ASSERT_TRUE(mgr.StopGroup("g-installed-capacity").ok());
}

// 验证：当 DataCenter 已存在相同 (module_name, conn_name) 时，create_only UpsertGroup 返回 ALREADY_EXISTS。
TEST(AgcGroupManagerTest, UpsertGroupCreateOnlyRejectsWhenDataCenterAlreadyHasKey) {
  FakeDataCenterState state;
  state.AddConnection(42, "AGC", "dup");
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("dup");

  AGCProto::GroupInfo info;
  auto st = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：DeleteGroup 会调用 DataCenter.DeleteConnection，并移除本地 group 配置。
TEST(AgcGroupManagerTest, DeleteGroupCallsDataCenterDeleteAndRemovesLocal) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-del");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(state.HasConnection("AGC", "g-del"));

  ASSERT_TRUE(mgr.DeleteGroup("g-del").ok());
  EXPECT_FALSE(state.HasConnection("AGC", "g-del"));

  AGCProto::GroupInfo got;
  auto st = mgr.GetGroup("g-del", &got);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：控制组自动启动已返回但订阅尚未注册时到达的量测，必须由同一订阅的快照补齐。
TEST(AgcGroupManagerTest, StartupSubscriptionSnapshotRecoversMeasurementBeforeRegistration) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  auto barrier = std::make_shared<InputSubscriptionBarrier>();
  ON_CALL(*stub, SubscribeRaw(_, _))
      .WillByDefault(Invoke([&state, barrier](grpc::ClientContext *context, const DataCenterProto::SubscribeRequest &request) {
        barrier->ArriveAndWait();
        return state.Subscribe(request, context).release();
      }));

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto request = MakeGroupReq("g-registration-gap");
  request.mutable_config()->mutable_members(0)->set_controllable(false);
  request.mutable_config()->mutable_members(1)->set_min_kw(10.0);
  request.mutable_config()->mutable_members(1)->set_max_kw(80.0);
  AGCProto::GroupInfo info;
  const auto status = mgr.UpsertGroup(request, &info);
  const bool subscriptionReachedBarrier = barrier->WaitForArrival();
  if (status.ok() && subscriptionReachedBarrier) {
    PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 20.0);
  }
  // 在任何断言退出前释放线程，避免析构停止控制组时等待仍被测试屏障阻塞的订阅。
  barrier->Release();
  ASSERT_TRUE(status.ok()) << status.error_message();
  ASSERT_TRUE(subscriptionReachedBarrier);
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调有功下限", 30.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调有功上限", 100.0, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(mgr.StopGroup("g-registration-gap").ok());
}

// 验证：初始化旧快照读取后实时量测已更新时，独立 GetLatest 不能再写回旧值覆盖订阅输入。
TEST(AgcGroupManagerTest, StartupSnapshotCannotOverwriteNewerSubscriptionMeasurement) {
  FakeDataCenterState state;
  constexpr uint32_t connId = 41;
  state.AddConnection(connId, "AGC", "g-snapshot-overwrite");
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 20.0);
  auto stub = MakeStub(&state);
  auto snapshotCaptured = std::make_shared<InputSubscriptionBarrier>();
  std::atomic<unsigned> separateSnapshotReads{0};
  ON_CALL(*stub, GetLatest(_, _, _))
      .WillByDefault(Invoke([&](grpc::ClientContext*, const DataCenterProto::GetLatestRequest &request,
                               DataCenterProto::GetLatestResponse *response) {
        ++separateSnapshotReads;
        const auto status = state.GetLatest(request, response);
        snapshotCaptured->Release();
        // 只有旧业务才会调用此独立快照：先确认订阅新值已计算，再让旧快照返回。
        EXPECT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 60.0));
        return status;
      }));
  ON_CALL(*stub, SubscribeRaw(_, _))
      .WillByDefault(Invoke([&state, snapshotCaptured](grpc::ClientContext *context, const DataCenterProto::SubscribeRequest &request) {
        if (!request.snapshot()) {
          snapshotCaptured->WaitForRelease();
        }
        auto reader = state.Subscribe(request, context);
        PublishDoublePoint(&state, request.conn_id(), "INV1_P_MEAS", 20.0);
        PublishDoublePoint(&state, request.conn_id(), "INV2_P_MEAS", 40.0);
        return reader.release();
      }));

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto request = MakeGroupReq("g-snapshot-overwrite");
  request.set_create_only(false);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1u));
  PublishDoublePoint(&state, connId, "P_CMD", 90.0);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 60.0));
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 60.0));
  EXPECT_EQ(separateSnapshotReads.load(), 0u);
  ASSERT_TRUE(mgr.StopGroup("g-snapshot-overwrite").ok());
}

// 验证：默认限值点注册后，固定出力缺测使限值与闭锁质量均为 BAD，恢复后用已接受目标重判。
TEST(AgcGroupManagerTest, UpsertGroupRegistersAndPublishesDefaultLimitPoints) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-default-limit");
  req.mutable_config()->mutable_members(0)->set_controllable(false);
  req.mutable_config()->mutable_members(1)->set_min_kw(10.0);
  req.mutable_config()->mutable_members(1)->set_max_kw(80.0);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_NE(info.conn_id(), 0u);

  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "理论可调有功下限", 10.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "理论可调有功上限", 80.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调有功下限", 10.0, DataCenterProto::QUALITY_BAD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调有功上限", 80.0, DataCenterProto::QUALITY_BAD));
  ASSERT_EQ(ExecuteDoubleCommand(&mgr, "g-default-limit", info.conn_id(), "P_CMD", 30).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 30));
  for (const auto *tag : {"AGC增闭锁", "AGC减闭锁"}) {
    EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), tag, false, DataCenterProto::QUALITY_BAD));
  }

  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 20.0);
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调有功下限", 30.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDoubleWithQuality(
      state, info.conn_id(), "当前可调有功上限", 100.0, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC增闭锁", false, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC减闭锁", true, DataCenterProto::QUALITY_GOOD));

  ASSERT_TRUE(mgr.StopGroup("g-default-limit").ok());
}

// 验证：当 DataCenter 删除失败时，DeleteGroup 标记 PENDING_DELETE 且保留本地配置以便重试。
TEST(AgcGroupManagerTest, DeleteGroupFailureMarksPendingDeleteAndKeepsLocal) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("g-fail");
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-fail");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());

  auto st = mgr.DeleteGroup("g-fail");
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INTERNAL);

  AGCProto::GroupInfo got;
  ASSERT_TRUE(mgr.GetGroup("g-fail", &got).ok());
  EXPECT_EQ(got.state(), AGCProto::GROUP_STATE_PENDING_DELETE);
  EXPECT_FALSE(got.last_error().empty());
}

// 验证：StopGroup 不会把 PENDING_DELETE 状态清回 STOPPED。
TEST(AgcGroupManagerTest, StopGroupKeepsPendingDeleteState) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("g-pending-stop");
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-pending-stop");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_EQ(mgr.DeleteGroup("g-pending-stop").error_code(), grpc::StatusCode::INTERNAL);
  ASSERT_TRUE(mgr.StopGroup("g-pending-stop").ok());

  AGCProto::GroupInfo got;
  ASSERT_TRUE(mgr.GetGroup("g-pending-stop", &got).ok());
  EXPECT_EQ(got.state(), AGCProto::GROUP_STATE_PENDING_DELETE);
}

// 验证：当 ValueSpec 使用 BASE_TAG 时，UpsertGroup 会把 base_tag 一并注册到 DataCenter 连接标签注册表。
TEST(AgcGroupManagerTest, UpsertGroupRegistersBaseTagToDataCenterConnTags) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext *, const DataCenterProto::UpsertConnTagsRequest &req, DataCenterProto::Empty *) {
        EXPECT_NE(req.conn_id(), 0u);
        EXPECT_TRUE(req.replace());

        std::unordered_set<std::string> tags;
        for (const auto &t : req.tags()) {
          tags.emplace(t);
        }
        EXPECT_TRUE(tags.contains("P_CMD"));
        EXPECT_TRUE(tags.contains("P_BASE"));
        EXPECT_TRUE(tags.contains("INV1_P_MEAS"));
        EXPECT_TRUE(tags.contains("INV1_P_SET"));
        EXPECT_TRUE(tags.contains("INV2_P_MEAS"));
        EXPECT_TRUE(tags.contains("INV2_P_SET"));
        EXPECT_TRUE(tags.contains("AGC单机命令回显/INV1_P_SET"));
        EXPECT_TRUE(tags.contains("AGC单机命令回显/INV2_P_SET"));
        EXPECT_TRUE(tags.contains("P_TOTAL"));
        EXPECT_TRUE(tags.contains("理论可调有功下限"));
        EXPECT_TRUE(tags.contains("理论可调有功上限"));
        EXPECT_TRUE(tags.contains("当前可调有功下限"));
        EXPECT_TRUE(tags.contains("当前可调有功上限"));
        EXPECT_TRUE(tags.contains("调节返回值"));
        EXPECT_TRUE(tags.contains("AGC装机容量"));
        EXPECT_TRUE(tags.contains("AGC功能投入"));
        EXPECT_TRUE(tags.contains("AGC远方操作"));
        EXPECT_TRUE(tags.contains("AGC增闭锁"));
        EXPECT_TRUE(tags.contains("AGC减闭锁"));
        return grpc::Status::OK;
      }));

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-base");
  req.mutable_config()->mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
  req.mutable_config()->mutable_p_cmd()->set_delta_base(AGCProto::DELTA_BASE_BASE_TAG);
  req.mutable_config()->mutable_p_cmd()->set_base_tag("P_BASE");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
}

// 验证：保留给 AGC 默认点的 tag 不能被用户配置点复用。
TEST(AgcGroupManagerTest, UpsertGroupRejectsReservedDefaultPointTag) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-reserved-tag");
  req.mutable_config()->mutable_p_cmd()->mutable_signal()->set_tag("理论可调有功上限");

  AGCProto::GroupInfo info;
  auto st = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：调节返回值等于 AGC 接受的工程控制值，并保留输入命令的质量和时间戳。
TEST(AgcGroupManagerTest, 调节返回值等于接受控制值并保留质量时间戳) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-accepted-command-echo");
  req.mutable_config()->mutable_p_cmd()->mutable_signal()->set_scale(2.0);
  req.mutable_config()->mutable_p_cmd()->mutable_signal()->set_offset(5.0);
  req.mutable_config()->mutable_members(0)->set_capacity_kw(1000.0);
  req.mutable_config()->mutable_members(1)->set_capacity_kw(1000.0);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());

  DataCenterProto::ExecuteCommandRequest command;
  command.mutable_dst()->set_conn_id(info.conn_id());
  command.mutable_dst()->set_conn_name("g-accepted-command-echo");
  command.mutable_dst()->set_tag("P_CMD");
  command.mutable_value()->set_int_value(30);
  command.set_quality(DataCenterProto::QUALITY_BAD);
  command.set_ts_ms(987654);

  DataCenterProto::ExecuteCommandResponse response;
  ASSERT_TRUE(mgr.ExecuteCommand(command, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_DOUBLE_EQ(response.accepted_value(), 65.0);
  EXPECT_EQ(response.accepted_value_decimal(), "65.00000000000000000000");
  EXPECT_TRUE(WaitForLatestDoubleWithQualityAndTs(
      state, info.conn_id(), "调节返回值", 65.0,
      DataCenterProto::QUALITY_BAD, 987654));

  ASSERT_TRUE(mgr.StopGroup("g-accepted-command-echo").ok());
}

// 验证：两种模式下限幅接受即增闭锁，拒绝不覆盖已接受目标，通信恢复后自动解除并重分配。
TEST(AgcGroupManagerTest, SynchronousAbsoluteUpperLimitPolicyPreservesAcceptedRequestInBothModes) {
  for (const auto mode : {AGVC::kEventTriggered<AGCProto::ControlMode>, AGVC::kPeriodicAllocation<AGCProto::ControlMode>}) {
    SCOPED_TRACE(mode);
    for (const auto policy : {AGCProto::UPPER_LIMIT_POLICY_REJECT, AGCProto::UPPER_LIMIT_POLICY_CLAMP}) {
      SCOPED_TRACE(policy);
      constexpr auto kGroup = "g-command-upper-limit-policy";
      constexpr auto kPublishTimeout = std::chrono::seconds(8);
      const bool clamp = policy == AGCProto::UPPER_LIMIT_POLICY_CLAMP;
      FakeDataCenterState state;
      GroupManager manager("AGC");
      manager.setDataCenterStub(MakeStub(&state));
      auto request = MakeGroupReq(kGroup);
      auto *config = request.mutable_config();
      config->set_control_mode(mode);
      if (mode == AGVC::kPeriodicAllocation<AGCProto::ControlMode>) {
        config->set_calculation_execution_period_seconds(1);
        config->set_command_control_period_seconds(4);
      }
      if (clamp) {
        config->set_upper_limit_policy(policy);
      }
      config->mutable_outputs()->mutable_p_total_target()->set_tag("P_TARGET");
      config->mutable_members(1)->mutable_communication_state()->set_tag("HEALTH2");
      AGCProto::GroupInfo info;
      ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
      const auto connId = info.conn_id();
      ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1u));
      // 离线样本使用较早的源时间，避免同毫秒的恢复样本被视为旧心跳。
      PublishCommunication(&state, connId, "HEALTH2", 2, DataCenterProto::QUALITY_GOOD, 1000);
      ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 50));

      ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 30).status(),
                DataCenterProto::COMMAND_ACCEPTED);
      ExpectDirectionBlocksNow(state, connId, false, false);
      ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 30));
      ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", 30));
      ASSERT_TRUE(WaitForLatestDouble(state, connId, "调节返回值", 30));

      const auto firstMemberWrites = state.GetPublishCount(connId, "INV1_P_SET");
      const auto response = ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 120);
      ExpectDirectionBlocksNow(state, connId, clamp, false);
      if (clamp) {
        ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
        EXPECT_DOUBLE_EQ(response.requested_value(), 120);
        EXPECT_DOUBLE_EQ(response.accepted_value(), 50);
        EXPECT_EQ(response.requested_value_decimal(), "120.00000000000000000000");
        EXPECT_EQ(response.accepted_value_decimal(), "50.00000000000000000000");
        ASSERT_TRUE(state.WaitForPublishCount(connId, "INV1_P_SET", firstMemberWrites + 1, kPublishTimeout));
      } else {
        EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
        EXPECT_EQ(response.reject_code(), DataCenterProto::COMMAND_REJECT_OVER_UPPER_LIMIT);
        EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), firstMemberWrites);
      }
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", clamp ? 50 : 30));
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", clamp ? 50 : 30));
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "调节返回值", clamp ? 120 : 30));

      const auto belowLimit = ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", -1);
      EXPECT_EQ(belowLimit.status(), DataCenterProto::COMMAND_REJECTED);
      EXPECT_EQ(belowLimit.reject_code(), DataCenterProto::COMMAND_REJECT_BELOW_LOWER_LIMIT);
      ExpectDirectionBlocksNow(state, connId, clamp, false);

      PublishCommunication(&state, connId, "HEALTH2", 1);
      ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 150));
      EXPECT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC增闭锁", false, DataCenterProto::QUALITY_GOOD));
      ASSERT_TRUE(state.WaitForPublishCount(connId, "INV2_P_SET", 1, kPublishTimeout));
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", clamp ? 40 : 10));
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", clamp ? 80 : 20));
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "P_TARGET", clamp ? 120 : 30));
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "调节返回值", clamp ? 120 : 30));
      ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    }
  }
}

// 验证：实时命令输入会将工程量、质量与时间戳回显到调节返回值默认点。
TEST(AgcGroupManagerTest, RealtimeCommandPublishesEngineeringCommandEcho) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-cmd-echo");
  req.mutable_config()->mutable_p_cmd()->mutable_signal()->set_scale(2.0);
  req.mutable_config()->mutable_p_cmd()->mutable_signal()->set_offset(5.0);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  DataCenterProto::PublishRequest publishReq;
  publishReq.set_conn_id(info.conn_id());
  publishReq.set_tag("P_CMD");
  publishReq.mutable_value()->set_int_value(500);
  publishReq.set_ts_ms(123456);
  publishReq.set_quality(DataCenterProto::QUALITY_BAD);
  ASSERT_TRUE(state.Publish(publishReq).ok());

  EXPECT_TRUE(WaitForLatestDoubleWithQualityAndTs(
      state, info.conn_id(), "调节返回值", 1005.0, DataCenterProto::QUALITY_BAD, 123456));

  ASSERT_TRUE(mgr.StopGroup("g-cmd-echo").ok());
}

// 验证：缺少命令 tag 会返回 INVALID_ARGUMENT。
TEST(AgcGroupManagerTest, UpsertGroupRejectsMissingCommandTag) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-missing-cmd");
  req.mutable_config()->mutable_p_cmd()->mutable_signal()->set_tag("");

  AGCProto::GroupInfo info;
  auto st = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：重复的 member_name 会返回 INVALID_ARGUMENT。
TEST(AgcGroupManagerTest, UpsertGroupRejectsDuplicateMemberName) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-dup-member");
  req.mutable_config()->mutable_members(1)->set_member_name("inv-1");

  AGCProto::GroupInfo info;
  auto st = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：缺少成员量测点 tag 会返回 INVALID_ARGUMENT。
TEST(AgcGroupManagerTest, UpsertGroupRejectsMissingMemberMeasTag) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-missing-meas");
  req.mutable_config()->mutable_members(0)->mutable_p_meas()->set_tag("");

  AGCProto::GroupInfo info;
  auto st = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：可控成员缺少设定点时返回 INVALID_ARGUMENT。
TEST(AgcGroupManagerTest, UpsertGroupRejectsMissingMemberSetpointForControllable) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-missing-set");
  req.mutable_config()->mutable_members(0)->clear_p_set();

  AGCProto::GroupInfo info;
  auto st = mgr.UpsertGroup(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：StopGroup 在 STOPPED 状态下幂等返回 OK。
TEST(AgcGroupManagerTest, StopGroupIsIdempotentWhenStopped) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-stop-idem");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-stop-idem").ok());
  ASSERT_TRUE(mgr.StopGroup("g-stop-idem").ok());

  AGCProto::GroupInfo got;
  ASSERT_TRUE(mgr.GetGroup("g-stop-idem", &got).ok());
  EXPECT_EQ(got.state(), AGCProto::GROUP_STATE_STOPPED);
}

// 验证：控制组运行中不允许更新配置。
TEST(AgcGroupManagerTest, UpsertGroupRejectsWhenRunning) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-running");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StartGroup("g-running").ok());

  auto updateReq = MakeGroupReq("g-running");
  updateReq.set_create_only(false);
  updateReq.mutable_config()->mutable_members(0)->set_weight(10);

  AGCProto::GroupInfo updated;
  auto st = mgr.UpsertGroup(updateReq, &updated);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  ASSERT_TRUE(mgr.StopGroup("g-running").ok());
}

// 验证：PENDING_DELETE 状态下不允许启动控制组。
TEST(AgcGroupManagerTest, StartGroupRejectsWhenPendingDelete) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("g-pending");
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-pending");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  auto del = mgr.DeleteGroup("g-pending");
  EXPECT_EQ(del.error_code(), grpc::StatusCode::INTERNAL);

  auto st = mgr.StartGroup("g-pending");
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：显式 StartGroup 完成初始输入快照后，无输入时不会按固定周期重复发布测量或成员设定。
TEST(AgcGroupManagerTest, ExplicitStartUsesInitialSnapshotWithoutPeriodicRepublish) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-initial-snapshot");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-initial-snapshot").ok());
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 20.0);

  ASSERT_TRUE(mgr.StartGroup("g-initial-snapshot").ok());
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 30.0));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 20.0));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 40.0));
  ControlPublishCounts initialCounts;
  ASSERT_TRUE(WaitForInitialPublishCountsToSettle(state, info.conn_id(), &initialCounts));
  // 成员相同设定仍然只下发一次，测量发布次数取完成初始化后的精确基线。
  EXPECT_EQ(initialCounts[1], 1u);
  EXPECT_EQ(initialCounts[2], 1u);
  std::this_thread::sleep_for(std::chrono::milliseconds(350));
  EXPECT_EQ(CaptureControlPublishCounts(state, info.conn_id()), initialCounts);

  ASSERT_TRUE(mgr.StopGroup("g-initial-snapshot").ok());
}

// 验证：控制组重新启动时，即使初始快照值未变化，也会重新触发一次事件控制。
TEST(AgcGroupManagerTest, RestartGroupReusesInitialSnapshotWithoutWaitingForNewInput) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-restart-snapshot");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-restart-snapshot").ok());
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 20.0);

  ASSERT_TRUE(mgr.StartGroup("g-restart-snapshot").ok());
  ASSERT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV1_P_SET", 1u));
  ASSERT_TRUE(mgr.StopGroup("g-restart-snapshot").ok());

  ASSERT_TRUE(mgr.StartGroup("g-restart-snapshot").ok());
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV1_P_SET", 2u));
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV2_P_SET", 2u));

  ASSERT_TRUE(mgr.StopGroup("g-restart-snapshot").ok());
}

// 验证：重新启动时即使只有同值总设定快照、没有成员量测，也必须重新下发成员设定。
TEST(AgcGroupManagerTest, RestartGroupUsesCommandOnlySnapshotWithoutWaitingForMeasurement) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(MakeGroupReq("g-command-only-restart"), &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-command-only-restart").ok());
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);

  ASSERT_TRUE(mgr.StartGroup("g-command-only-restart").ok());
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 20.0));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 40.0));
  ASSERT_TRUE(mgr.StopGroup("g-command-only-restart").ok());
  const auto firstMemberPublishes = state.GetPublishCount(info.conn_id(), "INV1_P_SET");
  const auto secondMemberPublishes = state.GetPublishCount(info.conn_id(), "INV2_P_SET");

  ASSERT_TRUE(mgr.StartGroup("g-command-only-restart").ok());
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV1_P_SET", firstMemberPublishes + 1));
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV2_P_SET", secondMemberPublishes + 1));
  ASSERT_TRUE(mgr.StopGroup("g-command-only-restart").ok());
}

// 验证：控制组启动后，运行中收到新的总设定输入会触发一次控制发布，输出点按工程量写入 DataCenter。
TEST(AgcGroupManagerTest, RuntimeCommandUpdateTriggersControlAfterStart) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-runtime-cmd");
  req.mutable_config()->mutable_outputs()->mutable_p_total_meas()->set_scale(2.0);
  req.mutable_config()->mutable_outputs()->mutable_p_total_meas()->set_offset(5.0);
  req.mutable_config()->mutable_members(0)->mutable_p_set()->mutable_signal()->set_scale(2.0);
  req.mutable_config()->mutable_members(0)->mutable_p_set()->mutable_signal()->set_offset(5.0);
  req.mutable_config()->mutable_members(1)->mutable_p_set()->mutable_signal()->set_scale(2.0);
  req.mutable_config()->mutable_members(1)->mutable_p_set()->mutable_signal()->set_offset(5.0);

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 20.0);

  ASSERT_TRUE(mgr.StartGroup("g-runtime-cmd").ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), 0u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), 0u);

  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 30.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 20.0));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 40.0));

  ASSERT_TRUE(mgr.StopGroup("g-runtime-cmd").ok());
}

// 验证：四路量测先后更新时，总实时测量始终发布四路工程量之和，即使没有新的控制命令。
TEST(AgcGroupManagerTest, 四路量测实时汇总不依赖新命令) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeFourMemberGroupReq("g-four-meas-total");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-four-meas-total").ok());
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 35.895);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 35.920);
  PublishDoublePoint(&state, info.conn_id(), "INV3_P_MEAS", 35.901);
  PublishDoublePoint(&state, info.conn_id(), "INV4_P_MEAS", 35.898);

  ASSERT_TRUE(mgr.StartGroup("g-four-meas-total").ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 143.614));
  for (const char *tag : {"INV1_P_SET", "INV2_P_SET", "INV3_P_SET", "INV4_P_SET"}) {
    EXPECT_EQ(state.GetPublishCount(info.conn_id(), tag), 0u);
  }

  const auto publishCountBeforeUpdate = state.GetPublishCount(info.conn_id(), "P_TOTAL");
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 36.492);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 36.485);
  PublishDoublePoint(&state, info.conn_id(), "INV3_P_MEAS", 36.491);
  PublishDoublePoint(&state, info.conn_id(), "INV4_P_MEAS", 36.506);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 145.974));
  EXPECT_GT(state.GetPublishCount(info.conn_id(), "P_TOTAL"), publishCountBeforeUpdate);
  for (const char *tag : {"INV1_P_SET", "INV2_P_SET", "INV3_P_SET", "INV4_P_SET"}) {
    EXPECT_EQ(state.GetPublishCount(info.conn_id(), tag), 0u);
  }

  ASSERT_TRUE(mgr.StopGroup("g-four-meas-total").ok());
}

// 验证：两路兼容场景下，未下发总设定时成员量测变化仍驱动总实时测量值更新。
TEST(AgcGroupManagerTest, MeasurementUpdatesPublishRealtimeTotalWithoutCommand) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-meas-only-total");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-meas-only-total").ok());
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 20.0);

  ASSERT_TRUE(mgr.StartGroup("g-meas-only-total").ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 30.0));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), 0u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), 0u);

  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 15.0);
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "P_TOTAL", 2u));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 35.0));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), 0u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), 0u);

  ASSERT_TRUE(mgr.StopGroup("g-meas-only-total").ok());
}

// 验证：控制组运行中收到新的成员量测输入时，会重新触发一次控制计算。
TEST(AgcGroupManagerTest, RuntimeMeasurementUpdateTriggersRecalculation) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-runtime-meas");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 20.0);

  ASSERT_TRUE(mgr.StartGroup("g-runtime-meas").ok());
  ASSERT_TRUE(WaitForPublishCount(state, info.conn_id(), "P_TOTAL", 1u));
  ASSERT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV1_P_SET", 1u));
  ASSERT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV2_P_SET", 1u));
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 30.0));

  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 15.0);
  EXPECT_TRUE(WaitForPublishCount(state, info.conn_id(), "P_TOTAL", 2u));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 35.0));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), 1u);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), 1u);

  ASSERT_TRUE(mgr.StopGroup("g-runtime-meas").ok());
}

// 验证：控制组显式启动并完成首轮发布后，运行中收到重复的同值输入时，不会重复触发控制发布。
TEST(AgcGroupManagerTest, DuplicateRuntimeCommandDoesNotRepublish) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  GroupManager mgr("AGC");
  mgr.setDataCenterStub(stub);
  auto req = MakeGroupReq("g-duplicate-cmd");

  AGCProto::GroupInfo info;
  ASSERT_TRUE(mgr.UpsertGroup(req, &info).ok());
  ASSERT_TRUE(mgr.StopGroup("g-duplicate-cmd").ok());
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);
  PublishDoublePoint(&state, info.conn_id(), "INV1_P_MEAS", 10.0);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 20.0);

  ASSERT_TRUE(mgr.StartGroup("g-duplicate-cmd").ok());
  ASSERT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV1_P_SET", 1u));
  ASSERT_TRUE(WaitForPublishCount(state, info.conn_id(), "INV2_P_SET", 1u));
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1u));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 30.0));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 20.0));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 40.0));
  ControlPublishCounts initialCounts;
  ASSERT_TRUE(WaitForInitialPublishCountsToSettle(state, info.conn_id(), &initialCounts));
  EXPECT_EQ(initialCounts[1], 1u);
  EXPECT_EQ(initialCounts[2], 1u);
  const auto echoCount = state.GetPublishCount(info.conn_id(), "调节返回值");
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 60.0);
  // 回显次数确认重复命令已被订阅处理，随后严格核对控制发布计数没有增加。
  ASSERT_TRUE(WaitForPublishCount(state, info.conn_id(), "调节返回值", echoCount + 1));
  std::this_thread::sleep_for(std::chrono::milliseconds(120));
  EXPECT_EQ(CaptureControlPublishCounts(state, info.conn_id()), initialCounts);

  ASSERT_TRUE(mgr.StopGroup("g-duplicate-cmd").ok());
}

// 验证：UpsertGroup 会把控制组配置落盘，随后新的 GroupManager 恢复后会自动启动可运行控制组。
TEST(AgcGroupManagerTest, RestorePersistedGroupsLoadsGroupConfigFromLocalStore) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto configDbPath = dir.path() / "config.db";

  {
    GroupManager writer("AGC", configDbPath);
    writer.setDataCenterStub(stub);

    auto req = MakeGroupReq("g-persist");
    req.mutable_config()->set_setpoint_refresh_interval_seconds(90);
    AGCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(req, &info).ok());
    ASSERT_NE(info.conn_id(), 0u);
  }

  GroupManager reader("AGC", configDbPath);
  reader.setDataCenterStub(stub);
  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext *, const DataCenterProto::UpsertConnTagsRequest &request,
                          DataCenterProto::Empty *) {
        EXPECT_THAT(request.tags(), ::testing::Contains("AGC单机命令回显/INV1_P_SET"));
        EXPECT_THAT(request.tags(), ::testing::Contains("AGC单机命令回显/INV2_P_SET"));
        return grpc::Status::OK;
      }));
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());

  AGCProto::GroupInfo got;
  ASSERT_TRUE(reader.GetGroup("g-persist", &got).ok());
  EXPECT_EQ(got.config().group_name(), "g-persist");
  EXPECT_TRUE(got.supports_setpoint_refresh_interval());
  EXPECT_EQ(got.config().setpoint_refresh_interval_seconds(), 90u);
  EXPECT_EQ(got.state(), AGCProto::GROUP_STATE_RUNNING);
  EXPECT_TRUE(got.last_error().empty());
  EXPECT_NE(got.conn_id(), 0u);
  ASSERT_TRUE(reader.StopGroup("g-persist").ok());
  EXPECT_EQ(state.GetPublishCount(got.conn_id(), "AGC单机命令回显/INV1_P_SET"), 0u);
  EXPECT_EQ(state.GetPublishCount(got.conn_id(), "AGC单机命令回显/INV2_P_SET"), 0u);
}

// 验证：恢复旧配置后自动启动控制组内功能，回读显式返回刷新能力和 0，保留原落盘配置。
TEST(AgcGroupManagerTest, RestorePersistedGroupsAutoStartsReadyGroup) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto configDbPath = dir.path() / "config.db";
  uint32_t restoredConnId = 0;

  {
    GroupManager writer("AGC", configDbPath);
    writer.setDataCenterStub(stub);

    auto req = MakeGroupReq("g-auto-restore");
    ASSERT_FALSE(req.config().has_setpoint_refresh_interval_seconds());
    AGCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(req, &info).ok());
    restoredConnId = info.conn_id();
    ASSERT_NE(restoredConnId, 0u);
  }

  GroupManager reader("AGC", configDbPath);
  reader.setDataCenterStub(stub);
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());

  AGCProto::GroupInfo got;
  ASSERT_TRUE(reader.GetGroup("g-auto-restore", &got).ok());
  EXPECT_TRUE(got.supports_setpoint_refresh_interval());
  EXPECT_TRUE(got.config().has_setpoint_refresh_interval_seconds());
  EXPECT_EQ(got.config().setpoint_refresh_interval_seconds(), 0u);
  AGCProto::ListGroupsResponse listed;
  ASSERT_TRUE(reader.ListGroups(&listed).ok());
  ASSERT_EQ(listed.groups_size(), 1);
  EXPECT_TRUE(listed.groups(0).supports_setpoint_refresh_interval());
  EXPECT_TRUE(listed.groups(0).config().has_setpoint_refresh_interval_seconds());
  EXPECT_EQ(listed.groups(0).config().setpoint_refresh_interval_seconds(), 0u);
  AGCProto::GroupsConfig persisted;
  ASSERT_TRUE(AGC::AGCGroupStore(configDbPath).Load(&persisted).ok());
  ASSERT_EQ(persisted.persisted_groups_size(), 1);
  EXPECT_FALSE(persisted.persisted_groups(0).config().has_setpoint_refresh_interval_seconds());
  EXPECT_EQ(got.state(), AGCProto::GROUP_STATE_RUNNING);
  EXPECT_TRUE(got.last_error().empty());
  EXPECT_EQ(got.conn_id(), restoredConnId);
  EXPECT_TRUE(WaitForSubscriptionCount(state, restoredConnId, 1u));

  ASSERT_TRUE(reader.StopGroup("g-auto-restore").ok());
}

// 验证：DeleteGroup 进入 PENDING_DELETE 后会落盘，重启后仍阻止启动控制组。
TEST(AgcGroupManagerTest, RestorePersistedGroupsLoadsPendingDeleteStateAfterRestart) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  state.FailDeleteForConnName("g-pending-persist");
  auto stub = MakeStub(&state);
  const auto configDbPath = dir.path() / "config.db";

  {
    GroupManager writer("AGC", configDbPath);
    writer.setDataCenterStub(stub);

    auto req = MakeGroupReq("g-pending-persist");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(req, &info).ok());

    auto status = writer.DeleteGroup("g-pending-persist");
    ASSERT_EQ(status.error_code(), grpc::StatusCode::INTERNAL);
  }

  GroupManager reader("AGC", configDbPath);
  reader.setDataCenterStub(stub);
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());

  AGCProto::GroupInfo got;
  ASSERT_TRUE(reader.GetGroup("g-pending-persist", &got).ok());
  EXPECT_EQ(got.state(), AGCProto::GROUP_STATE_PENDING_DELETE);
  EXPECT_TRUE(got.last_error().empty());
  EXPECT_NE(got.conn_id(), 0u);

  auto status = reader.StartGroup("g-pending-persist");
  EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：DeleteGroup 会同步更新本地落盘文件，重启恢复后不会重新出现已删除控制组。
TEST(AgcGroupManagerTest, DeleteGroupRemovesPersistedConfig) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto configDbPath = dir.path() / "config.db";

  {
    GroupManager writer("AGC", configDbPath);
    writer.setDataCenterStub(stub);

    auto req = MakeGroupReq("g-removed");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(req, &info).ok());
    ASSERT_TRUE(writer.DeleteGroup("g-removed").ok());
  }

  GroupManager reader("AGC", configDbPath);
  reader.setDataCenterStub(stub);
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());

  AGCProto::GroupInfo got;
  auto status = reader.GetGroup("g-removed", &got);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：确认后的成员固定控制参数可查询，并在新的 GroupManager 中从独立 SQLite 配置恢复。
TEST(AgcGroupManagerTest, ConfirmedControlProfilePersistsAcrossManagerRestart) {
  ScopedTempDir dir;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  const auto configDbPath = dir.path() / "config.db";

  {
    GroupManager writer("AGC", configDbPath);
    writer.setDataCenterStub(stub);
    auto request = MakeGroupReq("g-profile");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(writer.UpsertGroup(request, &info).ok());
    ASSERT_TRUE(writer.StopGroup("g-profile").ok());

    AGCProto::GroupControlProfile profile;
    profile.set_group_name("g-profile");
    auto *member1 = profile.add_members();
    member1->set_member_name("inv-1");
    member1->set_up_p_gain(0.4);
    member1->set_up_i_gain(0.02);
    member1->set_integral_limit_kw(20.0);
    auto *member2 = profile.add_members();
    member2->set_member_name("inv-2");
    member2->set_down_p_gain(0.7);
    member2->set_down_i_gain(0.03);
    member2->set_integral_limit_kw(30.0);

    AGCProto::GroupControlProfile confirmed;
    ASSERT_TRUE(writer.ConfirmControlProfile(profile, &confirmed).ok());
    EXPECT_EQ(confirmed.version(), 1u);
  }

  GroupManager reader("AGC", configDbPath);
  reader.setDataCenterStub(stub);
  ASSERT_TRUE(reader.LoadPersistedConfig().ok());

  AGCProto::GroupControlProfile restored;
  ASSERT_TRUE(reader.GetControlProfile("g-profile", &restored).ok());
  ASSERT_EQ(restored.members_size(), 2);
  EXPECT_EQ(restored.version(), 1u);
  EXPECT_DOUBLE_EQ(restored.members(0).up_p_gain(), 0.4);
  EXPECT_DOUBLE_EQ(restored.members(1).down_p_gain(), 0.7);
  ASSERT_TRUE(reader.StopGroup("g-profile").ok());
}

// 验证：坏品质不能解除成员增闭锁，组闭锁按接受总目标判断，成员解除后沿用该目标重分配。
TEST(AgcGroupManagerTest, ExternalIncreaseBlockKeepsLatestAcceptedTotalInBothModes) {
  for (const auto mode : {AGVC::kEventTriggered<AGCProto::ControlMode>, AGVC::kPeriodicAllocation<AGCProto::ControlMode>}) {
    SCOPED_TRACE(mode);
    constexpr auto kGroup = "g-external-direction-block";
    FakeDataCenterState state;
    std::atomic<unsigned> directionSnapshots{0};
    auto stub = MakeStub(&state);
    ON_CALL(*stub, GetLatest(_, _, _))
        .WillByDefault(Invoke([&](grpc::ClientContext *, const DataCenterProto::GetLatestRequest &request,
                                 DataCenterProto::GetLatestResponse *response) {
          if (std::find(request.tags().begin(), request.tags().end(), "ZZ_BLOCK_UP") != request.tags().end() &&
              directionSnapshots.fetch_add(1) == 0) {
            return grpc::Status(grpc::StatusCode::UNAVAILABLE, "测试模拟首次闭锁快照不可用");
          }
          return state.GetLatest(request, response);
        }));
    GroupManager manager("AGC");
    manager.setDataCenterStub(stub);
    auto request = MakeGroupReq(kGroup);
    auto *config = request.mutable_config();
    config->set_control_mode(mode);
    if (mode == AGVC::kPeriodicAllocation<AGCProto::ControlMode>) {
      config->set_calculation_execution_period_seconds(1);
      config->set_command_control_period_seconds(4);
    }
    for (auto &member : *config->mutable_members()) {
      member.set_capacity_kw(100);
      member.set_weight(1);
    }
    config->mutable_members(0)->mutable_increase_block_input()->set_tag("ZZ_BLOCK_UP");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    const auto connId = info.conn_id();
    PublishDoublePoint(&state, connId, "INV1_P_MEAS", 30);
    PublishBoolPoint(&state, connId, "ZZ_BLOCK_UP", true);
    PublishDoublePoint(&state, connId, "P_CMD", 80);
    ASSERT_TRUE(manager.StartGroup(kGroup).ok());
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 30));
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 50));
    EXPECT_GE(directionSnapshots.load(), 2u);
    const auto initialWrites = state.GetPublishedUpdates(connId, "INV1_P_SET");
    ASSERT_FALSE(initialWrites.empty());
    double firstSetpoint = 0;
    ASSERT_TRUE(PointValueToDoubleForTest(initialWrites.front().value(), &firstSetpoint));
    EXPECT_DOUBLE_EQ(firstSetpoint, 30.0);

    PublishBoolPoint(&state, connId, "ZZ_BLOCK_UP", false, DataCenterProto::QUALITY_BAD);
    const auto secondMemberWrites = state.GetPublishCount(connId, "INV2_P_SET");
    // 成员限增使实际分配止于 130 kW，仍按已接受的 200 kW 与全组动态上限判断。
    const auto atLimit = ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 200);
    ASSERT_EQ(atLimit.status(), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_DOUBLE_EQ(atLimit.accepted_value(), 130.0);
    ExpectDirectionBlocksNow(state, connId, true, false);
    const auto response = ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 150);
    ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
    EXPECT_DOUBLE_EQ(response.accepted_value(), 130.0);
    ExpectDirectionBlocksNow(state, connId, false, false);
    ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 210).reject_code(),
              DataCenterProto::COMMAND_REJECT_OVER_UPPER_LIMIT);
    ASSERT_TRUE(state.WaitForPublishCount(connId, "INV2_P_SET", secondMemberWrites + 1, std::chrono::seconds(8)));
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 100));
    EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 30));
    EXPECT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC增闭锁", false, DataCenterProto::QUALITY_GOOD));

    const auto firstMemberWrites = state.GetPublishCount(connId, "INV1_P_SET");
    PublishBoolPoint(&state, connId, "ZZ_BLOCK_UP", false);
    ASSERT_TRUE(state.WaitForPublishCount(connId, "INV1_P_SET", firstMemberWrites + 1, std::chrono::seconds(8)));
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 75));
    EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 75));
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  }
}

// 验证：上位机增量必须匹配已选基准，成员禁止增出力时仍由其他有余量的成员承担增量。
TEST(AgcGroupManagerTest, UpperDeltaSetpointRespectsMemberIncreaseBlock) {
  constexpr auto kGroup = "g-upper-delta";
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto group = MakeGroupReq(kGroup);
  auto *config = group.mutable_config();
  config->mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
  config->mutable_p_cmd()->set_delta_base(AGCProto::DELTA_BASE_CURRENT_MEAS);
  config->mutable_members(0)->set_weight(1);
  config->mutable_members(1)->set_weight(1);
  config->mutable_members(0)->mutable_increase_block_input()->set_tag("BLOCK_UP");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(group, &info).ok());
  const auto id = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, id, 1));
  PublishBoolPoint(&state, id, "BLOCK_UP", true);
  PublishDoublePoint(&state, id, "INV1_P_MEAS", 20);
  PublishDoublePoint(&state, id, "INV2_P_MEAS", 20);
  ASSERT_TRUE(WaitForLatestDouble(state, id, "P_TOTAL", 40));

  auto request = MakeUpperSetpoint(DataCenterProto::AgvcSetpointSpec::ACTIVE_POWER, kGroup, id, "P_CMD", "kW", "10");
  auto *spec = request.mutable_agvc_setpoint_spec();
  spec->set_control_mode(info.config().control_mode());
  spec->set_delta(true);
  spec->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);
  DataCenterProto::ExecuteCommandResponse response;
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_REJECTED);
  spec->set_delta_base(AGCProto::DELTA_BASE_CURRENT_MEAS);
  ASSERT_TRUE(manager.ExecuteCommand(request, &response).ok());
  ASSERT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED) << response.reason();
  EXPECT_DOUBLE_EQ(response.requested_value(), 50.0);
  EXPECT_TRUE(WaitForLatestDouble(state, id, "INV1_P_SET", 20));
  EXPECT_TRUE(WaitForLatestDouble(state, id, "INV2_P_SET", 30));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, id, "AGC增闭锁", false, DataCenterProto::QUALITY_GOOD));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：数值 0 不是解除遥信，收到有效 BOOL 解除后增量总目标不会重复叠加。
TEST(AgcGroupManagerTest, ExternalDirectionBlockReleaseDoesNotApplyDeltaAgain) {
  constexpr auto kGroup = "g-external-direction-delta";
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq(kGroup);
  auto *config = request.mutable_config();
  config->mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
  config->mutable_p_cmd()->set_delta_base(AGCProto::DELTA_BASE_LAST_TARGET);
  config->mutable_members(0)->set_weight(1);
  config->mutable_members(1)->set_weight(1);
  config->mutable_members(0)->mutable_increase_block_input()->set_tag("BLOCK_UP");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1u));
  PublishBoolPoint(&state, connId, "BLOCK_UP", true);
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 20);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 20);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 40));
  PublishDoublePoint(&state, connId, "P_CMD", 10);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 20));
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 30));

  PublishDoublePoint(&state, connId, "BLOCK_UP", 0);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 21);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 41));
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 20));
  PublishBoolPoint(&state, connId, "BLOCK_UP", false);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 25));
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 25));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：通信异常不改变可控配置，剩余在线成员按原目标重分配，恢复无需新命令。
TEST(AgcGroupManagerTest, CommunicationChangesRedistributeAndRestoreWithoutNewCommand) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq("g-health-redistribute");
  for (int i = 0; i < 2; ++i) {
    auto *member = request.mutable_config()->mutable_members(i);
    member->set_capacity_kw(200);
    member->set_weight(1);
    member->mutable_communication_state()->set_tag(i == 0 ? "HEALTH1" : "HEALTH2");
  }
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(manager.StartGroup("g-health-redistribute").ok());
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 100);
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
  PublishCommunication(&state, info.conn_id(), "HEALTH2", 1);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 50));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 50));
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 2);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 100));
  const auto offlineCount = state.GetPublishCount(info.conn_id(), "INV1_P_SET");
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 40);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 40));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), offlineCount);
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 50));
  EXPECT_TRUE(state.WaitForPublishCount(info.conn_id(), "INV1_P_SET", offlineCount + 1, std::chrono::seconds(5)));
  ASSERT_TRUE(manager.StopGroup("g-health-redistribute").ok());
}

// 验证：两种模式下检修及固定出力变化自动重判增减闭锁，检修成员暂停下发，解除后按最新目标分配。
TEST(AgcGroupManagerTest, MaintenanceSuspendsWritesAndRestoresLatestTargetInBothModes) {
  for (const auto mode : {AGVC::kEventTriggered<AGCProto::ControlMode>, AGVC::kPeriodicAllocation<AGCProto::ControlMode>}) {
    SCOPED_TRACE(mode);
    constexpr auto kGroup = "g-maintenance-redistribute";
    constexpr auto kMaintenance = "INV1_MAINTENANCE";
    constexpr auto kPublishTimeout = std::chrono::seconds(8);
    FakeDataCenterState state;
    GroupManager manager("AGC");
    manager.setDataCenterStub(MakeStub(&state));
    auto request = MakeGroupReq(kGroup);
    auto *config = request.mutable_config();
    config->set_control_mode(mode);
    if (mode == AGVC::kPeriodicAllocation<AGCProto::ControlMode>) {
      config->set_calculation_execution_period_seconds(1);
      config->set_command_control_period_seconds(4);
    }
    for (auto &member : *config->mutable_members()) {
      member.set_capacity_kw(100);
      member.set_weight(1);
    }
    config->mutable_members(0)->mutable_maintenance_status()->set_tag(kMaintenance);
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    const auto connId = info.conn_id();
    PublishDoublePoint(&state, connId, "INV1_P_MEAS", 0);
    PublishDoublePoint(&state, connId, "INV2_P_MEAS", 0);
    PublishBoolPoint(&state, connId, kMaintenance, false);
    ASSERT_TRUE(manager.StartGroup(kGroup).ok());
    ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1u));
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 200));
    ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 100).status(),
              DataCenterProto::COMMAND_ACCEPTED);
    ExpectDirectionBlocksNow(state, connId, false, false);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 50));
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 50));

    const auto firstMemberWrites = state.GetPublishCount(connId, "INV1_P_SET");
    auto secondMemberWrites = state.GetPublishCount(connId, "INV2_P_SET");
    PublishBoolPoint(&state, connId, kMaintenance, true);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 100));
    EXPECT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC增闭锁", true, DataCenterProto::QUALITY_GOOD));
    ASSERT_TRUE(state.WaitForPublishCount(connId, "INV2_P_SET", secondMemberWrites + 1, kPublishTimeout));
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 100));
    EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), firstMemberWrites);

    for (const double target : {90.0, 60.0}) {
      SCOPED_TRACE(target);
      secondMemberWrites = state.GetPublishCount(connId, "INV2_P_SET");
      ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", target).status(),
                DataCenterProto::COMMAND_ACCEPTED);
      ExpectDirectionBlocksNow(state, connId, false, false);
      ASSERT_TRUE(state.WaitForPublishCount(connId, "INV2_P_SET", secondMemberWrites + 1, kPublishTimeout));
      ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", target));
      EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), firstMemberWrites);
    }

    // 保持总目标 60 kW，仅改变检修成员的固定出力，减闭锁应随下限双向变化。
    for (const double fixedKw : {60.0, 0.0}) {
      SCOPED_TRACE(fixedKw);
      PublishDoublePoint(&state, connId, "INV1_P_MEAS", fixedKw);
      ASSERT_TRUE(WaitForLatestDoubleWithQuality(state, connId, "当前可调有功下限", fixedKw, DataCenterProto::QUALITY_GOOD));
      EXPECT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC减闭锁", fixedKw == 60.0, DataCenterProto::QUALITY_GOOD));
      EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), firstMemberWrites);
    }
    PublishBoolPoint(&state, connId, kMaintenance, false);
    ASSERT_TRUE(state.WaitForPublishCount(connId, "INV1_P_SET", firstMemberWrites + 1, kPublishTimeout));
    EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 30));
    EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 30));
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
  }
}

// 验证：检修状态缺失、非 BOOL 或坏质量时暂停设点，成员有效量测仍计入总功率和固定出力。
TEST(AgcGroupManagerTest, InvalidMaintenanceInputWithholdsWritesButKeepsMeasuredPower) {
  constexpr auto kGroup = "g-maintenance-invalid";
  constexpr auto kMaintenance = "INV1_MAINTENANCE";
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq(kGroup);
  auto *config = request.mutable_config();
  for (auto &member : *config->mutable_members()) {
    member.set_capacity_kw(100);
    member.set_weight(1);
  }
  config->mutable_members(0)->mutable_maintenance_status()->set_tag(kMaintenance);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1u));
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 20);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 10);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 30));

  PublishDoublePoint(&state, connId, "P_CMD", 80);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 60));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 0u);

  PublishDoublePoint(&state, connId, kMaintenance, 0);
  PublishDoublePoint(&state, connId, "P_CMD", 90);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 70));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), 0u);

  PublishBoolPoint(&state, connId, kMaintenance, false);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 45));
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 45));
  const auto firstMemberWrites = state.GetPublishCount(connId, "INV1_P_SET");

  PublishBoolPoint(&state, connId, kMaintenance, false, DataCenterProto::QUALITY_BAD);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 70));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), firstMemberWrites);
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "P_TOTAL", 30));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：周期分配排除通信正常但量测过期的成员，同值新采样后沿用总目标恢复分配。
TEST(AgcGroupManagerTest, StaleMeasurementExcludesOnlineMemberAndFreshSampleRestoresAllocation) {
  constexpr auto kGroup = "g-measurement-expiry";
  constexpr uint32_t kValidityMs = 10000;
  constexpr auto kPublishTimeout = std::chrono::seconds(8);
  const auto nowMs = [] {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
  };
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq(kGroup);
  auto *config = request.mutable_config();
  config->set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  config->set_calculation_execution_period_seconds(1);
  config->set_command_control_period_seconds(4);
  for (int index = 0; index < config->members_size(); ++index) {
    auto *member = config->mutable_members(index);
    member->set_capacity_kw(100);
    member->set_weight(1);
    member->mutable_communication_state()->set_tag(index == 0 ? "HEALTH1" : "HEALTH2");
    member->set_communication_timeout_ms(60000);
    member->set_measurement_validity_ms(kValidityMs);
  }
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  const auto connId = info.conn_id();
  ASSERT_EQ(info.config().members(0).measurement_validity_ms(), kValidityMs);
  ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1u));
  PublishCommunication(&state, connId, "HEALTH1", 1);
  PublishCommunication(&state, connId, "HEALTH2", 1);
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 40, nowMs());

  // 用较早的有效源时间戳缩短等待，并验证有效期从采样时刻起算。
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 40, nowMs() - 6500);
  PublishDoublePoint(&state, connId, "P_CMD", 80);
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 40));
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 40));
  const auto firstMemberWrites = state.GetPublishCount(connId, "INV1_P_SET");

  ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 100));
  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 40, nowMs());
  const auto secondMemberWrites = state.GetPublishCount(connId, "INV2_P_SET");
  ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 100).status(),
            DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "INV2_P_SET", secondMemberWrites + 1, kPublishTimeout));
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 100));
  EXPECT_EQ(state.GetPublishCount(connId, "INV1_P_SET"), firstMemberWrites);

  PublishDoublePoint(&state, connId, "INV2_P_MEAS", 40, nowMs());
  PublishDoublePoint(&state, connId, "INV1_P_MEAS", 40, nowMs());
  ASSERT_TRUE(state.WaitForPublishCount(connId, "INV1_P_SET", firstMemberWrites + 1, kPublishTimeout));
  ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 50));
  EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 50));
  ASSERT_TRUE(manager.StopGroup(kGroup).ok());
}

// 验证：坏质量、未知、停止和过期快照都不能允许成员参与控制。
TEST(AgcGroupManagerTest, InvalidCommunicationInputsExcludeMember) {
  for (const auto &scenario : std::vector<std::pair<int, DataCenterProto::Quality>>{
      {0, DataCenterProto::QUALITY_GOOD}, {2, DataCenterProto::QUALITY_GOOD},
      {3, DataCenterProto::QUALITY_GOOD}, {1, DataCenterProto::QUALITY_BAD}}) {
    FakeDataCenterState state;
    GroupManager manager("AGC");
    manager.setDataCenterStub(MakeStub(&state));
    auto request = MakeGroupReq("g-health-invalid");
    request.mutable_config()->mutable_members(0)->mutable_communication_state()->set_tag("HEALTH1");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    ASSERT_TRUE(manager.StartGroup("g-health-invalid").ok());
    PublishCommunication(&state, info.conn_id(), "HEALTH1", scenario.first, scenario.second);
    PublishDoublePoint(&state, info.conn_id(), "P_CMD", 90);
    EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 90));
    EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), 0u);
    PublishCommunication(&state, info.conn_id(), "HEALTH1", 1, DataCenterProto::QUALITY_GOOD, 60000);
    PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 40);
    EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 40));
    EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), 0u);
    ASSERT_TRUE(manager.StopGroup("g-health-invalid").ok());
  }
}

// 验证：通信静默超时和恢复自动重判闭锁，事件模式重分配，周期模式不提前下发。
TEST(AgcGroupManagerTest, CommunicationTimeoutRefreshesDirectionBlocksWithoutNewCommand) {
  for (const auto mode : {AGVC::kEventTriggered<AGCProto::ControlMode>, AGVC::kPeriodicAllocation<AGCProto::ControlMode>}) {
    SCOPED_TRACE(mode);
    constexpr auto kGroup = "g-health-timeout";
    FakeDataCenterState state;
    GroupManager manager("AGC");
    manager.setDataCenterStub(MakeStub(&state));
    auto request = MakeGroupReq(kGroup);
    auto *config = request.mutable_config();
    config->set_control_mode(mode);
    if (mode == AGVC::kPeriodicAllocation<AGCProto::ControlMode>) {
      // 计算周期长于异步等待预算，以区分限值重判和下一次周期计算。
      config->set_calculation_execution_period_seconds(15);
      config->set_command_control_period_seconds(15);
    }
    config->mutable_members(0)->mutable_communication_state()->set_tag("HEALTH1");
    // 给首轮订阅和指令留出调度时间，超时仍早于 5 秒断言预算和 15 秒计算周期。
    config->mutable_members(0)->set_communication_timeout_ms(2000);
    config->mutable_members(1)->set_max_kw(90);
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    const auto connId = info.conn_id();
    ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1u));
    PublishCommunication(&state, connId, "HEALTH1", 1);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 140));
    ASSERT_EQ(ExecuteDoubleCommand(&manager, kGroup, connId, "P_CMD", 90).status(), DataCenterProto::COMMAND_ACCEPTED);
    ExpectDirectionBlocksNow(state, connId, false, false);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV1_P_SET", 30));
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 60));

    ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 90));
    ASSERT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC增闭锁", true, DataCenterProto::QUALITY_GOOD));
    if (mode == AGVC::kPeriodicAllocation<AGCProto::ControlMode>) {
      EXPECT_EQ(state.GetPublishCount(connId, "INV2_P_SET"), 1u);
    } else {
      EXPECT_TRUE(WaitForLatestDouble(state, connId, "INV2_P_SET", 90));
    }
    PublishCommunication(&state, connId, "HEALTH1", 1);
    ASSERT_TRUE(WaitForLatestDouble(state, connId, "当前可调有功上限", 140));
    EXPECT_TRUE(WaitForLatestBoolWithQuality(state, connId, "AGC增闭锁", false, DataCenterProto::QUALITY_GOOD));
    ASSERT_TRUE(manager.StopGroup(kGroup).ok());
    ExpectMemberEchoes(state, connId, "INV1_P_SET");
    ExpectMemberEchoes(state, connId, "INV2_P_SET");
  }
}

// 验证：通信恢复和量测更新只重分配已解析总目标，不重复叠加同一增量命令。
TEST(AgcGroupManagerTest, CommunicationRedistributionDoesNotRepeatDeltaCommand) {
  for (const auto base : {AGCProto::DELTA_BASE_LAST_TARGET, AGCProto::DELTA_BASE_CURRENT_MEAS}) {
    FakeDataCenterState state;
    GroupManager manager("AGC");
    manager.setDataCenterStub(MakeStub(&state));
    auto request = MakeGroupReq("g-health-delta");
    request.mutable_config()->mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
    request.mutable_config()->mutable_p_cmd()->set_delta_base(base);
    request.mutable_config()->mutable_members(0)->mutable_communication_state()->set_tag("HEALTH1");
    AGCProto::GroupInfo info;
    ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
    ASSERT_TRUE(manager.StartGroup("g-health-delta").ok());
    PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
    PublishDoublePoint(&state, info.conn_id(), "P_CMD", 90);
    ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 30));
    PublishCommunication(&state, info.conn_id(), "HEALTH1", 2);
    ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 90));
    PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 40);
    ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 40));
    EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 90));
    PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
    EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 30));
    EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 60));
    ASSERT_TRUE(manager.StopGroup("g-health-delta").ok());
  }
}

// 验证：源心跳虽写正常但有品质位时仍退出；全部退出后后续输入不继续发布设点。
TEST(AgcGroupManagerTest, CommunicationQualityFlagsAndAllOfflineSuppressSetpoints) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq("g-health-all-offline");
  request.mutable_config()->mutable_members(0)->mutable_communication_state()->set_tag("HEALTH1");
  request.mutable_config()->mutable_members(1)->mutable_communication_state()->set_tag("HEALTH2");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(manager.StartGroup("g-health-all-offline").ok());
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
  PublishCommunication(&state, info.conn_id(), "HEALTH2", 1);
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 90);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV1_P_SET", 30));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 60));
  DataCenterProto::PublishRequest invalid;
  invalid.set_conn_id(info.conn_id());
  invalid.set_tag("HEALTH1");
  invalid.mutable_value()->set_int_value(1);
  invalid.set_quality(DataCenterProto::QUALITY_GOOD);
  invalid.set_quality_flags(DataCenterProto::QUALITY_FLAG_NOT_TOPICAL);
  invalid.set_ts_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count());
  ASSERT_TRUE(state.Publish(invalid).ok());
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "INV2_P_SET", 90));
  PublishCommunication(&state, info.conn_id(), "HEALTH2", 3);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 40);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 0));
  const auto first = state.GetPublishCount(info.conn_id(), "INV1_P_SET");
  const auto second = state.GetPublishCount(info.conn_id(), "INV2_P_SET");
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 80);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV1_P_SET"), first);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "INV2_P_SET"), second);
  ASSERT_TRUE(manager.StopGroup("g-health-all-offline").ok());
  ExpectMemberEchoes(state, info.conn_id(), "INV1_P_SET");
  ExpectMemberEchoes(state, info.conn_id(), "INV2_P_SET");
}

// 验证：通信输入不得占用任意成员的量测/设点或组命令标签，有效期边界被校验。
TEST(AgcGroupManagerTest, CommunicationConfigurationRejectsConflictingTagsAndTimeouts) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  for (const auto *tag : {"P_CMD", "INV1_P_MEAS", "INV2_P_SET", "P_TOTAL", "AGC增闭锁"}) {
    auto request = MakeGroupReq("g-health-conflict");
    request.mutable_config()->mutable_members(0)->mutable_communication_state()->set_tag(tag);
    AGCProto::GroupInfo info;
    EXPECT_EQ(manager.UpsertGroup(request, &info).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }
  for (const auto timeout : {999u, 3600001u}) {
    auto request = MakeGroupReq("g-health-timeout-invalid");
    request.mutable_config()->mutable_members(0)->mutable_communication_state()->set_tag("HEALTH1");
    request.mutable_config()->mutable_members(0)->set_communication_timeout_ms(timeout);
    AGCProto::GroupInfo info;
    EXPECT_EQ(manager.UpsertGroup(request, &info).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  }
}

// 验证：自动调试拒绝未知通信成员，已在线成员掉线后任务失败且不能完成候选参数。
TEST(AgcGroupManagerTest, CommunicationInterlocksAutomaticTuning) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq("g-health-tuning");
  request.mutable_config()->mutable_members(0)->mutable_communication_state()->set_tag("HEALTH1");
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(manager.StopGroup("g-health-tuning").ok());
  AGCProto::StartTuningRequest tuning;
  tuning.set_group_name("g-health-tuning");
  auto *config = tuning.mutable_config();
  config->set_target_lower_kw(10);
  config->set_target_upper_kw(90);
  config->set_total_time_minutes(6);
  config->set_attempt_max_time_minutes(1);
  config->set_target_entry_time_seconds(1);
  config->set_stable_hold_time_seconds(1);
  config->set_min_up_tests(3);
  config->set_min_down_tests(3);
  config->set_total_tolerance_kw(0.1);
  AGCProto::TuningStatus status;
  EXPECT_EQ(manager.StartTuning(tuning, &status).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
  ASSERT_TRUE(manager.StartTuning(tuning, &status).ok());
  ASSERT_EQ(status.state(), AGCProto::TUNING_STATE_RUNNING);
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 2);
  for (int i = 0; i < kAsyncWaitIterations; ++i) {
    ASSERT_TRUE(manager.GetTuningStatus("g-health-tuning", &status).ok());
    if (status.state() == AGCProto::TUNING_STATE_FAILED) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_EQ(status.state(), AGCProto::TUNING_STATE_FAILED);
  EXPECT_THAT(status.last_error(), ::testing::HasSubstr("通信"));
  EXPECT_FALSE(status.has_candidate_profile());
  ASSERT_TRUE(manager.StopTuning("g-health-tuning", &status).ok());
}

// 验证：限幅策略仍拒绝增量上越限，周期模式反馈变化和通信重分配均按已解析总目标重判闭锁。
TEST(AgcGroupManagerTest, DirectSynchronousDeltaKeepsAcceptedTargetAcrossFeedbackChanges) {
  FakeDataCenterState state;
  GroupManager manager("AGC");
  manager.setDataCenterStub(MakeStub(&state));
  auto request = MakeGroupReq("g-health-direct-delta");
  auto *config = request.mutable_config();
  config->set_control_mode(AGVC::kPeriodicAllocation<AGCProto::ControlMode>);
  config->set_upper_limit_policy(AGCProto::UPPER_LIMIT_POLICY_CLAMP);
  config->set_calculation_execution_period_seconds(1);
  config->set_command_control_period_seconds(4);
  config->mutable_p_cmd()->set_mode(AGCProto::VALUE_MODE_DELTA);
  config->mutable_p_cmd()->set_delta_base(AGCProto::DELTA_BASE_CURRENT_MEAS);
  config->mutable_outputs()->mutable_p_total_target()->set_tag("TOTAL_TARGET");
  config->mutable_members(0)->mutable_communication_state()->set_tag("HEALTH1");
  config->mutable_members(1)->set_max_kw(90);
  AGCProto::GroupInfo info;
  ASSERT_TRUE(manager.UpsertGroup(request, &info).ok());
  ASSERT_TRUE(manager.StartGroup("g-health-direct-delta").ok());
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 10);
  PublishDoublePoint(&state, info.conn_id(), "P_CMD", 0);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 10));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "当前可调有功上限", 140));
  const auto result = ExecuteDoubleCommand(&manager, "g-health-direct-delta", info.conn_id(), "P_CMD", 80);
  ASSERT_EQ(result.status(), DataCenterProto::COMMAND_ACCEPTED);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, false);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "TOTAL_TARGET", 90));
  const auto rejected = ExecuteDoubleCommand(&manager, "g-health-direct-delta", info.conn_id(), "P_CMD", 200);
  EXPECT_EQ(rejected.status(), DataCenterProto::COMMAND_REJECTED);
  EXPECT_EQ(rejected.reject_code(), DataCenterProto::COMMAND_REJECT_OVER_UPPER_LIMIT);
  ExpectDirectionBlocksNow(state, info.conn_id(), false, false);
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "调节返回值", 80));
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 40);
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 2);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 40));
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "当前可调有功上限", 90));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC增闭锁", true, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "TOTAL_TARGET", 90));
  // 原目标为 10 + 80 = 90 kW。恢复上限后若重新叠加增量，70 + 80 会错误保持增闭锁。
  PublishDoublePoint(&state, info.conn_id(), "INV2_P_MEAS", 70);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "P_TOTAL", 70));
  PublishCommunication(&state, info.conn_id(), "HEALTH1", 1);
  ASSERT_TRUE(WaitForLatestDouble(state, info.conn_id(), "当前可调有功上限", 140));
  EXPECT_TRUE(WaitForLatestBoolWithQuality(state, info.conn_id(), "AGC增闭锁", false, DataCenterProto::QUALITY_GOOD));
  EXPECT_TRUE(WaitForLatestDouble(state, info.conn_id(), "TOTAL_TARGET", 90));
  ASSERT_TRUE(manager.StopGroup("g-health-direct-delta").ok());
}
