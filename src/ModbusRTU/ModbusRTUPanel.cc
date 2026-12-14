#include "ModbusRTUPanel.h"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>

#include "Logger.h"
#include "ModbusRTULibInfo.h"
#include "ModbusRTUPanelHardware.h"
#include "ThreadUtil.hpp"

namespace ModbusRTU {
namespace {
constexpr auto kPulse = std::chrono::milliseconds(20);
constexpr auto kRunHalfPeriod = std::chrono::milliseconds(500);

bool HasSupportedPanel() {
  std::ifstream modelFile("/proc/device-tree/model");
  std::string model;
  return std::getline(modelFile, model, '\0') && model == "sun55iw6";
}
}  // 匿名命名空间

PanelPort FindPanelPort(std::string_view device) {
  // 按面板 485-1 至 485-6 排列，最后两路在 P0 上的收发方向与 P1 相反。
  static constexpr struct {
    std::string_view device;
    PanelPort port;
  } ports[] = {
      {"/dev/ttyAS6", {0x0200, 0x0100}}, {"/dev/ttyAS3", {0x0800, 0x0400}},
      {"/dev/ttyAS4", {0x2000, 0x1000}}, {"/dev/ttyAS7", {0x8000, 0x4000}},
      {"/dev/ttyAS14", {0x0040, 0x0080}}, {"/dev/ttyAS5", {0x0010, 0x0020}}};
  for (const auto &entry : ports) {
    if (device == entry.device) {
      return entry.port;
    }
  }
  return {};
}

void PanelState::Notify(PanelPort port, SerialEvent event) {
  const uint16_t mask = port.tx | port.rx;
  switch (event) {
    case SerialEvent::Opened:
      controlled_ |= mask;
      break;
    case SerialEvent::Tx:
      pending_ |= port.tx & controlled_;
      break;
    case SerialEvent::Rx:
      pending_ |= port.rx & controlled_;
      break;
    case SerialEvent::Closed:
      controlled_ &= ~mask;
      pending_ &= ~mask;
      for (size_t i = 0; i < expires_.size(); ++i) {
        if (mask & (1u << i)) {
          expires_[i] = {};
        }
      }
      if (!controlled_) {
        runStart_.reset();
      }
      break;
  }
}

PanelFrame PanelState::Sample(Clock::time_point now) {
  PanelFrame frame;
  if (!controlled_) {
    return frame;
  }
  frame.controlled = controlled_;
  if (!runStart_) {
    runStart_ = now;
  }
  const auto halfPeriods = (now - *runStart_) / kRunHalfPeriod;
  frame.run = halfPeriods % 2 == 0;
  frame.next = *runStart_ + (halfPeriods + 1) * kRunHalfPeriod;
  // 在工作线程取走事件时开始计时，避免设备访问延迟吞掉新的短脉冲。
  for (size_t i = 0; i < expires_.size(); ++i) {
    const auto bit = static_cast<uint16_t>(1u << i);
    if (pending_ & bit) {
      expires_[i] = now + kPulse;
    }
    if ((controlled_ & bit) && expires_[i] > now) {
      frame.lit |= bit;
      frame.next = std::min(frame.next, expires_[i]);
    }
  }
  pending_ = 0;
  return frame;
}

bool PanelRegisters::Update(uint16_t mask, uint16_t lit, uint16_t initialize) {
  auto updateBits = [this](uint8_t reg, uint8_t bits, uint8_t value) {
    if (!bits) {
      return true;
    }
    uint8_t current = 0;
    if (!Read(reg, current)) {
      return false;
    }
    const uint8_t next = (current & ~bits) | (value & bits);
    return current == next || Write(reg, next);
  };
  bool success = true;
  int error = 0;
  for (uint8_t bank = 0; bank < 2; ++bank) {
    const auto shift = bank * 8;
    // 灯为低电平有效。先写输出锁存器，再将对应引脚切换为输出，避免上电误闪。
    if (!updateBits(0x02 + bank, mask >> shift, ~(lit >> shift)) ||
        !updateBits(0x06 + bank, (initialize & mask) >> shift, 0)) {
      // 单组读写失败也要尝试另一组，特别是末路关闭时的最后一次清灯。
      success = false;
      error = errno;
    }
  }
  if (!success) {
    errno = error;
  }
  return success;
}

class PanelIndicators::Worker {
public:
  Worker() : thread_(ModuleManager::StartModuleThread(ModbusRTULibInfo.LIB_NAME, [this](std::stop_token stop) { Run(stop); })) {}

  void Notify(PanelPort port, SerialEvent event) {
    {
      std::lock_guard lock(mu_);
      state_.Notify(port, event);
      changed_ = true;
    }
    wake_.notify_one();
  }

private:
  void Run(std::stop_token stop) {
    if (!HasSupportedPanel()) {
      LOG_WARNING("ModbusRTU 未识别到适配的面板型号，跳过指示灯控制");
      return;
    }
    PanelHardware hardware;
    PanelFrame frame;
    std::unique_lock lock(mu_);
    while (!stop.stop_requested()) {
      if (frame.controlled) {
        wake_.wait_until(lock, stop, frame.next, [this] { return changed_; });
      } else {
        wake_.wait(lock, stop, [this] { return changed_; });
      }
      if (stop.stop_requested()) {
        break;
      }
      const auto previous = frame.controlled;
      frame = state_.Sample(PanelState::Clock::now());
      changed_ = false;
      lock.unlock();
      if (previous != frame.controlled) {
        LOG_INFO("ModbusRTU 面板受控灯位变化，原掩码={:#06x}，当前掩码={:#06x}", previous, frame.controlled);
      }
      hardware.Apply(frame);
      lock.lock();
    }
    lock.unlock();
    hardware.Apply({});
  }

  std::mutex mu_;
  std::condition_variable_any wake_;
  PanelState state_;
  bool changed_ = false;
  // 最后构造、最先停止，确保退出并清灯时互斥量和状态仍然有效。
  std::jthread thread_;
};

SerialActivity PanelIndicators::Observe(std::string_view device) {
  const auto port = FindPanelPort(device);
  if (!port.tx) {
    return {};
  }
  if (!worker_) {
    try {
      worker_ = std::make_shared<Worker>();
    } catch (const std::system_error &error) {
      LOG_WARNING("ModbusRTU 创建面板指示灯线程失败，串口继续工作，原因={}", error.what());
      return {};
    }
  }
  return [worker = worker_, port](SerialEvent event) { worker->Notify(port, event); };
}

}  // 命名空间 ModbusRTU
