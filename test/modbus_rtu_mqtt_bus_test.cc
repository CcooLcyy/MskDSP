#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <stop_token>

#include "support/ModbusRtuMqttBus.hpp"

namespace {
using namespace std::chrono_literals;
using ModbusRTU::BusTarget;
using ModbusRTU::MqttBusTestAccess;

ModbusRTUProto::LinkConfig MakeConfig() {
  ModbusRTUProto::LinkConfig config;
  config.set_conn_name("共享总线");
  config.set_transport_type(ModbusRTUProto::TRANSPORT_MQTT_UART);
  config.set_serial_port("RS485-1");
  config.mutable_serial()->set_baud_rate(9600);
  config.mutable_serial()->set_data_bits(8);
  config.set_request_timeout_ms(3000);
  return config;
}

class ModbusRtuMqttBusTest : public ::testing::Test {
protected:
  void SetUp() override {
    ModbusRTUProto::MqttConfig config;
    config.set_host("127.0.0.1");
    config.set_port(1883);
    config.set_client_id("modbus-rtu-test");
    client.setConfig(config);
    client.setStub(mqtt.stub);
    ASSERT_TRUE(bus.Open().ok());
  }

  ModbusRTU::BlockingMqtt mqtt;
  ModbusRTU::MqttClient client{"ModbusRTU"};
  ModbusRTU::MqttBus bus{MakeConfig(), &client};
};

// 同口一笔读未应答时，撤销其他连接的线圈、保持寄存器和输入寄存器读，不改输出也不补发。
TEST_F(ModbusRtuMqttBusTest, StopsQueuedReadsWithoutWaitingForAnotherLink) {
  uint16_t activeValue = 0;
  auto active = std::async(std::launch::async, [&] { return bus.ReadHoldingRegister(1, 0, &activeValue); });
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  std::stop_source stop;
  const BusTarget target{2, "待读", stop.get_token()};
  bool coil = false;
  uint16_t holding = 42;
  std::vector<uint16_t> inputs{42};
  auto a = std::async(std::launch::async, [&] { return bus.ReadCoil(target, 1, &coil); });
  auto b = std::async(std::launch::async, [&] { return bus.ReadHoldingRegister(target, 2, &holding); });
  auto c = std::async(std::launch::async, [&] { return bus.ReadInputRegisters(target, 3, 2, &inputs); });
  bool otherValue = false;
  auto other = std::async(std::launch::async, [&] { return bus.ReadCoil(3, 4, &otherValue); });
  EXPECT_TRUE(MqttBusTestAccess::WaitForWaiters(bus, 4, 0));
  stop.request_stop();
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  for (auto *read : {&a, &b, &c}) {
    EXPECT_EQ(read->wait_until(deadline), std::future_status::ready);
  }
  EXPECT_TRUE(MqttBusTestAccess::WaitForWaiters(bus, 1, 0));
  EXPECT_EQ(other.wait_for(0ms), std::future_status::timeout);
  EXPECT_EQ(active.wait_for(0ms), std::future_status::timeout);
  mqtt.ReleaseAll();
  for (auto *read : {&a, &b, &c}) {
    EXPECT_EQ(read->get().error_code(), grpc::StatusCode::CANCELLED);
  }
  EXPECT_TRUE(active.get().ok());
  EXPECT_EQ(activeValue, 1);
  EXPECT_TRUE(other.get().ok());
  EXPECT_TRUE(otherValue);
  EXPECT_FALSE(coil);
  EXPECT_EQ(holding, 42);
  EXPECT_EQ(inputs, std::vector<uint16_t>{42});
  EXPECT_EQ(bus.ReadCoil(target, 4, &coil).error_code(), grpc::StatusCode::CANCELLED);
  const auto frames = mqtt.Frames();
  ASSERT_EQ(frames.size(), 2u);
  EXPECT_EQ(frames[0][0], 1);
  EXPECT_EQ(frames[1][0], 3);
}

// 逐笔确认读写入队，撤销中段及队首读后，后来的读写不能越过原队列或使下一笔丢失唤醒。
TEST_F(ModbusRtuMqttBusTest, MixedQueuePreservesOrderAcrossMiddleAndHeadCancellation) {
  const auto read = [this](uint8_t id, std::stop_token token = {}) {
    return std::async(std::launch::async, [this, id, token] {
      uint16_t value = 0;
      return bus.ReadHoldingRegister(BusTarget{id, "排队读", token}, 0, &value);
    });
  };
  const auto write = [this](uint8_t id) {
    return std::async(std::launch::async, [this, id] { return bus.WriteSingleRegister(id, 0, 42); });
  };
  const auto reached = [this](bool ready) {
    if (!ready) {
      mqtt.ReleaseAll();
      MqttBusTestAccess::WakeIdleBusAfterTimeout(bus);
    }
    return ready;
  };
  const auto queued = [&](size_t reads, size_t writes) {
    return reached(MqttBusTestAccess::WaitForWaiters(bus, reads, writes));
  };

  std::stop_source headStop, middleStop;
  auto active = read(1);
  ASSERT_TRUE(reached(mqtt.WaitForCalls(1)));
  auto head = read(2, headStop.get_token());
  ASSERT_TRUE(queued(1, 0));
  auto firstWrite = write(3);
  ASSERT_TRUE(queued(1, 1));
  auto firstRead = read(4);
  ASSERT_TRUE(queued(2, 1));
  auto middle = read(5, middleStop.get_token());
  ASSERT_TRUE(queued(3, 1));
  auto secondWrite = write(6);
  ASSERT_TRUE(queued(3, 2));
  auto secondRead = read(7);
  ASSERT_TRUE(queued(4, 2));

  middleStop.request_stop();
  ASSERT_TRUE(reached(middle.wait_for(2s) == std::future_status::ready));
  EXPECT_EQ(middle.get().error_code(), grpc::StatusCode::CANCELLED);
  ASSERT_TRUE(queued(3, 2));
  headStop.request_stop();
  ASSERT_TRUE(reached(head.wait_for(2s) == std::future_status::ready));
  EXPECT_EQ(head.get().error_code(), grpc::StatusCode::CANCELLED);
  ASSERT_TRUE(queued(2, 2));
  EXPECT_EQ(mqtt.Frames().size(), 1u);

  mqtt.Release();
  ASSERT_TRUE(reached(mqtt.WaitForCalls(2)));
  ASSERT_TRUE(queued(2, 1));
  auto lateWrite = write(8);
  ASSERT_TRUE(queued(2, 2));
  auto lateRead = read(9);
  ASSERT_TRUE(queued(3, 2));
  mqtt.ReleaseAll();
  for (auto *request : {&active, &firstWrite, &firstRead, &secondWrite, &secondRead, &lateWrite, &lateRead}) {
    ASSERT_TRUE(reached(request->wait_for(2s) == std::future_status::ready));
    EXPECT_TRUE(request->get().ok());
  }
  std::vector<uint8_t> order;
  for (const auto &frame : mqtt.Frames()) order.push_back(frame.front());
  EXPECT_EQ(order, (std::vector<uint8_t>{1, 3, 4, 6, 7, 8, 9}));
  EXPECT_EQ(mqtt.PeakInFlight(), 1u);
  EXPECT_TRUE(queued(0, 0));
}

// 读已提交时停止不能释放串口，三种写命令均须等到读应答后逐笔完成。
TEST_F(ModbusRtuMqttBusTest, InFlightReadAndAcceptedWritesRemainSerialized) {
  std::stop_source stop;
  const BusTarget target{1, "在途", stop.get_token()};
  uint16_t value = 0;
  auto active = std::async(std::launch::async, [&] { return bus.ReadInputRegister(target, 0, &value); });
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  auto a = std::async(std::launch::async, [&] { return bus.WriteSingleCoil(target, 1, true); });
  auto b = std::async(std::launch::async, [&] { return bus.WriteSingleRegister(target, 2, 10); });
  auto c = std::async(std::launch::async, [&] { return bus.WriteMultipleRegisters(target, 3, {8, 9}); });
  EXPECT_TRUE(MqttBusTestAccess::WaitForWaiters(bus, 0, 3));
  stop.request_stop();
  EXPECT_EQ(active.wait_for(0ms), std::future_status::timeout);
  EXPECT_EQ(mqtt.Frames().size(), 1u);
  mqtt.Release();
  EXPECT_TRUE(mqtt.WaitForCalls(2));
  EXPECT_TRUE(MqttBusTestAccess::WaitForWaiters(bus, 0, 2));
  mqtt.ReleaseAll();
  EXPECT_TRUE(active.get().ok());
  EXPECT_EQ(value, 1);
  EXPECT_TRUE(a.get().ok());
  EXPECT_TRUE(b.get().ok());
  EXPECT_TRUE(c.get().ok());
  EXPECT_EQ(mqtt.Frames().size(), 4u);
  EXPECT_EQ(mqtt.PeakInFlight(), 1u);
}

// 关闭等待在途写完成，再次打开后超时和成功响应均须释放总线。
TEST_F(ModbusRtuMqttBusTest, CloseWaitsForCurrentWriteAndTimeoutReleasesBus) {
  auto write = std::async(std::launch::async, [&] { return bus.WriteSingleRegister(1, 0, 10); });
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  std::promise<void> started;
  auto close = std::async(std::launch::async, [&] {
    started.set_value();
    bus.Close();
  });
  started.get_future().wait();
  EXPECT_EQ(close.wait_for(50ms), std::future_status::timeout);
  mqtt.ReleaseAll();
  EXPECT_TRUE(write.get().ok());
  close.get();
  ASSERT_TRUE(bus.Open().ok());
  mqtt.TimeoutNext();
  uint16_t value = 0;
  EXPECT_EQ(bus.ReadHoldingRegister(1, 0, &value).error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  EXPECT_TRUE(bus.ReadHoldingRegister(1, 0, &value).ok());
  EXPECT_EQ(value, 1);
}
}  // 命名空间结束
