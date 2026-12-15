#include <gtest/gtest.h>

#include <atomic>
#include <cstdint>
#include <future>
#include <stop_token>
#include <vector>

#include "ModbusRTUSerialBus.h"
#include "support/ModbusRtuBlockingPty.hpp"

namespace {

// 直连等待静默时旧设点被取代，不能发帧、消耗序号或覆盖上一笔已提交写的序号。
TEST(ModbusRtuScheduledBusTest, SupersededDuringRecoveryDoesNotCommitOrConsumeLateReply) {
  ModbusRTU::ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();
  std::stop_source superseded;
  unsigned sent = 0;
  ModbusRTU::SerialBus bus(ModbusRTU::MakePtySerialConfig(pty, 300), [&](ModbusRTU::SerialEvent event) {
    if (event == ModbusRTU::SerialEvent::Tx) ++sent;
    // 让旧应答触发撤销，精确落在取得总线后、向驱动提交新请求前。
    if (event == ModbusRTU::SerialEvent::Rx) superseded.request_stop();
  });
  ASSERT_TRUE(bus.Open().ok());
  std::atomic<uint64_t> lastWrite{0};
  ModbusRTU::BusTarget manual{1, "手动写"};
  manual.lastWriteOrder = &lastWrite;
  ASSERT_EQ(bus.WriteSingleRegister(manual, 10, 40).error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  ASSERT_EQ(lastWrite.load(), 1u);
  std::vector<uint8_t> late;
  ASSERT_TRUE(pty.readExact(&late, 8, 1000));
  ASSERT_TRUE(pty.writeAll(late));

  uint64_t order = 99;
  uint64_t preceding = 0;
  ModbusRTU::BusTarget control{1, "有功控制", superseded.get_token(), ModbusRTU::BusPriority::AgcControl};
  control.transactionOrder = &order;
  control.precedingOrder = &preceding;
  control.lastWriteOrder = &lastWrite;
  EXPECT_EQ(bus.WriteSingleRegister(control, 10, 50).error_code(), grpc::StatusCode::CANCELLED);
  EXPECT_TRUE(superseded.stop_requested());
  EXPECT_EQ(sent, 1u);
  EXPECT_EQ(order, 0u);
  EXPECT_EQ(preceding, 1u);
  EXPECT_EQ(lastWrite.load(), 1u);

  // 下一笔普通读应直接获得序号 2，且主端看不到已撤销的设点。
  uint16_t value = 0;
  ModbusRTU::BusTarget poll{2, "普通抄读"};
  poll.transactionOrder = &order;
  auto next = std::async(std::launch::async, [&] { return bus.ReadHoldingRegister(poll, 11, &value); });
  std::vector<uint8_t> frame;
  ASSERT_TRUE(pty.readExact(&frame, 8, 1000));
  std::vector<uint8_t> expected{2, 3, 0, 11, 0, 1};
  ModbusRTU::SerialBus::appendCrc(&expected);
  EXPECT_EQ(frame, expected);
  std::vector<uint8_t> reply{2, 3, 2, 0, 42};
  ModbusRTU::SerialBus::appendCrc(&reply);
  ASSERT_TRUE(pty.writeAll(reply));
  ASSERT_TRUE(next.get().ok());
  EXPECT_EQ(value, 42u);
  EXPECT_EQ(order, 2u);
  EXPECT_EQ(sent, 2u);
}

}  // 匿名命名空间结束
