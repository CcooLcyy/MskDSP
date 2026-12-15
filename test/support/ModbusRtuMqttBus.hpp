#pragma once

#include <boost/json.hpp>
#include <gmock/gmock.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "MQTTManager_mock.grpc.pb.h"
#include "ModbusRTUMqttBus.h"
#include "ModbusRTUSerialBus.h"

namespace ModbusRTU {

struct MqttBusTestAccess {
  // 统计只计入真正提交的事务，包含设备超时，不包含排队撤销。
  static uint64_t Submitted(MqttBus &bus, BusPriority priority) {
    std::lock_guard lock(bus.mu_);
    return bus.queueFor(priority).submitted;
  }

  // 只在测试等待超时后使用，避免丢失通知时异步任务在析构阶段继续阻塞。
  static void WakeIdleBusAfterTimeout(MqttBus &bus) {
    std::lock_guard lock(bus.mu_);
    if (!bus.inFlight_) bus.wakeNextLocked();
  }

  // 仅测试侧观察真实排队状态，生产线程不需要为观测额外唤醒。
  static bool WaitForQueue(MqttBus &bus, const auto &ready) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
      {
        std::lock_guard lock(bus.mu_);
        if (ready()) return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }

  static bool WaitForWaiters(MqttBus &bus, size_t reads, size_t writes) {
    return WaitForQueue(bus, [&] { return bus.waitingReads_ == reads && bus.waitingWrites_ == writes; });
  }

  static bool WaitForPriorityWaiters(MqttBus &bus, size_t controls, size_t feedback, size_t normal) {
    return WaitForQueue(bus, [&] {
      return bus.controlQueue_.waiters.size() == controls && bus.feedbackQueue_.waiters.size() == feedback &&
             bus.normalQueue_.waiters.size() == normal;
    });
  }

  static bool Decode(const boost::json::object &fields, std::vector<uint8_t> &frame) {
    return MqttBus::base64Decode(fields.at("data").as_string().c_str(), &frame);
  }

  static void Reply(const boost::json::object &fields, std::vector<uint8_t> frame,
                    MQTTManagerProto::RequestAndWaitResponse *response, const std::vector<uint16_t> &registers = {}) {
    // 单写回显；线圈及未指定的寄存器返回 1，写多个寄存器回显地址和数量。
    const auto function = frame[1];
    if (function == 1) {
      frame = {frame[0], function, 1, 1};
      SerialBus::appendCrc(&frame);
    } else if (function == 3 || function == 4) {
      const size_t quantity = (frame[4] << 8) | frame[5];
      frame = {frame[0], function, static_cast<uint8_t>(quantity * 2)};
      for (size_t i = 0; i < quantity; ++i) {
        const auto value = i < registers.size() ? registers[i] : 1u;
        frame.push_back(static_cast<uint8_t>(value >> 8));
        frame.push_back(static_cast<uint8_t>(value));
      }
      SerialBus::appendCrc(&frame);
    } else if (function == 0x10) {
      frame.resize(6);
      SerialBus::appendCrc(&frame);
    }
    response->set_ok(true);
    response->set_payload(boost::json::serialize(boost::json::object{
        {"token", fields.at("token")}, {"status", 0}, {"data", MqttBus::base64Encode(frame)}}));
  }
};

// 在请求真正提交给 MQTT 后阻塞。测试按需放行，兜底超时避免断言失败时卡住退出。
struct BlockingMqtt {
  std::shared_ptr<MQTTManagerProto::MockMQTTManagerServiceStub> stub =
      std::make_shared<MQTTManagerProto::MockMQTTManagerServiceStub>();

  BlockingMqtt() {
    using ::testing::_;
    EXPECT_CALL(*stub, RequestAndWait(_, _, _))
        .WillRepeatedly([this](grpc::ClientContext *, const MQTTManagerProto::RequestAndWaitRequest &request,
                               MQTTManagerProto::RequestAndWaitResponse *response) -> grpc::Status {
          const auto payload = boost::json::parse(request.payload());
          std::vector<uint8_t> frame;
          if (!MqttBusTestAccess::Decode(payload.as_object(), frame) || frame.size() < 8) {
            return {grpc::StatusCode::INVALID_ARGUMENT, "测试收到无效的 RTU 请求"};
          }
          const std::string port(payload.as_object().at("port").as_string().c_str());
          std::unique_lock lock(mu_);
          frames_.push_back({port, frame});
          const auto index = frames_.size();
          peak_ = std::max(peak_, ++active_);
          peakPerPort_ = std::max(peakPerPort_, ++activeByPort_[port]);
          cv_.notify_all();
          const bool ready = cv_.wait_for(lock, std::chrono::seconds(5), [&] {
            return releasedAll_ || index <= released_;
          });
          --active_;
          --activeByPort_[port];
          const bool timeout = index == timeoutIndex_;
          const auto registers = registers_;
          lock.unlock();
          if (!ready) return {grpc::StatusCode::DEADLINE_EXCEEDED, "测试等待 MQTT 应答放行超时"};
          if (timeout) return {grpc::StatusCode::DEADLINE_EXCEEDED, "等待响应超时"};
          MqttBusTestAccess::Reply(payload.as_object(), std::move(frame), response, registers);
          return grpc::Status::OK;
        });
  }

  bool WaitForCalls(size_t count) {
    std::unique_lock lock(mu_);
    return cv_.wait_for(lock, std::chrono::seconds(2), [&] { return frames_.size() >= count; });
  }

  void Release(size_t count = 1) {
    std::lock_guard lock(mu_);
    released_ += count;
    cv_.notify_all();
  }

  void ReleaseAll() {
    std::lock_guard lock(mu_);
    releasedAll_ = true;
    cv_.notify_all();
  }

  void TimeoutNext() {
    std::lock_guard lock(mu_);
    timeoutIndex_ = frames_.size() + 1;
  }

  // 在放行前设置读回值，后续应答沿用，直到下一次修改。
  void SetReadRegisters(std::vector<uint16_t> registers) {
    std::lock_guard lock(mu_);
    registers_ = std::move(registers);
  }

  std::vector<std::vector<uint8_t>> Frames(const std::string &port = {}) const {
    std::lock_guard lock(mu_);
    std::vector<std::vector<uint8_t>> frames;
    for (const auto &[source, frame] : frames_) {
      if (port.empty() || source == port) frames.push_back(frame);
    }
    return frames;
  }

  size_t PeakInFlight() const {
    std::lock_guard lock(mu_);
    return peak_;
  }

  size_t PeakInFlightPerPort() const {
    std::lock_guard lock(mu_);
    return peakPerPort_;
  }

private:
  mutable std::mutex mu_;
  std::condition_variable cv_;
  std::vector<std::pair<std::string, std::vector<uint8_t>>> frames_;
  std::vector<uint16_t> registers_;
  std::map<std::string, size_t> activeByPort_;
  size_t active_ = 0;
  size_t peak_ = 0;
  size_t peakPerPort_ = 0;
  size_t released_ = 0;
  size_t timeoutIndex_ = 0;
  bool releasedAll_ = false;
};

}  // ModbusRTU 命名空间结束
