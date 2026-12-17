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
  // 在途阻塞的应答超时需长于排队状态等待上限，同时给真实超时和静默恢复用例留出时间。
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

// 三类持续积压时按 8、8、2 调度，普通读写共享原顺序，空类不阻塞剩余事务。
TEST_F(ModbusRtuScheduledPtyTest, AgcBurstsReserveTurnsForFeedbackAndNormalTraffic) {
  cases.AgcBurstsReserveTurnsForFeedbackAndNormalTraffic();
}

// 直连串口优先选择排队的首次回读，补读共用反馈额度，在途补读不被抢占。
TEST_F(ModbusRtuScheduledPtyTest, FirstFeedbackPrecedesQueuedFollowUpsWithinSharedQuota) {
  cases.FirstFeedbackPrecedesQueuedFollowUpsWithinSharedQuota();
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

// 验证：业务标记与读写方向不符时归入普通队列，不得占用控制或回读额度。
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
