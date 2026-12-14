#pragma once

#include <chrono>
#include <cstdint>
#include <optional>

#include "ModbusRTUPanel.h"

namespace ModbusRTU {

// 仅由面板工作线程持有和调用。
class PanelHardware final : private PanelRegisters {
public:
  PanelHardware() = default;
  ~PanelHardware() override;
  PanelHardware(const PanelHardware &) = delete;
  PanelHardware &operator=(const PanelHardware &) = delete;

  void Apply(const PanelFrame &frame);

private:
  using Clock = std::chrono::steady_clock;
  bool UpdateSerial(const PanelFrame &frame);
  void CloseBus();
  bool Read(uint8_t reg, uint8_t &value) override;
  bool Write(uint8_t reg, uint8_t value) override;

  int bus_ = -1;
  uint16_t controlled_ = 0;
  uint16_t lit_ = 0;
  Clock::time_point serialRetry_{};
  std::optional<bool> run_;
  Clock::time_point runRetry_{};
};

}  // 命名空间 ModbusRTU
