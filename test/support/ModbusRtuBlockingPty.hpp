#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "ModbusRtuPseudoTty.hpp"
#include "ModbusRtuScheduledBus.hpp"

namespace ModbusRTU {

inline ModbusRTUProto::SerialConfig MakePtySerialConfig(const ScopedPseudoTty &pty, uint32_t timeoutMs = 3000,
                                                       uint32_t baudRate = 9600) {
  ModbusRTUProto::SerialConfig config;
  config.set_device(pty.slavePath());
  config.set_baud_rate(baudRate);
  config.set_data_bits(8);
  config.set_parity(ModbusRTUProto::PARITY_NONE);
  config.set_stop_bits(ModbusRTUProto::STOP_BITS_ONE);
  config.set_read_timeout_ms(timeoutMs);
  return config;
}

// 主端收帧与应答分开运行。即使上一帧应答被阻塞，也能捕获提前发送的下一帧。
class BlockingPty : public BlockingRtu {
public:
  BlockingPty() {
    if (!ok()) return;
    reader_ = std::jthread([this](std::stop_token stop) { ReadFrames(stop); });
    writer_ = std::jthread([this](std::stop_token stop) { SendReplies(stop); });
  }

  ~BlockingPty() {
    reader_.request_stop();
    writer_.request_stop();
    ReleaseAll();
  }

  bool ok() const { return pty_.ok(); }
  const std::string &error() const { return pty_.error(); }
  const std::string &slavePath() const { return pty_.slavePath(); }

  ModbusRTUProto::SerialConfig Config(uint32_t timeoutMs = 3000, uint32_t baudRate = 9600) const {
    return MakePtySerialConfig(pty_, timeoutMs, baudRate);
  }

private:
  void ReadFrames(std::stop_token stop) {
    while (!stop.stop_requested()) {
      // 空闲时短等首字节，避免退出阻塞。报文开始后给剩余部分单独的完整读取时间。
      std::vector<uint8_t> frame;
      if (!pty_.readExact(&frame, 1, 20)) continue;
      std::vector<uint8_t> rest;
      ASSERT_TRUE(pty_.readExact(&rest, 7, 1000)) << "PTY 读到不完整的 RTU 请求";
      frame.insert(frame.end(), rest.begin(), rest.end());
      if (frame[1] == 0x10) {
        // 前八字节已含首个数据字节，还需余下的数据及两字节 CRC。
        ASSERT_TRUE(pty_.readExact(&rest, static_cast<size_t>(frame[6]) + 1, 1000))
            << "PTY 读到不完整的写多寄存器请求";
        frame.insert(frame.end(), rest.begin(), rest.end());
      }
      const auto crcOffset = frame.size() - 2;
      ASSERT_EQ(SerialBus::computeCrc(frame.data(), crcOffset),
                static_cast<uint16_t>(frame[crcOffset] | (frame[crcOffset + 1] << 8)));
      Record(slavePath(), std::move(frame));
    }
  }

  void SendReplies(std::stop_token stop) {
    size_t index = 1;
    while (!stop.stop_requested()) {
      if (!WaitForCalls(index, std::chrono::milliseconds(20))) continue;
      auto reply = AwaitReply(index++);
      if (stop.stop_requested()) return;
      ASSERT_TRUE(reply.released) << "测试等待 PTY 应答放行超时";
      if (reply.timeout) continue;
      ASSERT_TRUE(pty_.writeAll(ScheduledBusTestAccess::RtuReply(std::move(reply.request), reply.registers)))
          << "PTY 写入 RTU 应答失败";
    }
  }

  ScopedPseudoTty pty_;
  std::jthread reader_;
  std::jthread writer_;
};

}  // ModbusRTU 命名空间结束
