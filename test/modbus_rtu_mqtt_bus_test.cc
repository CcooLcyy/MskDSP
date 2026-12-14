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
