#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <vector>

#include "ModbusRTUSerialBus.h"
#include "support/ModbusRtuBlockingPty.hpp"
#include "support/ModbusRtuScheduledBusCases.hpp"

namespace {
using namespace std::chrono_literals;
using ModbusRTU::SerialBus;

class ModbusRtuScheduledPtyTest : public ::testing::Test {
protected:
  void SetUp() override {
    ASSERT_TRUE(pty.ok()) << pty.error();
    ASSERT_TRUE(bus.Open().ok());
  }

  ModbusRTU::BlockingPty pty;
  // 普通事务的应答超时长于排队观测上限，有功事务另按单笔等待上限执行。
  SerialBus bus{pty.Config(2500)};
  ModbusRTU::test::ScheduledBusCases cases{bus, pty};
};

// 同口一笔读未应答时，撤销其他连接的线圈、保持寄存器和输入寄存器读，不改输出也不补发。
TEST_F(ModbusRtuScheduledPtyTest, StopsQueuedReadsWithoutWaitingForAnotherLink) {
  cases.StopsQueuedReadsWithoutWaitingForAnotherLink();
}

// 逐笔确认读写入队，撤销中段及队首读后，后来的读写不能越过原队列或使下一笔丢失唤醒。
TEST_F(ModbusRtuScheduledPtyTest, MixedQueuePreservesOrderAcrossMiddleAndHeadCancellation) {
  cases.MixedQueuePreservesOrderAcrossMiddleAndHeadCancellation();
}

// 读已提交时停止不能释放串口，三种写命令均须等到读应答后逐笔完成。
TEST_F(ModbusRtuScheduledPtyTest, InFlightReadAndAcceptedWritesRemainSerialized) {
  cases.InFlightReadAndAcceptedWritesRemainSerialized();
}

// 关闭等待在途写完成，再次打开后超时和成功响应均须释放总线。
TEST_F(ModbusRtuScheduledPtyTest, CloseWaitsForCurrentWriteAndTimeoutReleasesBus) {
  cases.CloseWaitsForCurrentWriteAndTimeoutReleasesBus();
}

// 直连串口排队的重试写先于首写，全部控制写均先于反馈，连续超过八笔不插入普通请求。
TEST_F(ModbusRtuScheduledPtyTest, RetriesAndWritesPrecedeAllReadsWithoutQuotas) {
  cases.RetriesAndWritesPrecedeAllReadsWithoutQuotas();
}

// 直连串口优先处理首读，补读仍优先于普通读写，已在途补读不被抢占。
TEST_F(ModbusRtuScheduledPtyTest, FirstFeedbackThenFollowUpsPrecedeNormalTraffic) {
  cases.FirstFeedbackThenFollowUpsPrecedeNormalTraffic();
}

// 验证直连串口等待未确认首读和缺测重读时，后续补读不能提前取得总线。
TEST_F(ModbusRtuScheduledPtyTest, FeedbackStagesReserveTurnsUntilTheNextRequestIsReady) {
  cases.FeedbackStagesReserveTurnsUntilTheNextRequestIsReady();
}

// 直连串口空闲、等待写重试及等待回读期间仍按任务阶段调度，最后一笔结束后恢复普通读写。
TEST_F(ModbusRtuScheduledPtyTest, AgcTasksHoldThePortAcrossRetryAndFeedbackGaps) {
  cases.AgcTasksHoldThePortAcrossRetryAndFeedbackGaps();
}

// 直连串口关闭等待未确认的写放弃和最后一个反馈任务释放，不能只看在途帧。
TEST_F(ModbusRtuScheduledPtyTest, CloseWaitsForAbandonedWriteAndFinalFeedback) {
  cases.CloseWaitsForAbandonedWriteAndFinalFeedback();
}

// 替换旧设点可撤销未提交的控制和反馈，不能中断已提交控制或普通写，控制超时后继续放行。
TEST_F(ModbusRtuScheduledPtyTest, OnlyPendingAgcTransactionsCanBeSuperseded) {
  cases.OnlyPendingAgcTransactionsCanBeSuperseded();
}

// 验证直连串口排队中的重试和补读到期撤销，在途事务与普通读写照常完成。
TEST_F(ModbusRtuScheduledPtyTest, AgcDeadlinesWithdrawQueuedRequestsOnly) {
  cases.AgcDeadlinesWithdrawQueuedRequestsOnly();
}

// 验证新写使旧回读和重试失效，重试提交后仅允许关联新写序号的回读。
TEST_F(ModbusRtuScheduledPtyTest, NewControlAndManualWriteInvalidateObsoleteFeedback) {
  cases.NewControlAndManualWriteInvalidateObsoleteFeedback();
}

// 验证：业务标记与读写方向不符时归入普通队列，不计入控制或回读统计。
TEST_F(ModbusRtuScheduledPtyTest, MismatchedPriorityStaysInNormalQueue) {
  cases.MismatchedPriorityStaysInNormalQueue();
}

// 验证：同口复用打开和另一口请求均无需等待首口在途读返回，两口序号独立。
TEST_F(ModbusRtuScheduledPtyTest, OtherPortAndSharedOpenDoNotWaitForInFlightResponse) {
  ModbusRTU::BlockingPty other;
  ASSERT_TRUE(other.ok()) << other.error();
  SerialBus second{other.Config()};
  ASSERT_TRUE(second.Open().ok());
  other.SetReadRegisters({321});
  other.ReleaseAll();
  std::array<uint64_t, 2> orders{};
  std::array<uint16_t, 2> values{};
  const auto read = [&](SerialBus &port, size_t index) {
    ModbusRTU::BusTarget target{1, "独立串口"};
    target.transactionOrder = &orders[index];
    return port.ReadHoldingRegister(target, 10, &values[index]);
  };
  std::array<std::future<grpc::Status>, 3> calls;
  ModbusRTU::test::ReleaseBeforeJoin cleanup{pty};
  calls[0] = std::async(std::launch::async, [&] { return read(bus, 0); });
  ASSERT_TRUE(pty.WaitForCalls(1));
  auto task = bus.beginAgcWrite();
  ASSERT_TRUE(task);
  calls[1] = std::async(std::launch::async, [&] { return bus.Open(); });
  calls[2] = std::async(std::launch::async, [&] { return read(second, 1); });
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  for (auto i : {1, 2}) {
    ASSERT_EQ(calls[i].wait_until(deadline), std::future_status::ready);
    ASSERT_TRUE(calls[i].get().ok());
  }
  EXPECT_EQ(calls[0].wait_for(0ms), std::future_status::timeout);
  EXPECT_EQ(other.Frames().size(), 1u);
  EXPECT_EQ(values[1], 321);
  pty.ReleaseAll();
  ASSERT_EQ(calls[0].wait_for(2s), std::future_status::ready);
  ASSERT_TRUE(calls[0].get().ok());
  EXPECT_EQ(pty.Frames().size(), 1u);
  EXPECT_EQ(values[0], 1);
  EXPECT_EQ(orders[0], 1u);
  EXPECT_EQ(orders[1], 1u);
}

}  // 命名空间结束

// 验证：CRC 计算结果与已知 Modbus 报文一致。
TEST(ModbusRtuSerialBusTest, ComputeCrcMatchesKnownFrame) {
  const uint8_t frame[] = {0x01, 0x03, 0x00, 0x00, 0x00, 0x0A};
  const uint16_t crc = SerialBus::computeCrc(frame, sizeof(frame));
  EXPECT_EQ(crc, 0xCDC5u);
}

// 验证：appendCrc 会按低字节在前的顺序追加 CRC。
TEST(ModbusRtuSerialBusTest, AppendCrcAppendsLowHighBytes) {
  std::vector<uint8_t> frame = {0x01, 0x03, 0x00, 0x00, 0x00, 0x0A};
  SerialBus::appendCrc(&frame);
  ASSERT_EQ(frame.size(), 8u);
  EXPECT_EQ(frame[6], 0xC5);
  EXPECT_EQ(frame[7], 0xCD);
}

// 验证：appendCrc 能容忍空指针输入。
TEST(ModbusRtuSerialBusTest, AppendCrcIgnoresNullPointer) {
  SerialBus::appendCrc(nullptr);
  SUCCEED();
}

// 有功反馈分段到达时，帧头不能为正文重新争取一秒；同口普通轮询仍可等待超过一秒。
TEST(ModbusRtuSerialBusTest, AgcFeedbackUsesOneDeadlineAcrossHeaderAndBody) {
  using namespace std::chrono_literals;
  ModbusRTU::ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();
  SerialBus bus(ModbusRTU::MakePtySerialConfig(pty));
  ASSERT_TRUE(bus.Open().ok());
  uint16_t value = 0;
  auto poll = std::async(std::launch::async, [&] { return bus.ReadInputRegister({7, "普通轮询"}, 30, &value); });
  std::vector<uint8_t> request;
  ASSERT_TRUE(pty.readExact(&request, 8, 1000));
  EXPECT_EQ(poll.wait_for(1150ms), std::future_status::timeout);
  ASSERT_TRUE(pty.writeAll(ModbusRTU::ScheduledBusTestAccess::RtuReply(request, {42})));
  ASSERT_TRUE(poll.get().ok());
  ASSERT_EQ(value, 42u);

  auto feedback = std::async(std::launch::async, [&] {
    return bus.ReadInputRegister({7, "有功反馈", {}, ModbusRTU::BusPriority::AgcFeedback}, 30, &value);
  });
  ASSERT_TRUE(pty.readExact(&request, 8, 1000));
  ASSERT_EQ(feedback.wait_for(650ms), std::future_status::timeout);
  ASSERT_TRUE(pty.writeAll({7, 4, 2}));
  EXPECT_EQ(feedback.wait_for(700ms), std::future_status::ready);
  EXPECT_EQ(feedback.get().error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  EXPECT_EQ(value, 42u);
  EXPECT_EQ(bus.config().read_timeout_ms(), 3000u);
}

// 有功写无应答时，长超时封顶一秒，较短的现场超时不延长。
TEST(ModbusRtuSerialBusTest, AgcWriteTimeoutPreservesShorterSetting) {
  using namespace std::chrono_literals;
  for (const uint32_t configuredMs : {3000u, 500u}) {
    ModbusRTU::ScopedPseudoTty pty;
    ASSERT_TRUE(pty.ok()) << pty.error();
    SerialBus bus(ModbusRTU::MakePtySerialConfig(pty, configuredMs));
    ASSERT_TRUE(bus.Open().ok());
    auto write = std::async(std::launch::async, [&] {
      return bus.WriteSingleRegister({7, "控制写", {}, ModbusRTU::BusPriority::AgcControl}, 20, 42);
    });
    std::vector<uint8_t> request;
    ASSERT_TRUE(pty.readExact(&request, 8, 1000));
    EXPECT_EQ(write.wait_for(configuredMs == 3000u ? 1500ms : 850ms), std::future_status::ready);
    EXPECT_EQ(write.get().error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
    EXPECT_EQ(bus.config().read_timeout_ms(), configuredMs);
  }
}
