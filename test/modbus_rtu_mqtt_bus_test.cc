#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <string>
#include <vector>

#include "support/ModbusRtuMqttBus.hpp"
#include "support/ModbusRtuScheduledBusCases.hpp"

namespace {
using ModbusRTU::AgcReadStage;
using ModbusRTU::BusPriority;
using ModbusRTU::MqttBusTestAccess;
using ModbusRTU::test::ReleaseBeforeJoin;

// 验证：只有 AGC 写、重试及反馈读使用一秒上限，保留更短的现场设置和普通请求超时。
TEST(ModbusRtuBusTargetTest, CapsOnlyAgcResponseTimeout) {
  ModbusRTU::BusTarget target{1};
  EXPECT_EQ(target.responseTimeoutMs(0), 0u);
  EXPECT_EQ(target.responseTimeoutMs(3000), 3000u);
  const auto check = [&] {
    EXPECT_EQ(target.responseTimeoutMs(0), 1000u);
    EXPECT_EQ(target.responseTimeoutMs(500), 500u);
    EXPECT_EQ(target.responseTimeoutMs(1000), 1000u);
    EXPECT_EQ(target.responseTimeoutMs(3000), 1000u);
  };
  target.priority = BusPriority::AgcControl;
  for (bool retry : {false, true}) {
    target.retryWrite = retry;
    check();
  }
  target.retryWrite = false;
  target.priority = BusPriority::AgcFeedback;
  for (auto stage : {AgcReadStage::ConfirmedFirst, AgcReadStage::UnconfirmedFirst,
                     AgcReadStage::MissingRetry, AgcReadStage::FollowUp}) {
    target.readStage = stage;
    check();
  }
}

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
  ModbusRTU::test::ScheduledBusCases cases{bus, mqtt};
};

// 同口一笔读未应答时，撤销其他连接的线圈、保持寄存器和输入寄存器读，不改输出也不补发。
TEST_F(ModbusRtuMqttBusTest, StopsQueuedReadsWithoutWaitingForAnotherLink) {
  cases.StopsQueuedReadsWithoutWaitingForAnotherLink();
}

// 逐笔确认读写入队，撤销中段及队首读后，后来的读写不能越过原队列或使下一笔丢失唤醒。
TEST_F(ModbusRtuMqttBusTest, MixedQueuePreservesOrderAcrossMiddleAndHeadCancellation) {
  cases.MixedQueuePreservesOrderAcrossMiddleAndHeadCancellation();
}

// 读已提交时停止不能释放串口，三种写命令均须等到读应答后逐笔完成。
TEST_F(ModbusRtuMqttBusTest, InFlightReadAndAcceptedWritesRemainSerialized) {
  cases.InFlightReadAndAcceptedWritesRemainSerialized();
}

// 关闭等待在途写完成，再次打开后超时和成功响应均须释放总线。
TEST_F(ModbusRtuMqttBusTest, CloseWaitsForCurrentWriteAndTimeoutReleasesBus) {
  cases.CloseWaitsForCurrentWriteAndTimeoutReleasesBus();
}

// MQTT 串口排队的重试写先于首写，全部控制写均先于反馈，连续超过八笔不插入普通请求。
TEST_F(ModbusRtuMqttBusTest, RetriesAndWritesPrecedeAllReadsWithoutQuotas) {
  cases.RetriesAndWritesPrecedeAllReadsWithoutQuotas();
}

// MQTT 串口优先处理首读，补读仍优先于普通读写，已在途补读不被抢占。
TEST_F(ModbusRtuMqttBusTest, FirstFeedbackThenFollowUpsPrecedeNormalTraffic) {
  cases.FirstFeedbackThenFollowUpsPrecedeNormalTraffic();
}

// 验证 MQTT 串口从首读转入缺测重读时仍保持阶段优先级，未确认首读完成后才放行重读。
TEST_F(ModbusRtuMqttBusTest, FeedbackStagesReserveTurnsUntilTheNextRequestIsReady) {
  cases.FeedbackStagesReserveTurnsUntilTheNextRequestIsReady();
}

// MQTT 串口空闲、等待写重试及等待回读期间仍按任务阶段调度，最后一笔结束后恢复普通读写。
TEST_F(ModbusRtuMqttBusTest, AgcTasksHoldThePortAcrossRetryAndFeedbackGaps) {
  cases.AgcTasksHoldThePortAcrossRetryAndFeedbackGaps();
}

// MQTT 串口关闭等待未确认的写放弃和最后一个反馈任务释放，不能只看在途帧。
TEST_F(ModbusRtuMqttBusTest, CloseWaitsForAbandonedWriteAndFinalFeedback) {
  cases.CloseWaitsForAbandonedWriteAndFinalFeedback();
}

// 替换旧设点可撤销未提交的控制和反馈，不能中断已提交控制或普通写，控制超时后继续放行。
TEST_F(ModbusRtuMqttBusTest, OnlyPendingAgcTransactionsCanBeSuperseded) {
  cases.OnlyPendingAgcTransactionsCanBeSuperseded();
}

// 验证 MQTT 串口排队中的重试和补读到期撤销，在途事务与普通读写照常完成。
TEST_F(ModbusRtuMqttBusTest, AgcDeadlinesWithdrawQueuedRequestsOnly) {
  cases.AgcDeadlinesWithdrawQueuedRequestsOnly();
}

// 验证新写使旧回读和重试失效，重试提交后仅允许关联新写序号的回读。
TEST_F(ModbusRtuMqttBusTest, NewControlAndManualWriteInvalidateObsoleteFeedback) {
  cases.NewControlAndManualWriteInvalidateObsoleteFeedback();
}

// 验证：业务标记与读写方向不符时归入普通队列，不计入控制或回读统计。
TEST_F(ModbusRtuMqttBusTest, MismatchedPriorityStaysInNormalQueue) {
  cases.MismatchedPriorityStaysInNormalQueue();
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
        auto task = port->beginAgcWrite();
        auto status = port->WriteSingleRegister({id, "有功设点", {}, BusPriority::AgcControl}, 20, id);
        if (!status.ok()) return status;
        task->beginFeedback();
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
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  for (auto &worker : workers) {
    const auto status = worker.wait_until(deadline);
    if (status != std::future_status::ready) {
      for (auto &busPtr : buses) MqttBusTestAccess::WakeIdleBusAfterTimeout(*busPtr);
    }
    ASSERT_EQ(status, std::future_status::ready);
    ASSERT_TRUE(worker.get().ok());
  }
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

// 同一远端口的控制写、重试、反馈读均限制在一秒，更短的配置及后续普通读写沿用原值。
TEST_F(ModbusRtuMqttBusTest, AgcTaskAndRpcTimeoutsAreCappedPerRequest) {
  mqtt.ReleaseAll();
  for (const uint32_t configuredMs : {3000u, 500u}) {
    auto config = MakeConfig();
    config.set_request_timeout_ms(configuredMs);
    ModbusRTU::MqttBus port(config, &client);
    ASSERT_TRUE(port.Open().ok());

    mqtt.expectedTimeoutMs = configuredMs == 3000u ? 1000u : 500u;
    auto task = port.beginAgcWrite();
    ASSERT_NE(task, nullptr);
    ModbusRTU::BusTarget control{7, "有功设点", {}, BusPriority::AgcControl};
    uint64_t order = 0;
    control.transactionOrder = &order;
    mqtt.TimeoutNext();
    EXPECT_EQ(port.WriteSingleRegister(control, 20, 42).error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
    ASSERT_NE(order, 0u);
    control.expectedWriteOrder = order;
    control.retryWrite = true;
    ASSERT_TRUE(port.WriteSingleRegister(control, 20, 42).ok());
    task->beginFeedback();
    uint16_t value = 0;
    ASSERT_TRUE(port.ReadInputRegister({7, "反馈", {}, BusPriority::AgcFeedback}, 30, &value).ok());
    task.reset();

    mqtt.expectedTimeoutMs = configuredMs;
    EXPECT_TRUE(port.ReadHoldingRegister({7, "普通轮询"}, 31, &value).ok());
    EXPECT_TRUE(port.WriteSingleRegister({7, "手动写"}, 20, 13).ok());
  }
}
}  // 命名空间结束
