#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

#include "ModbusRTUPanel.h"

namespace {
using namespace std::chrono_literals;
using ModbusRTU::FindPanelPort;
using ModbusRTU::PanelState;
using ModbusRTU::SerialEvent;

// 验证：按面板丝印匹配六路直连节点，两个端口组的收发位顺序不同。
TEST(ModbusRtuPanelTest, MatchesOnlyOnboard485Ports) {
  struct Mapping {
    std::string_view device;
    uint16_t tx;
    uint16_t rx;
  };
  const Mapping mappings[] = {
      {"/dev/ttyAS6", 0x0200, 0x0100}, {"/dev/ttyAS3", 0x0800, 0x0400},
      {"/dev/ttyAS4", 0x2000, 0x1000}, {"/dev/ttyAS7", 0x8000, 0x4000},
      {"/dev/ttyAS14", 0x0040, 0x0080}, {"/dev/ttyAS5", 0x0010, 0x0020}};
  for (const auto &[device, tx, rx] : mappings) {
    SCOPED_TRACE(device);
    const auto port = FindPanelPort(device);
    EXPECT_EQ(port.tx, tx);
    EXPECT_EQ(port.rx, rx);
  }
  for (const auto *device : {"/dev/ttyAS9", "/dev/ttyAS13", "/dev/ttyAS60", "/dev/pts/6", "/dev/ttyUSB0", "RS485-1"}) {
    const auto port = FindPanelPort(device);
    EXPECT_EQ(port.tx | port.rx, 0);
  }
}

// 验证：多路并发、同路收发和连续活动分别计时，延长一盏灯不会推迟其他灯熄灭。
TEST(ModbusRtuPanelTest, PulsesExpireIndependentlyAndRetrigger) {
  PanelState state;
  const auto first = FindPanelPort("/dev/ttyAS6");
  const auto fifth = FindPanelPort("/dev/ttyAS14");
  const PanelState::Clock::time_point start{};
  state.Notify(first, SerialEvent::Opened);
  state.Notify(fifth, SerialEvent::Opened);
  state.Notify(first, SerialEvent::Tx);
  state.Notify(fifth, SerialEvent::Rx);
  auto frame = state.Sample(start);
  EXPECT_EQ(frame.controlled, 0x03c0);
  EXPECT_EQ(frame.lit, 0x0280);
  EXPECT_EQ(frame.next, start + 20ms);

  state.Notify(first, SerialEvent::Rx);
  state.Notify(fifth, SerialEvent::Rx);
  frame = state.Sample(start + 12ms);
  EXPECT_EQ(frame.lit, 0x0380);
  EXPECT_EQ(frame.next, start + 20ms);
  frame = state.Sample(start + 20ms);
  EXPECT_EQ(frame.lit, 0x0180);
  EXPECT_EQ(frame.next, start + 32ms);
  EXPECT_EQ(state.Sample(start + 32ms).lit, 0);
}

// 验证：RUN 按首路打开的时刻闪烁，关掉一路只清理该路，末路关闭后停止计时。
TEST(ModbusRtuPanelTest, RunFollowsTheLifetimeOfDirectPorts) {
  PanelState state;
  const auto first = FindPanelPort("/dev/ttyAS6");
  const auto second = FindPanelPort("/dev/ttyAS3");
  const PanelState::Clock::time_point start{};
  EXPECT_FALSE(state.Sample(start).run);
  state.Notify(first, SerialEvent::Opened);
  EXPECT_TRUE(state.Sample(start).run);
  state.Notify(second, SerialEvent::Opened);
  EXPECT_EQ(state.Sample(start + 400ms).next, start + 500ms);
  EXPECT_FALSE(state.Sample(start + 500ms).run);
  state.Notify(first, SerialEvent::Tx);
  state.Notify(second, SerialEvent::Rx);
  state.Notify(first, SerialEvent::Closed);
  auto frame = state.Sample(start + 1s);
  EXPECT_TRUE(frame.run);
  EXPECT_EQ(frame.controlled, 0x0c00);
  EXPECT_EQ(frame.lit, second.rx);
  state.Notify(second, SerialEvent::Closed);
  frame = state.Sample(start + 1001ms);
  EXPECT_EQ(frame.controlled, 0);
  EXPECT_EQ(frame.lit, 0);
  EXPECT_FALSE(frame.run);
  EXPECT_EQ(frame.next, PanelState::Clock::time_point::max());
  state.Notify(second, SerialEvent::Opened);
  frame = state.Sample(start + 1500ms);
  EXPECT_TRUE(frame.run);
  EXPECT_EQ(frame.lit, 0);
  EXPECT_EQ(frame.next, start + 2s);
}

class FakeRegisters final : public ModbusRTU::PanelRegisters {
public:
  bool Read(uint8_t reg, uint8_t &value) override {
    if (failRead == reg) {
      return false;
    }
    value = bytes.at(reg);
    return true;
  }
  bool Write(uint8_t reg, uint8_t value) override {
    bytes.at(reg) = value;
    ++writes;
    return true;
  }
  std::array<uint8_t, 8> bytes{};
  std::optional<uint8_t> failRead;
  int writes = 0;
};

// 验证：方向位清零、低电平点亮，保留 232 和其他未接管端口的原值。
TEST(ModbusRtuPanelTest, UpdatesOnlyClaimedOutputAndDirectionBits) {
  FakeRegisters regs;
  regs.bytes[2] = 0x35;
  regs.bytes[3] = 0xa8;
  regs.bytes[6] = 0xfa;
  regs.bytes[7] = 0x5f;
  ASSERT_TRUE(regs.Update(0x03c0, 0x0280, 0x03c0));
  EXPECT_EQ(regs.bytes[2], 0x75);
  EXPECT_EQ(regs.bytes[3], 0xa9);
  EXPECT_EQ(regs.bytes[6], 0x3a);
  EXPECT_EQ(regs.bytes[7], 0x5c);
  ASSERT_TRUE(regs.Update(0x03c0, 0, 0));
  EXPECT_EQ(regs.bytes[2], 0xf5);
  EXPECT_EQ(regs.bytes[3], 0xab);
}

// 验证：读失败不使用假定的寄存器值覆盖其他位，恢复后可重新初始化。
TEST(ModbusRtuPanelTest, FailedReadDoesNotClobberOutputs) {
  FakeRegisters regs;
  regs.failRead = 0x02;
  EXPECT_FALSE(regs.Update(0x00c0, 0, 0x00c0));
  EXPECT_EQ(regs.writes, 0);
  regs.failRead.reset();
  EXPECT_TRUE(regs.Update(0x00c0, 0, 0x00c0));
  EXPECT_EQ(regs.bytes[2], 0xc0);
}

// 验证：末路关闭时 P0 读取失败仍尝试熄灭 P1，且整体报告失败以便调用方记录告警。
TEST(ModbusRtuPanelTest, AttemptsBothBanksOnFailure) {
  FakeRegisters regs;
  regs.failRead = 0x02;
  EXPECT_FALSE(regs.Update(0x03c0, 0, 0));
  EXPECT_EQ(regs.bytes[2], 0);
  EXPECT_EQ(regs.bytes[3], 0x03);
}
}  // 命名空间结束
