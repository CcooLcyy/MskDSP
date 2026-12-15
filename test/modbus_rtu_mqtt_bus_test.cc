#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <future>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

#include "support/ModbusRtuMqttBus.hpp"

namespace {
using namespace std::chrono_literals;
using ModbusRTU::BusPriority;
using ModbusRTU::BusTarget;
using ModbusRTU::MqttBusTestAccess;

// 断言提前返回时先放行应答，再析构持有排队任务的 future。
struct ReleaseBeforeJoin {
  ModbusRTU::BlockingMqtt &mqtt;
  ~ReleaseBeforeJoin() { mqtt.ReleaseAll(); }
};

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

  // 单口顺序测试用不同站号标记每笔请求，方便核对真实提交顺序。
  auto StartRequest(uint8_t id, bool write, BusPriority priority, std::stop_token stop = {}) {
    BusTarget target{id, "调度测试", stop, priority};
    target.transactionOrder = &orders[id];
    return std::async(std::launch::async, [this, target, write] {
      if (write) return bus.WriteSingleRegister(target, 10, 42);
      uint16_t value = 0;
      return bus.ReadInputRegister(target, 20, &value);
    });
  }

  void ExpectOrder(const std::vector<uint8_t> &expected) {
    const auto frames = mqtt.Frames();
    ASSERT_EQ(frames.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(frames[i][0], expected[i]);
      EXPECT_EQ(orders[expected[i]], i + 1);
    }
    EXPECT_EQ(mqtt.PeakInFlight(), 1u);
    EXPECT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 0));
  }

  std::array<uint64_t, 256> orders{};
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
  // 前两笔没有请求返回序号，仍须计入同口顺序，包括超时的一笔。
  BusTarget last{1};
  last.transactionOrder = &orders[1];
  EXPECT_TRUE(bus.ReadHoldingRegister(last, 0, &value).ok());
  EXPECT_EQ(orders[1], 3u);
  EXPECT_EQ(value, 1);
}

// 三类持续积压时按 8、4、2 调度，普通读写共享原顺序，空类不阻塞剩余事务。
TEST_F(ModbusRtuMqttBusTest, AgcBurstsReserveTurnsForFeedbackAndNormalTraffic) {
  std::vector<std::future<grpc::Status>> requests;
  ReleaseBeforeJoin cleanup{mqtt};
  requests.push_back(StartRequest(50, false, BusPriority::Normal));
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  for (uint8_t i = 1; i <= 3; ++i) {
    requests.push_back(StartRequest(40 + i, i == 2, BusPriority::Normal));
    ASSERT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, i));
  }
  for (uint8_t i = 1; i <= 5; ++i) {
    requests.push_back(StartRequest(20 + i, false, BusPriority::AgcFeedback));
    ASSERT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, 0, i, 3));
  }
  for (uint8_t i = 1; i <= 10; ++i) {
    requests.push_back(StartRequest(i, true, BusPriority::AgcControl));
    ASSERT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, i, 5, 3));
  }
  EXPECT_TRUE(MqttBusTestAccess::WaitForWaiters(bus, 7, 11));
  mqtt.ReleaseAll();
  for (auto &request : requests) ASSERT_TRUE(request.get().ok());
  ExpectOrder({50, 1, 2, 3, 4, 5, 6, 7, 8, 21, 22, 23, 24, 41, 42, 9, 10, 25, 43});
}

// 替换旧设点可撤销未提交的控制和反馈，不能中断已提交控制或普通写，控制超时后继续放行。
TEST_F(ModbusRtuMqttBusTest, OnlyPendingAgcTransactionsCanBeSuperseded) {
  std::stop_source superseded;
  const auto token = superseded.get_token();
  orders.fill(99);
  std::array<std::future<grpc::Status>, 8> calls;
  ReleaseBeforeJoin cleanup{mqtt};
  calls[1] = StartRequest(1, true, BusPriority::AgcControl, token);
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  calls[2] = StartRequest(2, true, BusPriority::Normal, token);
  ASSERT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 1));
  calls[3] = StartRequest(3, false, BusPriority::Normal);
  calls[4] = StartRequest(4, true, BusPriority::AgcControl, token);
  calls[6] = StartRequest(6, false, BusPriority::AgcFeedback, token);
  ASSERT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, 1, 1, 2));
  calls[5] = StartRequest(5, true, BusPriority::AgcControl);
  calls[7] = StartRequest(7, false, BusPriority::AgcFeedback);
  ASSERT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, 2, 2, 2));
  superseded.request_stop();
  for (auto id : {4, 6}) {
    ASSERT_EQ(calls[id].wait_for(2s), std::future_status::ready);
    EXPECT_EQ(calls[id].get().error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_EQ(orders[id], 0u);
  }
  EXPECT_EQ(calls[1].wait_for(0ms), std::future_status::timeout);
  EXPECT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(bus, 1, 1, 2));
  EXPECT_EQ(mqtt.Frames().size(), 1u);
  mqtt.TimeoutNext();
  mqtt.ReleaseAll();
  EXPECT_EQ(calls[5].get().error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  for (auto id : {1, 2, 3, 7}) EXPECT_TRUE(calls[id].get().ok());
  BusTarget old{8, "过期的多寄存器设点", token, BusPriority::AgcControl};
  old.transactionOrder = &orders[8];
  EXPECT_EQ(bus.WriteMultipleRegisters(old, 10, {1, 2}).error_code(), grpc::StatusCode::CANCELLED);
  EXPECT_EQ(orders[8], 0u);
  ExpectOrder({1, 5, 7, 2, 3});
  EXPECT_EQ(MqttBusTestAccess::Submitted(bus, BusPriority::AgcControl), 2u);
  EXPECT_EQ(MqttBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 1u);
  EXPECT_EQ(MqttBusTestAccess::Submitted(bus, BusPriority::Normal), 2u);
}

// 六口共用 MQTT 客户端，每口两条任务覆盖 25 台读写；暂不放行第六口时其余五口仍能各发一笔控制。
TEST_F(ModbusRtuMqttBusTest, SixPortsAdvanceIndependentlyWithTwentyFiveDevicesEach) {
  constexpr size_t ports = 6;
  constexpr uint8_t devices = 25;
  std::array<std::unique_ptr<ModbusRTU::MqttBus>, ports> buses;
  std::vector<std::future<grpc::Status>> workers;
  ReleaseBeforeJoin cleanup{mqtt};
  const auto portName = [](size_t i) { return "RS485-" + std::to_string(i + 1); };
  for (size_t i = 0; i < ports; ++i) {
    auto config = MakeConfig();
    config.set_serial_port(portName(i));
    buses[i] = std::make_unique<ModbusRTU::MqttBus>(config, &client);
    ASSERT_TRUE(buses[i]->Open().ok());
    workers.push_back(std::async(std::launch::async, [port = buses[i].get()] {
      for (uint8_t id = 1; id <= devices; ++id) {
        uint16_t sample = 0;
        auto status = port->ReadHoldingRegister(id, 10, &sample);
        if (!status.ok()) return status;
      }
      return grpc::Status::OK;
    }));
    ASSERT_TRUE(mqtt.WaitForCalls(i + 1));
  }
  for (auto &busPtr : buses) {
    workers.push_back(std::async(std::launch::async, [port = busPtr.get()] {
      for (uint8_t id = 1; id <= devices; ++id) {
        auto status = port->WriteSingleRegister({id, "有功设点", {}, BusPriority::AgcControl}, 20, id);
        if (!status.ok()) return status;
        uint16_t measured = 0;
        status = port->ReadInputRegister({id, "有功量测", {}, BusPriority::AgcFeedback}, 30, &measured);
        if (!status.ok()) return status;
      }
      return grpc::Status::OK;
    }));
    ASSERT_TRUE(MqttBusTestAccess::WaitForPriorityWaiters(*busPtr, 1, 0, 0));
  }
  mqtt.Release(ports - 1);
  ASSERT_TRUE(mqtt.WaitForCalls(2 * ports - 1));
  for (size_t i = 0; i < ports; ++i) {
    const auto frames = mqtt.Frames(portName(i));
    ASSERT_EQ(frames.size(), i == ports - 1 ? 1u : 2u);
    if (frames.size() == 2) EXPECT_EQ(frames[1][1], 0x06);
  }
  mqtt.ReleaseAll();
  for (auto &worker : workers) ASSERT_TRUE(worker.get().ok());
  EXPECT_EQ(mqtt.PeakInFlight(), ports);
  EXPECT_EQ(mqtt.PeakInFlightPerPort(), 1u);
  for (size_t i = 0; i < ports; ++i) {
    const auto frames = mqtt.Frames(portName(i));
    ASSERT_EQ(frames.size(), 3u * devices);
    size_t reads = 0, writes = 0, feedback = 0;
    for (const auto &frame : frames) {
      if (frame[1] == 0x03) {
        EXPECT_EQ(frame[0], ++reads);
      } else if (frame[1] == 0x06) {
        EXPECT_EQ(writes, feedback);
        EXPECT_EQ(frame[0], ++writes);
      } else {
        EXPECT_EQ(frame[1], 0x04);
        EXPECT_EQ(frame[0], ++feedback);
        EXPECT_EQ(feedback, writes);
      }
    }
    EXPECT_EQ(reads, devices);
    EXPECT_EQ(writes, devices);
    EXPECT_EQ(feedback, devices);
    EXPECT_EQ(MqttBusTestAccess::Submitted(*buses[i], BusPriority::AgcControl), writes);
    EXPECT_EQ(MqttBusTestAccess::Submitted(*buses[i], BusPriority::AgcFeedback), feedback);
    EXPECT_EQ(MqttBusTestAccess::Submitted(*buses[i], BusPriority::Normal), reads);
  }
}
}  // 命名空间结束
