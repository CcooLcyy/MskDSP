#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace ModbusRTU {

enum class SerialEvent { Opened, Tx, Rx, Closed };
using SerialActivity = std::function<void(SerialEvent)>;

// 低八位对应 P0，高八位对应 P1。每个方向只占一位。
struct PanelPort {
  uint16_t tx = 0;
  uint16_t rx = 0;
};

PanelPort FindPanelPort(std::string_view device);

struct PanelFrame {
  uint16_t controlled = 0;
  uint16_t lit = 0;
  bool run = false;
  std::chrono::steady_clock::time_point next = std::chrono::steady_clock::time_point::max();
};

class PanelState {
public:
  using Clock = std::chrono::steady_clock;
  void Notify(PanelPort port, SerialEvent event);
  PanelFrame Sample(Clock::time_point now);

private:
  uint16_t controlled_ = 0;
  uint16_t pending_ = 0;
  std::array<Clock::time_point, 16> expires_{};
  std::optional<Clock::time_point> runStart_;
};

class PanelRegisters {
public:
  virtual ~PanelRegisters() = default;
  bool Update(uint16_t mask, uint16_t lit, uint16_t initialize);

private:
  virtual bool Read(uint8_t reg, uint8_t &value) = 0;
  virtual bool Write(uint8_t reg, uint8_t value) = 0;
};

// 每个链路管理器仅为板载 485 创建一个共享的面板工作线程。
class PanelIndicators {
public:
  SerialActivity Observe(std::string_view device);

private:
  class Worker;
  std::shared_ptr<Worker> worker_;
};

}  // 命名空间 ModbusRTU
