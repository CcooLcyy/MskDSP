#include <gtest/gtest.h>

#include <filesystem>

#include "AlarmStore.h"

namespace {
using mskdsp::alarm::AlarmStore;
using mskdsp::alarm::EndReason;
using mskdsp::alarm::Kind;

class AlarmStoreTest : public testing::Test {
protected:
  void SetUp() override { CleanDatabase(); }
  void TearDown() override { CleanDatabase(); }

  void CleanDatabase() {
    std::error_code error;
    std::filesystem::remove(path_, error);
    std::filesystem::remove(path_.string() + "-wal", error);
    std::filesystem::remove(path_.string() + "-shm", error);
  }

  const std::filesystem::path path_{"alarm-store-test.db"};
};

// 验证：双协议独立归并，退出后仍可确认、恢复与分页读取。
TEST_F(AlarmStoreTest, RetainsIndependentAlarmsAndFirstAcknowledgment) {
  {
    AlarmStore store(path_);
    ASSERT_TRUE(store.Raise("ModbusRTU", "一号链路", Kind::RtuAcquisition, "超时", 100, 3).ok());
    ASSERT_TRUE(store.Raise("IEC104", "一号链路", Kind::Iec104Interrupted, "断开", 101, 1).ok());
    ASSERT_TRUE(store.Raise("ModbusRTU", "一号链路", Kind::RtuAcquisition, "读取失败", 102, 1).ok());
  }
  AlarmStore store(path_);
  AlarmProto::ListAlarmsRequest request;
  request.set_active_only(true);
  request.set_limit(1);
  AlarmProto::ListAlarmsResponse page;
  ASSERT_TRUE(store.List(request, &page).ok());
  ASSERT_EQ(page.alarms_size(), 1);
  EXPECT_EQ(page.alarms(0).module(), "IEC104");
  ASSERT_GT(page.next_before_id(), 0u);
  request.set_before_id(page.next_before_id());
  ASSERT_TRUE(store.List(request, &page).ok());
  ASSERT_EQ(page.alarms_size(), 1);
  const auto id = page.alarms(0).id();
  EXPECT_EQ(page.alarms(0).opened_at_ms(), 100);
  EXPECT_EQ(page.alarms(0).last_at_ms(), 102);
  EXPECT_EQ(page.alarms(0).occurrences(), 4u);
  EXPECT_EQ(page.alarms(0).detail(), "读取失败");
  EXPECT_EQ(page.next_before_id(), 0u);

  AlarmProto::AlarmRecord alarm;
  ASSERT_TRUE(store.Acknowledge(id, "值班员甲", 103, &alarm).ok());
  ASSERT_TRUE(store.Acknowledge(id, "值班员乙", 104, &alarm).ok());
  EXPECT_EQ(alarm.acknowledged_by(), "值班员甲");
  EXPECT_EQ(alarm.acknowledged_at_ms(), 103);
  EXPECT_EQ(alarm.closed_at_ms(), 0);

  ASSERT_TRUE(store.Close("ModbusRTU", "一号链路", Kind::RtuAcquisition, EndReason::Recovered, 105).ok());
  request.set_before_id(0);
  ASSERT_TRUE(store.List(request, &page).ok());
  ASSERT_EQ(page.alarms_size(), 1);
  EXPECT_EQ(page.alarms(0).module(), "IEC104");
  request.set_active_only(false);
  request.set_module("ModbusRTU");
  request.set_from_ms(100);
  request.set_to_ms(101);
  ASSERT_TRUE(store.List(request, &page).ok());
  ASSERT_EQ(page.alarms_size(), 1);
  EXPECT_EQ(page.alarms(0).id(), id);
  EXPECT_EQ(page.alarms(0).closed_at_ms(), 105);
  EXPECT_EQ(page.alarms(0).end_reason(), AlarmProto::ALARM_END_REASON_RECOVERED);
}

// 验证：改名后继续更新原告警，删除后同名新链路获得独立记录。
TEST_F(AlarmStoreTest, KeepsAlarmIdentityAcrossRenameAndRecreation) {
  AlarmStore store(path_);
  ASSERT_TRUE(store.Raise("IEC104", "旧名称", Kind::Iec104ConnectTimeout, "超时", 100, 1).ok());
  ASSERT_TRUE(store.RenameSource("IEC104", "旧名称", "新名称").ok());
  ASSERT_TRUE(store.Raise("IEC104", "新名称", Kind::Iec104ConnectTimeout, "超时", 101, 1).ok());
  ASSERT_TRUE(store.DeleteSource("IEC104", "新名称", 102).ok());
  ASSERT_TRUE(store.Raise("IEC104", "新名称", Kind::Iec104ConnectTimeout, "再次超时", 103, 1).ok());

  AlarmProto::ListAlarmsRequest request;
  AlarmProto::ListAlarmsResponse page;
  ASSERT_TRUE(store.List(request, &page).ok());
  ASSERT_EQ(page.alarms_size(), 2);
  EXPECT_EQ(page.alarms(0).opened_at_ms(), 103);
  EXPECT_EQ(page.alarms(0).closed_at_ms(), 0);
  EXPECT_EQ(page.alarms(1).connection(), "新名称");
  EXPECT_EQ(page.alarms(1).occurrences(), 2u);
  EXPECT_EQ(page.alarms(1).closed_at_ms(), 102);
  EXPECT_EQ(page.alarms(1).end_reason(), AlarmProto::ALARM_END_REASON_STOPPED);
}

// 验证：下位机重启后仍未建链，已有的 IEC104 中断继续归并到同一次故障。
TEST_F(AlarmStoreTest, ReconcilesIec104OutageAcrossRestart) {
  {
    AlarmStore store(path_);
    ASSERT_TRUE(store.Raise("IEC104", "一号链路", Kind::Iec104Interrupted, "链路中断", 100, 1).ok());
  }
  AlarmStore store(path_);
  ASSERT_TRUE(store.Raise("IEC104", "一号链路", Kind::Iec104ConnectTimeout, "建链超时", 200, 1).ok());
  AlarmProto::ListAlarmsRequest request;
  AlarmProto::ListAlarmsResponse page;
  request.set_active_only(true);
  ASSERT_TRUE(store.List(request, &page).ok());
  ASSERT_EQ(page.alarms_size(), 1);
  EXPECT_EQ(page.alarms(0).kind(), AlarmProto::ALARM_KIND_IEC104_INTERRUPTED);
  EXPECT_EQ(page.alarms(0).opened_at_ms(), 100);
  EXPECT_EQ(page.alarms(0).last_at_ms(), 200);
  EXPECT_EQ(page.alarms(0).detail(), "链路中断");
}
}  // namespace
