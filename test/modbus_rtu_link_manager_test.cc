#include <boost/json.hpp>
#include <boost/log/core.hpp>
#include <boost/log/expressions.hpp>
#include <boost/log/utility/setup/console.hpp>
#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <sstream>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <unordered_set>
#include <vector>

#include "AgcWriteRegistry.h"
#include "Alarm.grpc.pb.h"
#include "AlarmService.h"
#include "DataCenter_mock.grpc.pb.h"
#include "MQTTManager_mock.grpc.pb.h"
#include "ModbusRTULinkManager.h"
#include "ModbusRTUSerialBus.h"
#include "support/FakeDataCenter.hpp"
#include "support/ModbusRtuBlockingPty.hpp"
#include "support/ModbusRtuMqttBus.hpp"
#include "support/ModbusRtuPseudoTty.hpp"
#include "support/ModbusRtuScheduledBus.hpp"

namespace ModbusRTU {
class ModbusRTULinkManagerTestPeer {
public:
  using LastErrorSource = LinkManager::LastErrorSource;

  static bool StopAfterDelta(const DataCenterProto::PointUpdate& absolute, const DataCenterProto::PointUpdate& delta) {
    LinkManager::LatestCommandQueue queue;
    LinkManager::PendingWriteCommand current;
    current.update = absolute;
    queue.Push(std::move(current));
    if (!queue.WaitPop({}, &current)) return false;
    LinkManager::PendingWriteCommand next;
    next.update = delta;
    queue.Push(std::move(next));
    if (current.superseded.stop_requested()) return false;
    queue.Close(true);
    return current.superseded.stop_requested();
  }

  static std::vector<double> QueuedSetpoints(const std::vector<DataCenterProto::PointUpdate>& updates) {
    LinkManager::LatestCommandQueue queue;
    for (const auto& update : updates) {
      LinkManager::PendingWriteCommand command;
      command.update = update;
      queue.Push(std::move(command));
    }
    queue.Close(false);
    LinkManager::PendingWriteCommand next;
    std::vector<double> result;
    while (queue.WaitPop({}, &next)) result.push_back(next.update.value().double_value());
    return result;
  }

  static bool ReplacedFailure(uint64_t submitted, uint64_t preceding, uint64_t sample) {
    return LinkManager::PollOrder{submitted, preceding}.supersededBy(sample);
  }

  // 上送通知可能先于撤销补读，取同一把采样锁后再检查本轮标记。
  static std::stop_token PowerFollowUps(const LinkManager& mgr) {
    std::shared_ptr<LinkManager::PollSamples> samples;
    {
      std::lock_guard lock(mgr.mu_);
      samples = mgr.linksByName_.at("A").pollSamples;
    }
    std::lock_guard lock(samples->mu);
    return samples->feedbackByTag.at("power").followUps.get_token();
  }

  enum class PowerWindowCase { Steady, Ramp, PollFirst, PollFirstWithoutFollowUps };

  static void FeedPowerWindow(LinkManager& mgr, uint32_t connId, PowerWindowCase scenario = PowerWindowCase::Steady) {
    using mskdsp::numeric::Decimal20;
    const bool ramp = scenario == PowerWindowCase::Ramp;
    LinkManager::PollSamples samples;
    auto& window = samples.feedbackByTag["power"];
    window.writeOrder = 10;
    window.writeTag = "setpoint";
    samples.writeOrders.try_emplace("setpoint", 10);
    window.feedback.set_token("latest");
    auto* grid = window.feedback.mutable_write_grid();
    grid->set_step_decimal("0.1");
    grid->set_setpoint_decimal("50");
    grid->set_increase_steps(65035);
    grid->set_decrease_steps(500);
    DataCenterProto::AgcPowerDispatch dispatch;
    dispatch.set_absolute(true);
    dispatch.mutable_read_target()->set_scale_decimal("1");
    dispatch.mutable_read_target()->set_offset_decimal(ramp ? "-10" : "0");
    window.readTarget = PowerReadTarget::Resolve(dispatch, window.feedback);
    window.firstRead = std::stop_source{};
    window.followUps = std::stop_source{};
    window.expires = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    const auto feed = [&](uint64_t order, int64_t raw, bool priority = false) {
      mgr.acceptSample("A", connId, samples, "power", Decimal20::FromInt64(raw).value(),
                       Decimal20::FromInt64(10).value(), 1000 + static_cast<int64_t>(order), order, {},
                       priority ? LinkManager::SampleOrigin::ConfirmedWrite : LinkManager::SampleOrigin::Poll);
    };
    feed(9, 50);        // 写前采集的样本可以正常上报，但不能计入本次反馈。
    EXPECT_FALSE(window.followUps.stop_requested());
    EXPECT_FALSE(window.firstRead.stop_requested());
    if (scenario == PowerWindowCase::PollFirst || scenario == PowerWindowCase::PollFirstWithoutFollowUps) {
      // 单独构造只剩首读可撤销的窗口，检查普通实测同样能撤销该首读。
      if (scenario == PowerWindowCase::PollFirstWithoutFollowUps) window.followUps.request_stop();
      feed(11, 50);
      EXPECT_TRUE(window.firstRead.stop_requested());
      EXPECT_TRUE(window.followUps.stop_requested());
      return;
    }
    feed(11, 50, true);
    EXPECT_EQ(window.followUps.stop_requested(), !ramp);
    feed(8, 5);         // 更老的样本即使超出死区，也不能覆盖写后实测。
    if (ramp) {
      feed(12, 60);     // 普通轮询先读到 50 kW，撤销补读但保留后续反馈。
      EXPECT_TRUE(window.followUps.stop_requested());
      feed(13, 70);
      feed(14, 80);
      feed(15, 90);
      feed(16, 90);     // 连续爬坡结束，仍能获得第二次稳定量测。
      return;
    }
    feed(12, 50);
    feed(13, 50);
    feed(14, 50);
    feed(15, 50);       // 已用完三个普通采样名额，恢复死区。
    window.remainingPolls = 3;
    window.expires = std::chrono::steady_clock::now();
    feed(16, 62);       // 过期后真正的功率变化仍可正常上报。
    feed(17, 62);       // 已过期的未用名额不能强制上报同值。
  }

  static uint64_t CommunicationGeneration(const LinkManager& mgr, const std::string& name) {
    std::lock_guard lock(mgr.mu_);
    return mgr.linksByName_.at(name).communicationGeneration;
  }

  static void PublishCommunication(LinkManager& mgr, const std::string& name, uint64_t generation,
                                   mskdsp::communication::State state) {
    mgr.setCommunicationState(name, generation, state);
  }

  static void SetError(LinkManager& mgr,
                       const std::string& connName,
                       const std::string& error,
                       LastErrorSource source) {
    mgr.updateLastError(connName, error, source);
  }

  static void ClearError(LinkManager& mgr,
                         const std::string& connName,
                         LastErrorSource source) {
    mgr.clearLastError(connName, source);
  }

  static bool SharesBus(const LinkManager& mgr, const std::string& first, const std::string& second) {
    std::lock_guard lock(mgr.mu_);
    const auto& bus = mgr.linksByName_.at(first).bus;
    return bus && bus == mgr.linksByName_.at(second).bus;
  }

  static std::shared_ptr<MqttBus> GetMqttBus(const LinkManager& mgr, const std::string& name) {
    std::lock_guard lock(mgr.mu_);
    return std::dynamic_pointer_cast<MqttBus>(mgr.linksByName_.at(name).bus);
  }

  static std::shared_ptr<ScheduledBus> GetScheduledBus(const LinkManager& mgr, const std::string& name) {
    std::lock_guard lock(mgr.mu_);
    return std::dynamic_pointer_cast<ScheduledBus>(mgr.linksByName_.at(name).bus);
  }

  static auto GetCommandGate(const LinkManager& mgr, const std::string& name) {
    std::lock_guard lock(mgr.mu_);
    return mgr.linksByName_.at(name).commandGate;
  }

  static std::stop_token CommandWriterToken(const LinkManager& mgr, const std::string& name) {
    std::lock_guard lock(mgr.mu_);
    return mgr.linksByName_.at(name).dcCommandWriteThread.get_stop_token();
  }

  static std::stop_token CurrentFollowUps(const LinkManager& mgr) {
    std::lock_guard lock(mgr.mu_);
    return mgr.linksByName_.at("A").dcCommandQueue->CurrentFollowUps().get_token();
  }

  // 平移单台命令接收时刻，使用真实写点和总线验证窗口边界，不实际等待一分钟。
  static grpc::Status WriteAfterQueueDelay(LinkManager& mgr, const DataCenterProto::PointUpdate& update,
                                           std::chrono::seconds delay) {
    LinkManager::PendingWriteCommand command;
    ModbusRTUProto::LinkConfig config;
    std::shared_ptr<LinkManager::PollSamples> samples;
    std::shared_ptr<Bus> bus;
    {
      std::lock_guard lock(mgr.mu_);
      const auto& link = mgr.linksByName_.at("A");
      config = link.config;
      samples = link.pollSamples;
      bus = link.bus;
      command.point = link.pointTable.FindByTag("setpoint").value();
      command.powerRead = PowerRead::Resolve(config, link.pointTable.FindByTag("power").value());
    }
    command.update = update;
    command.received -= delay;
    command.followUps = std::stop_source{};
    command.task = bus->beginAgcWrite();
    LinkManager::FeedbackWindow window;
    auto status = mgr.executeSubscribedWrite("A", config, command, bus, *samples, window);
    EXPECT_EQ(window.expires, command.received + std::chrono::seconds(60));
    return status;
  }

  static std::string FirstLinkName(const LinkManager& mgr) {
    std::lock_guard lock(mgr.mu_);
    return mgr.linksByName_.empty() ? std::string{} : mgr.linksByName_.begin()->first;
  }

  static bool WaitForCommandGateClosed(const std::shared_ptr<LinkManager::CommandGate>& gate) {
    std::unique_lock lock(gate->mu);
    return gate->cv.wait_for(lock, std::chrono::seconds(2), [&] { return !gate->accepting; });
  }

  static uint64_t ReplacedCommandCount(const LinkManager& mgr, const std::string& connName) {
    std::shared_ptr<LinkManager::LatestCommandQueue> queue;
    {
      std::lock_guard<std::mutex> lock(mgr.mu_);
      auto it = mgr.linksByName_.find(connName);
      if (it == mgr.linksByName_.end()) {
        return 0;
      }
      queue = it->second.dcCommandQueue;
    }
    return queue ? queue->replacedCount() : 0;
  }
};
}  // namespace ModbusRTU

namespace {
using ModbusRTU::LinkManager;
using ModbusRTU::ModbusRTULinkManagerTestPeer;
using ModbusRTU::ScopedPseudoTty;
using ModbusRTU::SerialEvent;

using ::testing::_;
using ::testing::HasSubstr;
using ::testing::Return;

ModbusRTUProto::UpsertLinkRequest MakeLinkReq(const char* connName, const char* device, uint32_t baud, uint32_t deviceId) {
  ModbusRTUProto::UpsertLinkRequest req;
  auto* cfg = req.mutable_config();
  cfg->set_conn_name(connName);
  auto* serial = cfg->mutable_serial();
  serial->set_device(device);
  serial->set_baud_rate(baud);
  serial->set_data_bits(8);
  serial->set_parity(ModbusRTUProto::PARITY_NONE);
  serial->set_stop_bits(ModbusRTUProto::STOP_BITS_ONE);
  serial->set_read_timeout_ms(1000);
  cfg->set_device_id(deviceId);
  req.set_create_only(true);
  return req;
}

ModbusRTUProto::UpsertLinkRequest MakeMinimalLinkReq(const char* connName, const char* device, uint32_t deviceId) {
  ModbusRTUProto::UpsertLinkRequest req;
  auto* cfg = req.mutable_config();
  cfg->set_conn_name(connName);
  auto* serial = cfg->mutable_serial();
  serial->set_device(device);
  cfg->set_device_id(deviceId);
  return req;
}

ModbusRTUProto::UpsertLinkRequest MakeMqttLinkReq(const char* connName, const char* serialPort, uint32_t deviceId) {
  ModbusRTUProto::UpsertLinkRequest req;
  auto* cfg = req.mutable_config();
  cfg->set_conn_name(connName);
  cfg->set_transport_type(ModbusRTUProto::TRANSPORT_MQTT_UART);
  cfg->set_serial_port(serialPort);
  auto* serial = cfg->mutable_serial();
  serial->set_baud_rate(9600);
  serial->set_data_bits(8);
  serial->set_parity(ModbusRTUProto::PARITY_NONE);
  serial->set_stop_bits(ModbusRTUProto::STOP_BITS_ONE);
  cfg->set_device_id(deviceId);
  return req;
}

ModbusRTUProto::UpdateConfigRequest MakeMqttUpdateRequest(const char* host, uint32_t port, const char* clientId) {
  ModbusRTUProto::UpdateConfigRequest req;
  auto* mqtt = req.mutable_mqtt();
  mqtt->set_host(host);
  mqtt->set_port(port);
  mqtt->set_client_id(clientId);
  mqtt->set_keepalive_sec(30);
  mqtt->set_clean_session(true);
  mqtt->set_connect_timeout_ms(3000);
  return req;
}

ModbusRTUProto::Point MakeCoilPoint(const char* tag, uint32_t address) {
  ModbusRTUProto::Point p;
  p.set_tag(tag);
  p.set_function(ModbusRTUProto::FUNCTION_READ_COILS);
  p.set_address(address);
  p.set_type(ModbusRTUProto::DATA_TYPE_BOOL);
  return p;
}

ModbusRTUProto::Point MakeHoldingRegisterPoint(const char* tag, uint32_t address) {
  ModbusRTUProto::Point p;
  p.set_tag(tag);
  p.set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  p.set_address(address);
  p.set_type(ModbusRTUProto::DATA_TYPE_UINT16);
  return p;
}

ModbusRTUProto::Point MakeWriteSingleRegisterPoint(const char* tag, uint32_t address) {
  ModbusRTUProto::Point p;
  p.set_tag(tag);
  p.set_function(ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER);
  p.set_address(address);
  p.set_type(ModbusRTUProto::DATA_TYPE_UINT16);
  return p;
}

ModbusRTUProto::Point MakeWriteSingleRegisterBoolPoint(const char* tag, uint32_t address) {
  ModbusRTUProto::Point p;
  p.set_tag(tag);
  p.set_function(ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER);
  p.set_address(address);
  p.set_type(ModbusRTUProto::DATA_TYPE_BOOL);
  return p;
}

ModbusRTUProto::Point MakeWriteSingleCoilPoint(const char* tag, uint32_t address) {
  ModbusRTUProto::Point p;
  p.set_tag(tag);
  p.set_function(ModbusRTUProto::FUNCTION_WRITE_SINGLE_COIL);
  p.set_address(address);
  p.set_type(ModbusRTUProto::DATA_TYPE_BOOL);
  return p;
}

ModbusRTUProto::Point MakeWriteMultipleRegistersPoint(const char* tag, uint32_t address) {
  ModbusRTUProto::Point p;
  p.set_tag(tag);
  p.set_function(ModbusRTUProto::FUNCTION_WRITE_MULTIPLE_REGISTERS);
  p.set_address(address);
  p.set_type(ModbusRTUProto::DATA_TYPE_UINT16);
  return p;
}

class ScopedTempDir {
public:
  ScopedTempDir() {
    auto base = std::filesystem::current_path();
    auto ts = std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::system_clock::now().time_since_epoch())
                  .count();
    path_ = base / ("modbus_rtu_link_manager_test_tmp_" + std::to_string(ts) + "_" + std::to_string(counter_++));
    std::filesystem::create_directories(path_);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path& path() const { return path_; }

private:
  inline static uint64_t counter_ = 0;
  std::filesystem::path path_;
};

class LinkManagerTestEnv {
public:
  LinkManagerTestEnv() :
    mgr("ModbusRTU", dir.path() / "config.db") {}

private:
  ScopedTempDir dir;

public:
  LinkManager mgr;
};

DataCenterProto::PointUpdate MakeDeliveredUpdate(uint32_t srcConnId,
                                                 uint32_t dstConnId,
                                                 const char* tag,
                                                 double value) {
  DataCenterProto::PointUpdate update;
  update.set_src_conn_id(srcConnId);
  update.set_src_tag("agc-setpoint");
  update.set_dst_conn_id(dstConnId);
  update.set_dst_tag(tag);
  update.mutable_value()->set_double_value(value);
  update.set_quality(DataCenterProto::QUALITY_GOOD);
  return update;
}

size_t DrainAndEchoWriteFrames(const ScopedPseudoTty& pty, size_t maxFrames, int timeoutMs) {
  size_t count = 0;
  for (; count < maxFrames; ++count) {
    std::vector<uint8_t> frame;
    if (!pty.readExact(&frame, 8, timeoutMs)) {
      break;
    }
    if (!pty.writeAll(frame)) {
      break;
    }
  }
  return count;
}

bool WaitForReplacedCommandCount(const LinkManager& mgr,
                                 const std::string& connName,
                                 uint64_t expected) {
  for (int i = 0; i < 100; ++i) {
    if (ModbusRTULinkManagerTestPeer::ReplacedCommandCount(mgr, connName) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

bool WaitForSubscriptionCount(const FakeDataCenterState& state,
                              uint32_t connId,
                              size_t expected) {
  for (int i = 0; i < 100; ++i) {
    if (state.GetSubscriptionCount(connId) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

bool WaitForSubscriptionCreateCount(const FakeDataCenterState& state,
                                    uint32_t connId,
                                    size_t expected) {
  for (int i = 0; i < 400; ++i) {
    if (state.GetSubscriptionCreateCount(connId) >= expected) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return false;
}

}  // 命名空间结束

class ModbusRtuSerialBusRecoveryPtyTest : public ::testing::TestWithParam<grpc::StatusCode> {};

// 验证：无回包不报接收，错站和迟到字节仍报接收，且不会混入下一笔读取。
TEST_P(ModbusRtuSerialBusRecoveryPtyTest, DiscardsLateBytesBeforeReadingDifferentAddress) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  auto serial = MakeLinkReq("late-response", pty.slavePath().c_str(), 9600, 1).config().serial();
  serial.set_read_timeout_ms(500);
  std::vector<SerialEvent> events;
  ModbusRTU::SerialBus bus(serial, [&](SerialEvent event) { events.push_back(event); });
  ASSERT_TRUE(bus.Open().ok());

  uint16_t firstValue = 0;
  auto firstRead = std::async(std::launch::async, [&] {
    return bus.ReadHoldingRegister({1, "late-response"}, 10, &firstValue);
  });
  std::vector<uint8_t> request;
  ASSERT_TRUE(pty.readExact(&request, 8, 1000));
  std::vector<uint8_t> expectedFirstRequest{1, 3, 0, 10, 0, 1};
  ModbusRTU::SerialBus::appendCrc(&expectedFirstRequest);
  EXPECT_EQ(request, expectedFirstRequest);

  std::vector<uint8_t> lateResponse{1, 3, 2, 0, 42};
  const bool wrongStation = GetParam() == grpc::StatusCode::UNAVAILABLE;
  if (wrongStation) {
    lateResponse.front() = 2;
  }
  ModbusRTU::SerialBus::appendCrc(&lateResponse);
  if (wrongStation) {
    const auto headerEnd = lateResponse.begin() + 3;
    ASSERT_TRUE(pty.writeAll(std::vector<uint8_t>(lateResponse.begin(), headerEnd)));
    lateResponse.erase(lateResponse.begin(), headerEnd);
  }
  ASSERT_EQ(firstRead.get().error_code(), GetParam());
  if (wrongStation) {
    EXPECT_THAT(events, ::testing::ElementsAre(SerialEvent::Opened, SerialEvent::Tx, SerialEvent::Rx));
  } else {
    EXPECT_THAT(events, ::testing::ElementsAre(SerialEvent::Opened, SerialEvent::Tx));
  }
  events.clear();

  uint16_t nextValue = 0;
  std::promise<void> nextReadStarted;
  auto nextReadReady = nextReadStarted.get_future();
  auto nextRead = std::async(std::launch::async, [&] {
    nextReadStarted.set_value();
    return bus.ReadHoldingRegister({1, "late-response"}, 11, &nextValue);
  });
  ASSERT_EQ(nextReadReady.wait_for(std::chrono::seconds(1)), std::future_status::ready);
  const bool sentDuringRecovery = pty.readExact(&request, 8, 60);
  EXPECT_FALSE(sentDuringRecovery);

  ASSERT_TRUE(pty.writeAll(lateResponse));
  if (!sentDuringRecovery) {
    ASSERT_TRUE(pty.readExact(&request, 8, 2000));
  }
  std::vector<uint8_t> expectedNextRequest{1, 3, 0, 11, 0, 1};
  ModbusRTU::SerialBus::appendCrc(&expectedNextRequest);
  EXPECT_EQ(request, expectedNextRequest);

  std::vector<uint8_t> freshResponse{1, 3, 2, 0, 99};
  ModbusRTU::SerialBus::appendCrc(&freshResponse);
  ASSERT_TRUE(pty.writeAll(freshResponse));
  const auto status = nextRead.get();
  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_EQ(nextValue, 99u);
  // 恢复期可能分多次读完迟到数据，随后才发送请求并分段读取响应头和正文。
  ASSERT_GE(events.size(), 4u);
  EXPECT_EQ(events.front(), SerialEvent::Rx);
  EXPECT_EQ(std::count(events.begin(), events.end(), SerialEvent::Tx), 1);
  EXPECT_EQ(events[events.size() - 2], SerialEvent::Rx);
  EXPECT_EQ(events.back(), SerialEvent::Rx);
}

INSTANTIATE_TEST_SUITE_P(TimeoutAndWrongStation, ModbusRtuSerialBusRecoveryPtyTest,
                         ::testing::Values(grpc::StatusCode::DEADLINE_EXCEEDED, grpc::StatusCode::UNAVAILABLE));

// 验证：重复打开、连续超时后的自动重开不重复通知，主动关闭和析构均只释放一次。
TEST(ModbusRtuSerialBusPtyTest, ReportsActivityOncePerBusLifetime) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();
  auto serial = MakeLinkReq("activity", pty.slavePath().c_str(), 9600, 1).config().serial();
  serial.set_read_timeout_ms(30);
  std::vector<SerialEvent> events;
  auto record = [&](SerialEvent event) { events.push_back(event); };
  {
    ModbusRTU::SerialBus bus(serial, record);
    ASSERT_TRUE(bus.Open().ok());
    ASSERT_TRUE(bus.Open().ok());
    EXPECT_THAT(events, ::testing::ElementsAre(SerialEvent::Opened));
    // 连续三次超时触发内部重置，第四笔事务自动重开串口。
    for (int i = 0; i < 4; ++i) {
      events.clear();
      uint16_t value = 0;
      ASSERT_EQ(bus.ReadHoldingRegister({1, "activity"}, 10, &value).error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
      EXPECT_THAT(events, ::testing::ElementsAre(SerialEvent::Tx));
    }
    events.clear();
    bus.Close();
    EXPECT_THAT(events, ::testing::ElementsAre(SerialEvent::Closed));
    bus.Close();
  }
  EXPECT_THAT(events, ::testing::ElementsAre(SerialEvent::Closed));
  events.clear();
  {
    ModbusRTU::SerialBus bus(serial, record);
    ASSERT_TRUE(bus.Open().ok());
  }
  EXPECT_THAT(events, ::testing::ElementsAre(SerialEvent::Opened, SerialEvent::Closed));
}

// 验证：同一串口的下一笔事务须在正常响应后的最小帧间静默时间结束后发送。
TEST(ModbusRtuSerialBusPtyTest, WaitsForInterFrameSilenceOnSharedBus) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  const auto serial = MakeLinkReq("frame-silence", pty.slavePath().c_str(), 300, 1).config().serial();
  ModbusRTU::SerialBus bus(serial);
  ASSERT_TRUE(bus.Open().ok());

  uint16_t firstValue = 0;
  auto firstRead = std::async(std::launch::async, [&] {
    return bus.ReadHoldingRegister({1, "first-station"}, 10, &firstValue);
  });
  std::vector<uint8_t> request;
  ASSERT_TRUE(pty.readExact(&request, 8, 1000));
  ASSERT_EQ(request.front(), 1);

  std::promise<void> writeStarted;
  auto writeReady = writeStarted.get_future();
  auto nextWrite = std::async(std::launch::async, [&] {
    writeStarted.set_value();
    return bus.WriteSingleRegister({2, "next-station"}, 10, 99);
  });
  ASSERT_EQ(writeReady.wait_for(std::chrono::seconds(1)), std::future_status::ready);

  std::vector<uint8_t> firstResponse{1, 3, 2, 0, 42};
  ModbusRTU::SerialBus::appendCrc(&firstResponse);
  const auto responseStarted = std::chrono::steady_clock::now();
  ASSERT_TRUE(pty.writeAll(firstResponse));
  ASSERT_TRUE(pty.readExact(&request, 1, 1000));
  const auto observedSilence = std::chrono::steady_clock::now() - responseStarted;
  // PTY 不按波特率发送，使用 300 baud 的 8N1 放大 3.5 字符对应的静默时间。
  constexpr auto minimumSilence = std::chrono::microseconds(116667);
  EXPECT_GE(observedSilence, minimumSilence);
  EXPECT_EQ(request.front(), 2);
  std::vector<uint8_t> writeTail;
  ASSERT_TRUE(pty.readExact(&writeTail, 7, 1000));
  request.insert(request.end(), writeTail.begin(), writeTail.end());
  std::vector<uint8_t> expectedWrite{2, 6, 0, 10, 0, 99};
  ModbusRTU::SerialBus::appendCrc(&expectedWrite);
  EXPECT_EQ(request, expectedWrite);
  ASSERT_TRUE(pty.writeAll(request));
  ASSERT_TRUE(firstRead.get().ok());
  ASSERT_TRUE(nextWrite.get().ok());
  EXPECT_EQ(firstValue, 42u);
}

// 验证：create_only UpsertLink 会向 DataCenter 取/建 conn_id，并回填到 LinkInfo。
TEST(ModbusRtuLinkManagerTest, UpsertLinkCreateOnlyReturnsConnId) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);
  auto req = MakeLinkReq("conn-1", "/dev/ttyUSB0", 9600, 1);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  EXPECT_NE(info.conn_id(), 0u);
  EXPECT_EQ(info.state(), ModbusRTUProto::LINK_STATE_STOPPED);
  EXPECT_EQ(info.config().conn_name(), "conn-1");
  EXPECT_TRUE(state.HasConnection("ModbusRTU", "conn-1"));
}

// 验证：轮询恢复只清除轮询错误，不会清除仍需关注的写命令错误。
TEST(ModbusRtuLinkManagerTest, PollingRecoveryKeepsCommandError) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-error-source", "/dev/ttyUSB0", 1), &info).ok());

  using Source = ModbusRTULinkManagerTestPeer::LastErrorSource;
  ModbusRTULinkManagerTestPeer::SetError(mgr, "conn-error-source", "等待响应超时", Source::kPolling);
  ModbusRTULinkManagerTestPeer::SetError(mgr, "conn-error-source", "写寄存器失败", Source::kCommand);
  ModbusRTULinkManagerTestPeer::ClearError(mgr, "conn-error-source", Source::kPolling);

  ModbusRTUProto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-error-source", &got).ok());
  EXPECT_EQ(got.last_error(), "写寄存器失败");

  ModbusRTULinkManagerTestPeer::ClearError(mgr, "conn-error-source", Source::kCommand);
  ASSERT_TRUE(mgr.GetLink("conn-error-source", &got).ok());
  EXPECT_TRUE(got.last_error().empty());
}

// 验证：一次轮询超时后，下一次完整读取并成功上报会立即清除轮询错误。
TEST(ModbusRtuLinkManagerTest, PollingRecoveryClearsErrorAfterNextSuccessfulCycle) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto request = MakeMinimalLinkReq("conn-poll-recovery", pty.slavePath().c_str(), 1);
  request.mutable_config()->set_poll_interval_ms(5);
  request.mutable_config()->mutable_serial()->set_read_timeout_ms(30);
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(request, &info).ok());

  ModbusRTUProto::UpsertPointTableRequest pointRequest;
  pointRequest.set_conn_name("conn-poll-recovery");
  *pointRequest.add_points() = MakeHoldingRegisterPoint("recovery-value", 10);
  pointRequest.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(pointRequest).ok());
  ASSERT_TRUE(mgr.StartLink("conn-poll-recovery").ok());

  std::jthread responder([&](std::stop_token stopToken) {
    std::vector<uint8_t> frame;
    if (!pty.readExact(&frame, 8, 1000)) {
      return;
    }
    while (!stopToken.stop_requested()) {
      // 首次请求故意不回复，制造一次轮询超时；后续请求持续回复，避免恢复后再次超时。
      frame.clear();
      if (!pty.readExact(&frame, 8, 100)) {
        return;
      }
      std::vector<uint8_t> response{1, 3, 2, 0, 42};
      ModbusRTU::SerialBus::appendCrc(&response);
      if (!pty.writeAll(response)) {
        return;
      }
    }
  });

  const auto errorDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  ModbusRTUProto::LinkInfo current;
  bool sawError = false;
  while (std::chrono::steady_clock::now() < errorDeadline) {
    ASSERT_TRUE(mgr.GetLink("conn-poll-recovery", &current).ok());
    if (!current.last_error().empty()) {
      sawError = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_TRUE(sawError);
  ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), "recovery-value", 1, std::chrono::seconds(2)));

  const auto recoveryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  bool cleared = false;
  while (std::chrono::steady_clock::now() < recoveryDeadline) {
    ASSERT_TRUE(mgr.GetLink("conn-poll-recovery", &current).ok());
    if (current.last_error().empty()) {
      cleared = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_TRUE(cleared);
  ASSERT_TRUE(mgr.StopLink("conn-poll-recovery").ok());
  responder.request_stop();
}

// 验证：当 DataCenter 已存在相同 (module_name, conn_name) 时，create_only UpsertLink 返回 ALREADY_EXISTS。
TEST(ModbusRtuLinkManagerTest, UpsertLinkCreateOnlyRejectsWhenDataCenterAlreadyHasKey) {
  FakeDataCenterState state;
  state.AddConnection(42, "ModbusRTU", "dup");
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);
  auto req = MakeLinkReq("dup", "/dev/ttyUSB0", 9600, 1);

  EXPECT_CALL(*stub, GetOrCreateConnection(_, _, _)).Times(0);

  ModbusRTUProto::LinkInfo info;
  auto st = mgr.UpsertLink(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：同一串口参数一致时允许多个链路配置。
TEST(ModbusRtuLinkManagerTest, UpsertLinkAllowsSharedSerialWithSameConfig) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req1 = MakeLinkReq("conn-1", "/dev/ttyUSB0", 9600, 1);
  ModbusRTUProto::LinkInfo info1;
  ASSERT_TRUE(mgr.UpsertLink(req1, &info1).ok());

  auto req2 = MakeLinkReq("conn-2", "/dev/ttyUSB0", 9600, 2);
  ModbusRTUProto::LinkInfo info2;
  ASSERT_TRUE(mgr.UpsertLink(req2, &info2).ok());
}

// 验证：同一串口但参数不一致时 UpsertLink 拒绝配置。
TEST(ModbusRtuLinkManagerTest, UpsertLinkRejectsSerialConflict) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req1 = MakeLinkReq("conn-1", "/dev/ttyUSB0", 9600, 1);
  ModbusRTUProto::LinkInfo info1;
  ASSERT_TRUE(mgr.UpsertLink(req1, &info1).ok());

  auto req2 = MakeLinkReq("conn-2", "/dev/ttyUSB0", 19200, 2);
  ModbusRTUProto::LinkInfo info2;
  auto st = mgr.UpsertLink(req2, &info2);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：DataCenter 删除失败后保留本地配置，重复停止也保留待删除状态。
TEST(ModbusRtuLinkManagerTest, DeleteLinkFailureMarksPendingDeleteAndKeepsLocal) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("conn-fail");
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);
  auto req = MakeLinkReq("conn-fail", "/dev/ttyUSB0", 9600, 1);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  auto st = mgr.DeleteLink("conn-fail");
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INTERNAL);

  ModbusRTUProto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-fail", &got).ok());
  ASSERT_EQ(got.state(), ModbusRTUProto::LINK_STATE_PENDING_DELETE);
  ASSERT_TRUE(mgr.StopLink("conn-fail").ok());
  ASSERT_TRUE(mgr.GetLink("conn-fail", &got).ok());
  EXPECT_EQ(got.state(), ModbusRTUProto::LINK_STATE_PENDING_DELETE);
}

// 验证：address_base=ONE 且点表包含 address=0 时，StartLink 返回 FAILED_PRECONDITION。
TEST(ModbusRtuLinkManagerTest, StartLinkRejectsZeroAddressWhenBaseOne) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req = MakeLinkReq("conn-addr", "/dev/ttyFAKE", 9600, 1);
  req.mutable_config()->set_address_base(ModbusRTUProto::ADDRESS_BASE_ONE);
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-addr");
  auto* point = ptReq.add_points();
  point->set_tag("coil-0");
  point->set_function(ModbusRTUProto::FUNCTION_READ_COILS);
  point->set_address(0);
  point->set_type(ModbusRTUProto::DATA_TYPE_BOOL);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  auto st = mgr.StartLink("conn-addr");
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  ModbusRTUProto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-addr", &got).ok());
  EXPECT_EQ(got.state(), ModbusRTUProto::LINK_STATE_STOPPED);
}

// 验证：UpsertLink 会补齐默认串口与轮询参数。
TEST(ModbusRtuLinkManagerTest, UpsertLinkNormalizesDefaults) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req = MakeMinimalLinkReq("conn-defaults", "/dev/ttyUSB0", 1);
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  const auto& cfg = info.config();
  const auto& serial = cfg.serial();
  EXPECT_EQ(serial.baud_rate(), 9600u);
  EXPECT_EQ(serial.data_bits(), 8u);
  EXPECT_EQ(serial.parity(), ModbusRTUProto::PARITY_NONE);
  EXPECT_EQ(serial.stop_bits(), ModbusRTUProto::STOP_BITS_ONE);
  EXPECT_EQ(serial.read_timeout_ms(), 1000u);
  EXPECT_EQ(cfg.poll_interval_ms(), 1000u);
  EXPECT_EQ(cfg.address_base(), ModbusRTUProto::ADDRESS_BASE_ZERO);
}

// 验证：逐点抄读模式可以保留合法显式区间配置，切换到区间模式时仍可复用。
TEST(ModbusRtuLinkManagerTest, UpsertLinkPointModePreservesReadBlocks) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req = MakeMinimalLinkReq("conn-point-with-blocks", "/dev/ttyUSB0", 1);
  auto* plan = req.mutable_config()->mutable_read_plan();
  plan->set_mode(ModbusRTUProto::READ_PLAN_MODE_POINT);
  auto* block = plan->add_blocks();
  block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  block->set_start(100);
  block->set_quantity(10);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  ASSERT_TRUE(info.config().has_read_plan());
  EXPECT_EQ(info.config().read_plan().mode(), ModbusRTUProto::READ_PLAN_MODE_POINT);
  ASSERT_EQ(info.config().read_plan().blocks_size(), 1);
  EXPECT_EQ(info.config().read_plan().blocks(0).function(), ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  EXPECT_EQ(info.config().read_plan().blocks(0).start(), 100u);
  EXPECT_EQ(info.config().read_plan().blocks(0).quantity(), 10u);

  ModbusRTUProto::LinkInfo saved;
  ASSERT_TRUE(mgr.GetLink("conn-point-with-blocks", &saved).ok());
  EXPECT_EQ(saved.config().read_plan().mode(), ModbusRTUProto::READ_PLAN_MODE_POINT);
  ASSERT_EQ(saved.config().read_plan().blocks_size(), 1);
  EXPECT_EQ(saved.config().read_plan().blocks(0).start(), 100u);
  EXPECT_EQ(saved.config().read_plan().blocks(0).quantity(), 10u);

  req.mutable_config()->mutable_read_plan()->set_mode(ModbusRTUProto::READ_PLAN_MODE_EXPLICIT);
  ModbusRTUProto::LinkInfo updated;
  ASSERT_TRUE(mgr.UpsertLink(req, &updated).ok());
  EXPECT_EQ(updated.config().read_plan().mode(), ModbusRTUProto::READ_PLAN_MODE_EXPLICIT);
  ASSERT_EQ(updated.config().read_plan().blocks_size(), 1);
  EXPECT_EQ(updated.config().read_plan().blocks(0).start(), 100u);
  EXPECT_EQ(updated.config().read_plan().blocks(0).quantity(), 10u);
}

// 验证：逐点抄读模式仅保留合法区间，quantity=0 的无效区间仍会被拒绝。
TEST(ModbusRtuLinkManagerTest, UpsertLinkPointModeRejectsInvalidReadBlock) {
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;

  auto req = MakeMinimalLinkReq("conn-point-with-invalid-block", "/dev/ttyUSB0", 1);
  auto* plan = req.mutable_config()->mutable_read_plan();
  plan->set_mode(ModbusRTUProto::READ_PLAN_MODE_POINT);
  auto* block = plan->add_blocks();
  block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  block->set_start(100);

  ModbusRTUProto::LinkInfo info;
  const auto status = mgr.UpsertLink(req, &info);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_THAT(status.error_message(), HasSubstr("read_plan.blocks.quantity"));
}

// 验证：UpdateConfig 缺少 MQTT 配置时返回参数错误。
TEST(ModbusRtuLinkManagerTest, UpdateConfigRejectsMissingMqtt) {
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;

  ModbusRTUProto::UpdateConfigRequest req;
  ModbusRTUProto::UpdateConfigResponse resp;
  auto st = mgr.UpdateConfig(req, &resp);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  EXPECT_FALSE(resp.ok());
}

// 验证：UpdateConfig 参数完整时返回成功。
TEST(ModbusRtuLinkManagerTest, UpdateConfigAcceptsValidMqtt) {
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;

  auto req = MakeMqttUpdateRequest("127.0.0.1", 1883, "modbus-rtu-test");
  ModbusRTUProto::UpdateConfigResponse resp;
  auto st = mgr.UpdateConfig(req, &resp);
  EXPECT_TRUE(st.ok());
  EXPECT_TRUE(resp.ok());
}

// 验证：未配置 MQTT 时查询返回 configured=false，且不会把空配置当作有效配置。
TEST(ModbusRtuLinkManagerTest, GetConfigReportsMissingMqtt) {
  LinkManagerTestEnv env;
  ModbusRTUProto::GetConfigResponse resp;

  const auto status = env.mgr.GetConfig(&resp);
  EXPECT_TRUE(status.ok());
  EXPECT_FALSE(resp.configured());
  EXPECT_THAT(resp.message(), HasSubstr("MQTT 配置未配置"));
  EXPECT_FALSE(resp.has_mqtt());
}

// 验证：UpdateConfig 成功后 GetConfig 能回读当前 MQTT 配置的全部字段。
TEST(ModbusRtuLinkManagerTest, GetConfigReturnsCurrentMqtt) {
  LinkManagerTestEnv env;
  auto update = MakeMqttUpdateRequest("mqtt.example", 1884, "modbus-get-config");
  update.mutable_mqtt()->set_username("user");
  update.mutable_mqtt()->set_password("secret");

  ModbusRTUProto::UpdateConfigResponse updateResp;
  ASSERT_TRUE(env.mgr.UpdateConfig(update, &updateResp).ok());

  ModbusRTUProto::GetConfigResponse resp;
  const auto status = env.mgr.GetConfig(&resp);
  ASSERT_TRUE(status.ok());
  ASSERT_TRUE(resp.configured());
  ASSERT_TRUE(resp.has_mqtt());
  EXPECT_EQ(resp.mqtt().host(), "mqtt.example");
  EXPECT_EQ(resp.mqtt().port(), 1884u);
  EXPECT_EQ(resp.mqtt().client_id(), "modbus-get-config");
  EXPECT_EQ(resp.mqtt().username(), "user");
  EXPECT_EQ(resp.mqtt().password(), "secret");
  EXPECT_EQ(resp.mqtt().keepalive_sec(), 30u);
  EXPECT_TRUE(resp.mqtt().clean_session());
  EXPECT_EQ(resp.mqtt().connect_timeout_ms(), 3000u);
}

// 验证：GetConfig 能从本地 SQLite 持久化配置恢复当前 MQTT 参数。
TEST(ModbusRtuLinkManagerTest, GetConfigReturnsPersistedMqttAfterReload) {
  ScopedTempDir dir;
  const auto configDbPath = dir.path() / "config.db";
  const auto update = MakeMqttUpdateRequest("persisted.example", 1885, "modbus-persisted");
  {
    LinkManager mgr("ModbusRTU", configDbPath);
    ModbusRTUProto::UpdateConfigResponse updateResp;
    ASSERT_TRUE(mgr.UpdateConfig(update, &updateResp).ok());
  }

  LinkManager reloaded("ModbusRTU", configDbPath);
  reloaded.LoadPersistedConfig();
  ModbusRTUProto::GetConfigResponse resp;
  ASSERT_TRUE(reloaded.GetConfig(&resp).ok());
  ASSERT_TRUE(resp.configured());
  ASSERT_TRUE(resp.has_mqtt());
  EXPECT_EQ(resp.mqtt().host(), "persisted.example");
  EXPECT_EQ(resp.mqtt().port(), 1885u);
  EXPECT_EQ(resp.mqtt().client_id(), "modbus-persisted");
}

// 验证：MQTT UART 链路补齐默认超时，保留已有连接显式指定的请求超时。
TEST(ModbusRtuLinkManagerTest, UpsertLinkNormalizesMqttDefaults) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req = MakeMqttLinkReq("conn-mqtt-defaults", "RS485-1", 1);
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  const auto& cfg = info.config();
  EXPECT_EQ(cfg.transport_type(), ModbusRTUProto::TRANSPORT_MQTT_UART);
  EXPECT_EQ(cfg.serial_port(), "RS485-1");
  EXPECT_EQ(cfg.request_timeout_ms(), 2000u);
  EXPECT_EQ(cfg.serial_byte_timeout_ms(), 100u);
  EXPECT_EQ(cfg.serial_frame_timeout_ms(), 100u);
  EXPECT_EQ(cfg.serial_est_size(), 256u);

  req.mutable_config()->set_request_timeout_ms(3000);
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());
  EXPECT_EQ(info.config().request_timeout_ms(), 3000u);
}

// 验证：未下发 MQTT 全局参数时，MQTT UART 链路不能启动连接功能。
TEST(ModbusRtuLinkManagerTest, StartLinkRejectsMqttWithoutUpdateConfig) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req = MakeMqttLinkReq("conn-mqtt-start", "RS485-1", 1);
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(req, &info).ok());

  auto st = mgr.StartLink("conn-mqtt-start");
  EXPECT_EQ(st.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：共用 MQTT 串口的链路按请求归属记录收发和超时，即使创建总线的链路已停止。
TEST(ModbusRtuLinkManagerTest, SharedMqttBusLogsCurrentCommandLink) {
  FakeDataCenterState state;
  auto mqtt = std::make_shared<MQTTManagerProto::MockMQTTManagerServiceStub>();
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(MakeStub(&state));
  ModbusRTUProto::UpdateConfigResponse configResponse;
  ASSERT_TRUE(mgr.UpdateConfig(MakeMqttUpdateRequest("127.0.0.1", 1883, "shared-bus-test"),
                               &configResponse).ok());
  mgr.setMqttStub(mqtt);

  ModbusRTUProto::LinkInfo opener;
  ASSERT_TRUE(mgr.UpsertLink(MakeMqttLinkReq("NB7", "RS485-1", 7), &opener).ok());
  ModbusRTUProto::LinkInfo requester;
  ASSERT_TRUE(mgr.UpsertLink(MakeMqttLinkReq("NB5", "RS485-1", 5), &requester).ok());
  for (const auto* name : {"NB7", "NB5"}) {
    ModbusRTUProto::UpsertPointTableRequest pointTable;
    pointTable.set_conn_name(name);
    pointTable.set_replace(true);
    *pointTable.add_points() = MakeWriteSingleRegisterPoint("setpoint", 10);
    ASSERT_TRUE(mgr.UpsertPointTable(pointTable).ok());
    ASSERT_TRUE(mgr.StartLink(name).ok());
  }
  ASSERT_TRUE(ModbusRTULinkManagerTestPeer::SharesBus(mgr, "NB7", "NB5"));
  ASSERT_TRUE(mgr.StopLink("NB7").ok());

  EXPECT_CALL(*mqtt, RequestAndWait(_, _, _))
      .WillOnce([](grpc::ClientContext*, const MQTTManagerProto::RequestAndWaitRequest& request,
                   MQTTManagerProto::RequestAndWaitResponse* response) {
        // 写单寄存器的成功响应回显请求中的 RTU 帧。
        const auto requestJson = boost::json::parse(request.payload());
        const auto& fields = requestJson.as_object();
        EXPECT_EQ(request.timeout_ms(), 2000u);
        EXPECT_EQ(fields.at("taskTimeout").to_number<uint32_t>(), request.timeout_ms());
        response->set_ok(true);
        response->set_payload(boost::json::serialize(boost::json::object{
            {"token", fields.at("token")}, {"status", 0}, {"data", fields.at("data")}}));
        return grpc::Status::OK;
      })
      .WillOnce(Return(grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "等待响应超时")));

  DataCenterProto::ExecuteCommandRequest command;
  command.mutable_src()->set_conn_id(99);
  command.mutable_src()->set_tag("iec104-setpoint");
  command.mutable_dst()->set_conn_id(requester.conn_id());
  command.mutable_dst()->set_module_name("ModbusRTU");
  command.mutable_dst()->set_conn_name("NB5");
  command.mutable_dst()->set_tag("setpoint");
  command.mutable_value()->set_double_value(10.0);
  command.set_quality(DataCenterProto::QUALITY_GOOD);

  struct LogCapture {
    std::ostringstream stream;
    decltype(boost::log::add_console_log(stream)) sink = boost::log::add_console_log(
        stream,
        boost::log::keywords::format = (boost::log::expressions::stream << boost::log::expressions::smessage));
    ~LogCapture() { boost::log::core::get()->remove_sink(sink); }
  } logs;
  DataCenterProto::ExecuteCommandResponse accepted;
  EXPECT_TRUE(mgr.ExecuteCommand(command, &accepted).ok());
  EXPECT_EQ(accepted.status(), DataCenterProto::COMMAND_ACCEPTED);
  DataCenterProto::ExecuteCommandResponse timedOut;
  EXPECT_TRUE(mgr.ExecuteCommand(command, &timedOut).ok());
  EXPECT_EQ(timedOut.status(), DataCenterProto::COMMAND_TIMEOUT);
  ASSERT_TRUE(mgr.StopLink("NB5").ok());

  const auto messages = logs.stream.str();
  EXPECT_THAT(messages, HasSubstr("UART 请求发送: conn_name=NB5, serial_port=RS485-1, device_id=5,"));
  EXPECT_THAT(messages, HasSubstr("UART 响应接收: conn_name=NB5, serial_port=RS485-1, device_id=5, RTU报文=05 06"));
  EXPECT_THAT(messages, HasSubstr("UART 请求失败: conn_name=NB5, serial_port=RS485-1, device_id=5, 原因=请求响应 RPC 失败: 等待响应超时"));
}

namespace {
template <class Port>
class SharedRtuLinkTest : public ::testing::Test {
protected:
  FakeDataCenterState state;
  Port port;
  ScopedTempDir dir;
  std::unique_ptr<LinkManager> mgr = std::make_unique<LinkManager>("ModbusRTU", dir.path() / "config.db");

  void SetUp() override {
    mgr->setDataCenterStub(MakeStub(&state));
    if constexpr (std::is_same_v<Port, ModbusRTU::BlockingPty>) {
      ASSERT_TRUE(port.ok()) << port.error();
    } else {
      ModbusRTUProto::UpdateConfigResponse response;
      ASSERT_TRUE(mgr->UpdateConfig(MakeMqttUpdateRequest("127.0.0.1", 1883, "shared-lifecycle"), &response).ok());
      mgr->setMqttStub(port.stub);
    }
  }

  void TearDown() override {
    port.ReleaseAll();
    mgr.reset();
  }

  ModbusRTUProto::UpsertLinkRequest LinkRequest(const char* name, uint32_t id, uint32_t timeoutMs = 8000) {
    if constexpr (std::is_same_v<Port, ModbusRTU::BlockingPty>) {
      auto request = MakeMinimalLinkReq(name, port.slavePath().c_str(), id);
      // 阻塞在途响应的超时应大于排队、启动和撤销的等待，不能靠第一台超时让第二台通过。
      *request.mutable_config()->mutable_serial() = port.Config(timeoutMs);
      return request;
    } else {
      return MakeMqttLinkReq(name, "RS485-1", id);
    }
  }

  static ModbusRTUProto::UpsertPointTableRequest Table(const char* name, const ModbusRTUProto::Point& point) {
    ModbusRTUProto::UpsertPointTableRequest table;
    table.set_conn_name(name);
    table.set_replace(true);
    *table.add_points() = point;
    return table;
  }

  grpc::Status Configure(const char* name, uint32_t id, const ModbusRTUProto::Point& point,
                         bool explicitBlock = false) {
    auto request = LinkRequest(name, id);
    request.mutable_config()->set_poll_interval_ms(30000);
    if (explicitBlock) {
      auto* plan = request.mutable_config()->mutable_read_plan();
      plan->set_mode(ModbusRTUProto::READ_PLAN_MODE_EXPLICIT);
      auto* block = plan->add_blocks();
      block->set_function(point.function());
      block->set_start(point.address());
      block->set_quantity(1);
    }
    ModbusRTUProto::LinkInfo info;
    auto status = mgr->UpsertLink(request, &info);
    if (!status.ok()) return status;
    return mgr->UpsertPointTable(Table(name, point));
  }

  // 失败路径先唤醒阻塞的调用，再让 future 析构和连接线程退出。
  bool ReleaseOnFailure(bool ready) {
    if (!ready) {
      port.ReleaseAll();
      state.Close();
    }
    return ready;
  }

  bool WaitForResult(auto& operation) {
    return ReleaseOnFailure(operation.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
  }

  void CheckQueuedReadWithdrawal(bool remove);
};

class SharedMqttLinkTest : public SharedRtuLinkTest<ModbusRTU::BlockingMqtt> {
protected:
  ModbusRTU::BlockingMqtt& mqtt = port;

  void Reload() {
    mgr.reset();
    mgr = std::make_unique<LinkManager>("ModbusRTU", dir.path() / "config.db");
    mgr->setDataCenterStub(MakeStub(&state));
    mgr->LoadPersistedConfig();
    mgr->setMqttStub(mqtt.stub);
  }
};

using SharedSerialLinkTest = SharedRtuLinkTest<ModbusRTU::BlockingPty>;

template <class Fixture>
class AgcRtuLinkTest : public Fixture {
protected:
  using Fixture::mgr;
  using Fixture::port;
  using Fixture::state;
  using Fixture::ReleaseOnFailure;
  using Fixture::WaitForResult;
  uint32_t connId = 0;

  // 先完成一次正常轮询，随后不必等待第二轮就应收到独立的写后实测。
  void StartPowerLink(bool block = false, uint32_t timeoutMs = 8000,
                      const ModbusRTUProto::Point& setpoint = MakeWriteSingleRegisterPoint("setpoint", 21)) {
    auto request = this->LinkRequest("A", 7, timeoutMs);
    auto *config = request.mutable_config();
    config->set_address_base(ModbusRTUProto::ADDRESS_BASE_ONE);
    config->set_poll_interval_ms(30000);
    auto power = MakeHoldingRegisterPoint("power", 13);
    power.set_deadband_decimal("10");
    power.set_scale_decimal("0.1");
    power.set_offset_decimal("1");
    if (block) {
      power.set_type(ModbusRTUProto::DATA_TYPE_INT32);
      power.set_function(ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS);
      auto *plan = config->mutable_read_plan();
      plan->set_mode(ModbusRTUProto::READ_PLAN_MODE_EXPLICIT);
      auto *range = plan->add_blocks();
      range->set_function(power.function());
      range->set_start(11);
      range->set_quantity(4);
      port.SetReadRegisters({11, 22, 0xffff, 0xffd6});
    } else {
      port.SetReadRegisters({123});
    }
    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr->UpsertLink(request, &info).ok());
    connId = info.conn_id();
    auto table = this->Table("A", power);
    *table.add_points() = setpoint;
    ASSERT_TRUE(mgr->UpsertPointTable(table).ok());
    ASSERT_TRUE(mgr->StartLink("A").ok());
    ASSERT_TRUE(WaitForSubscriptionCount(state, connId, 1));
    ASSERT_TRUE(port.WaitForCalls(1));
    const auto before = state.GetPublishCount(connId, "__communication_state");
    port.Release();
    ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 1, std::chrono::seconds(2)));
    ASSERT_TRUE(state.WaitForPublishCount(connId, "__communication_state", before + 1, std::chrono::seconds(2)));
    const auto heartbeat = state.GetPublishedUpdates(connId, "__communication_state");
    ASSERT_EQ(heartbeat.back().value().int_value(), 1);
  }

  DataCenterProto::PointUpdate Command(const std::string& token, uint16_t value, bool absolute = true) const {
    auto update = MakeDeliveredUpdate(99, connId, "setpoint", value);
    auto *context = update.mutable_agc_dispatch();
    context->set_token(token);
    context->set_measurement_tag("member-p");
    context->set_absolute(absolute);
    context->set_measurement_conn_id(connId);
    context->set_measurement_point("power");
    context->set_route_revision(17);
    return update;
  }

  // 只验证一笔回读的场景显式配对量测目标，避免依赖补读线程的执行时机。
  static DataCenterProto::PointUpdate MatchFirstRead(DataCenterProto::PointUpdate update,
                                                     const std::string& targetKw, bool block = false) {
    using mskdsp::numeric::Decimal20;
    auto* target = update.mutable_agc_dispatch()->mutable_read_target();
    target->set_scale_decimal("1");
    const auto measured = Decimal20::Parse(block ? "-3.2" : "13.3").value();
    target->set_offset_decimal(Decimal20::Parse(targetKw).value().Subtract(measured).value().ToFixedString());
    if (!update.agc_dispatch().absolute()) target->set_absolute_target_kw_decimal(targetKw);
    return update;
  }

  // 等待订阅线程实际收到新命令，再放行在途事务，确保旧命令没有机会追加请求。
  bool DeliverAndWaitForWithdrawal(const DataCenterProto::PointUpdate& update) {
    std::promise<void> withdrawn;
    auto done = withdrawn.get_future();
    std::stop_callback callback(ModbusRTULinkManagerTestPeer::CurrentFollowUps(*mgr), [&] { withdrawn.set_value(); });
    state.DeliverUpdate(update);
    return WaitForResult(done);
  }

  // 用同口已排队的另一笔控制占住下一次授权，检查后续重试和反馈能否在排队时取消。
  static auto QueueOtherWrite(std::shared_ptr<ModbusRTU::ScheduledBus> bus) {
    return std::async(std::launch::async, [bus] {
      return bus->WriteSingleRegister({8, "B", {}, ModbusRTU::BusPriority::AgcControl}, 20, 35);
    });
  }

  void CheckPowerReadback(bool block);
  void CheckReachedTarget(bool zero);
  void CheckRetryAndFollowupReads(bool timeoutSecondRead);
  void CheckRejectedFeedback();
  void CheckReplacedAbsoluteWrite();
  void CheckQueuedFeedbackWithdrawal();
  void CheckManualWriteSupersedesFeedback(bool retryQueued = false);
};

using AgcMqttLinkTest = AgcRtuLinkTest<SharedMqttLinkTest>;
using AgcSerialLinkTest = AgcRtuLinkTest<SharedSerialLinkTest>;

// 验证：不同来源和增量是合并边界，重连重复的同一增量不会被再次执行。
TEST_F(AgcMqttLinkTest, AbsoluteCoalescingPreservesDeltaAndSourceBoundaries) {
  const auto delta = Command("delta-a", 3, false);
  EXPECT_TRUE(ModbusRTULinkManagerTestPeer::StopAfterDelta(Command("start", 10), delta));
  auto other = Command("other", 31);
  other.set_src_conn_id(100);
  const auto pending = ModbusRTULinkManagerTestPeer::QueuedSetpoints(
      {Command("old", 10), Command("new", 20), delta, delta, Command("delta-b", 4, false),
       Command("next", 30), other, Command("last", 32)});
  EXPECT_EQ(pending, (std::vector<double>{20, 3, 4, 30, 31, 32}));
}

class AgcMqttReadbackTest : public AgcMqttLinkTest, public ::testing::WithParamInterface<bool> {};

template <class Fixture>
void AgcRtuLinkTest<Fixture>::CheckPowerReadback(bool block) {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink(block));
  const auto completed = state.GetPublishCount(connId, "__communication_state");
  state.DeliverUpdate(MatchFirstRead(Command("round-1", 50), "50", block));
  ASSERT_TRUE(port.WaitForCalls(2));
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(3));
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 3u);
  EXPECT_EQ(frames[1][0], 7);
  EXPECT_EQ(frames[1][1], 6);
  EXPECT_EQ(frames[1][3], 20);
  EXPECT_EQ(frames[1][5], 50);
  EXPECT_EQ(frames[2], frames[0]);
  EXPECT_EQ(frames[2][1], block ? 4 : 3);
  EXPECT_EQ(frames[2][3], block ? 10 : 12);
  EXPECT_EQ(frames[2][5], block ? 4 : 1);
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  port.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, std::chrono::seconds(2)));
  const auto updates = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(updates.size(), 2u);
  EXPECT_FALSE(updates.front().has_agc_feedback());
  const auto& sample = updates.back();
  EXPECT_EQ(sample.value().decimal_value(), block ? "-3.20000000000000000000" : "13.30000000000000000000");
  EXPECT_EQ(sample.value().decimal_value(), updates.front().value().decimal_value());
  EXPECT_GE(sample.ts_ms(), updates.front().ts_ms());
  EXPECT_GT(sample.ts_ms(), 0);
  EXPECT_EQ(sample.quality(), DataCenterProto::QUALITY_GOOD);
  ASSERT_TRUE(sample.has_quality_flags());
  EXPECT_EQ(sample.quality_flags(), 0u);
  ASSERT_TRUE(sample.has_agc_feedback());
  EXPECT_EQ(sample.agc_feedback().token(), "round-1");
  EXPECT_EQ(sample.agc_feedback().group_conn_id(), 99u);
  EXPECT_EQ(sample.agc_feedback().measurement_tag(), "member-p");
  EXPECT_EQ(sample.agc_feedback().route_revision(), 17u);
  // 写点默认倍率为 1，不能借用有功读点的 0.1 倍率或偏移。
  ASSERT_TRUE(sample.agc_feedback().has_write_grid());
  const auto& grid = sample.agc_feedback().write_grid();
  EXPECT_EQ(grid.step_decimal(), "1.00000000000000000000");
  EXPECT_EQ(grid.setpoint_decimal(), "50.00000000000000000000");
  EXPECT_EQ(grid.increase_steps(), 65485u);
  EXPECT_EQ(grid.decrease_steps(), 50u);
  EXPECT_EQ(port.PeakInFlight(), 1u);
  EXPECT_EQ(state.GetPublishCount(connId, "__communication_state"), completed);
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcControl), 1u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcFeedback), 1u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::Normal), 1u);
}

// 验证：同值回读携带本轮关联信息，沿用地址基准、符号、功能码和工程量换算。
TEST_P(AgcMqttReadbackTest, PairsFreshMeasurementOnlyAfterWriteAck) {
  CheckPowerReadback(GetParam());
}

class AgcSerialReadbackTest : public AgcSerialLinkTest, public ::testing::WithParamInterface<bool> {};

// 验证：直连点读及显式读块都要在写应答之后另发一帧，带本轮标识上送同值新样本。
TEST_P(AgcSerialReadbackTest, PairsFreshMeasurementOnlyAfterWriteAck) {
  CheckPowerReadback(GetParam());
}

INSTANTIATE_TEST_SUITE_P(PointAndBlock, AgcSerialReadbackTest, ::testing::Bool());

INSTANTIATE_TEST_SUITE_P(PointAndBlock, AgcMqttReadbackTest, ::testing::Bool());

template <class Fixture>
void AgcRtuLinkTest<Fixture>::CheckReachedTarget(bool zero) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  auto command = Command("reached", 0);
  command.mutable_value()->set_decimal_value(zero ? "0" : "40.03");
  // 协议层读到 13.3。AGC 换算后为 0 或 40，后者等于寄存器取整后的设点。
  auto* target = command.mutable_agc_dispatch()->mutable_read_target();
  target->set_scale_decimal(zero ? "1" : "3");
  target->set_offset_decimal(zero ? "-13.3" : "0.1");
  state.DeliverUpdate(command);
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  EXPECT_TRUE(ModbusRTULinkManagerTestPeer::PowerFollowUps(*mgr).stop_requested());
  const auto updates = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(updates.size(), 2u);
  EXPECT_EQ(updates.back().agc_feedback().token(), "reached");
  EXPECT_EQ(updates.back().value().decimal_value(), "13.30000000000000000000");
  EXPECT_FALSE(port.WaitForCalls(4, 2500ms));
}

// 验证：透传首次读到 0 kW 时不再补读，写前相同的缓存不替代首读。
TEST_F(AgcMqttLinkTest, StopsAfterFirstZeroPowerFeedback) {
  CheckReachedTarget(true);
}

// 验证：直连按写点舍入后的设点和成员量测倍率、偏移确认首次到位。
TEST_F(AgcSerialLinkTest, StopsAfterFirstFeedbackAtEncodedSetpoint) {
  CheckReachedTarget(false);
}

// 验证：增量本身与首笔实测相等且偏差小于死区时仍须补读，第二笔到绝对目标即停。
TEST_F(AgcMqttLinkTest, DeltaStopsAtAbsoluteTargetOnSecondRead) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  auto command = Command("delta", 13, false);
  auto* target = command.mutable_agc_dispatch()->mutable_read_target();
  target->set_scale_decimal("1");
  target->set_offset_decimal("-0.3");
  target->set_absolute_target_kw_decimal("14");
  state.DeliverUpdate(command);
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  EXPECT_FALSE(ModbusRTULinkManagerTestPeer::PowerFollowUps(*mgr).stop_requested());
  port.SetReadRegisters({133});
  ASSERT_TRUE(port.WaitForCalls(4, 5s));
  port.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 3, 2s));
  EXPECT_TRUE(ModbusRTULinkManagerTestPeer::PowerFollowUps(*mgr).stop_requested());
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 4u);
  EXPECT_EQ(frames.back(), frames.front());
}

// 验证：首笔已到位但上送失败时继续读，成功上送同一目标后再停。
TEST_F(AgcMqttLinkTest, FailedPublicationCannotConfirmTarget) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  auto command = Command("retry-read", 50);
  auto* target = command.mutable_agc_dispatch()->mutable_read_target();
  target->set_scale_decimal("1");
  target->set_offset_decimal("0");
  port.SetReadRegisters({490});
  state.FailPublishForTag("power");
  state.DeliverUpdate(command);
  port.Release(2);
  ASSERT_TRUE(port.WaitForCalls(4, 5s));
  EXPECT_EQ(state.GetFailedPublishCount(connId, "power"), 1u);
  EXPECT_FALSE(ModbusRTULinkManagerTestPeer::PowerFollowUps(*mgr).stop_requested());
  state.AllowPublishForTag("power");
  port.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  EXPECT_TRUE(ModbusRTULinkManagerTestPeer::PowerFollowUps(*mgr).stop_requested());
}

// 验证：旧消息、缺少真实设点和换算异常都不能据单笔实测停止补读。
TEST(ModbusRtuLinkManagerTest, RejectsMissingOrInvalidPowerReadTargets) {
  using ModbusRTU::PowerReadTarget;
  DataCenterProto::AgcPowerDispatch dispatch;
  DataCenterProto::AgcPowerFeedback feedback;
  dispatch.set_absolute(true);
  feedback.mutable_write_grid()->set_setpoint_decimal("0");
  EXPECT_FALSE(PowerReadTarget::Resolve(dispatch, feedback));
  auto* target = dispatch.mutable_read_target();
  target->set_scale_decimal("1");
  EXPECT_FALSE(PowerReadTarget::Resolve(dispatch, feedback));
  target->set_offset_decimal("0");
  EXPECT_TRUE(PowerReadTarget::Resolve(dispatch, feedback));
  feedback.clear_write_grid();
  EXPECT_FALSE(PowerReadTarget::Resolve(dispatch, feedback));
  dispatch.set_absolute(false);
  EXPECT_FALSE(PowerReadTarget::Resolve(dispatch, feedback));
  target = dispatch.mutable_read_target();
  target->set_absolute_target_kw_decimal("0");
  target->set_scale_decimal("0");
  EXPECT_FALSE(PowerReadTarget::Resolve(dispatch, feedback));
  target->set_scale_decimal("bad");
  EXPECT_FALSE(PowerReadTarget::Resolve(dispatch, feedback));
  target->set_scale_decimal(std::string(100, '9'));
  const auto large = PowerReadTarget::Resolve(dispatch, feedback);
  ASSERT_TRUE(large);
  EXPECT_FALSE(large->Reached(mskdsp::numeric::Decimal20::FromInt64(2).value()));
}

template <class Fixture>
void AgcRtuLinkTest<Fixture>::CheckRetryAndFollowupReads(bool timeoutSecondRead) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink(false, 500));
  port.TimeoutNext();
  state.DeliverUpdate(Command("retry", 50));
  ASSERT_TRUE(port.WaitForCalls(2));
  port.Release();
  // 直连仍需等 500 毫秒应答和迟到帧隔离，透传桩直接返回超时。
  ASSERT_TRUE(port.WaitForCalls(3, timeoutSecondRead ? 900ms : 1800ms));
  const auto writes = port.Frames();
  ASSERT_EQ(writes.size(), 3u);
  EXPECT_EQ(writes[1][1], 6);
  EXPECT_EQ(writes[1][5], 50);
  EXPECT_EQ(writes[2], writes[1]);
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(4));
  if (timeoutSecondRead) port.TimeoutNext();
  port.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  ASSERT_TRUE(port.WaitForCalls(5, 1500ms));
  // 实测只变动 1 kW，未超过普通轮询的 10 kW 死区。
  port.SetReadRegisters({133});
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(6, 1500ms));
  const auto beforeLast = timeoutSecondRead ? 2u : 3u;
  EXPECT_EQ(state.GetPublishCount(connId, "power"), beforeLast);
  port.SetReadRegisters({143});
  port.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", beforeLast + 1, 2s));
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 6u);
  for (size_t i = 3; i < frames.size(); ++i) EXPECT_EQ(frames[i], frames.front());
  const auto updates = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(updates.size(), beforeLast + 1);
  for (size_t i = 1; i < updates.size(); ++i) {
    EXPECT_EQ(updates[i].agc_feedback().token(), "retry");
    EXPECT_EQ(updates[i].agc_feedback().write_grid().setpoint_decimal(), "50.00000000000000000000");
  }
  EXPECT_EQ(updates[1].value().decimal_value(), "13.30000000000000000000");
  if (!timeoutSecondRead) EXPECT_EQ(updates[2].value().decimal_value(), "14.30000000000000000000");
  EXPECT_EQ(updates.back().value().decimal_value(), "15.30000000000000000000");
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcControl), 2u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcFeedback), 3u);
  if (timeoutSecondRead) EXPECT_FALSE(port.WaitForCalls(7, 4600ms));
}

// 验证：直连绝对写超时后以原值、原标识重试，实测持续变化时连续补读两次。
TEST_F(AgcSerialLinkTest, RetriesAbsoluteWriteAndFollowsChangingPower) {
  CheckRetryAndFollowupReads(false);
}

// 验证：透传绝对写重试成功后，补读超时仍只补读一次，不重写、不虚构样本且最多三次读。
TEST_F(AgcMqttLinkTest, ReadTimeoutConsumesOneOfThreeReadsWithoutAnotherWrite) {
  CheckRetryAndFollowupReads(true);
}

// 验证：排队 45 秒的设点仍能重试且成功不续期，已满一分钟的首写立即失败，不发送也不重试。
TEST_F(AgcMqttLinkTest, PowerWriteAndRetryShareDeadlineFromReceipt) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  port.TimeoutNext();
  port.ReleaseAll();
  EXPECT_TRUE(ModbusRTULinkManagerTestPeer::WriteAfterQueueDelay(*mgr, Command("late", 40), 45s).ok());
  const auto expired = ModbusRTULinkManagerTestPeer::WriteAfterQueueDelay(*mgr, Command("expired", 41), 60s);
  EXPECT_EQ(expired.error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 3u);
  EXPECT_EQ(frames[1][5], 40);
  EXPECT_EQ(frames[2], frames[1]);
}

// 验证：两次写超时后先读实际功率再恢复普通采集，增量写不重放，未确认的同值实测不带写标识。
TEST_F(AgcMqttLinkTest, LimitsRetryToOneAbsoluteWriteWithoutBlockingOtherDevices) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  ASSERT_TRUE(Configure("B", 8, MakeHoldingRegisterPoint("voltage", 10)).ok());
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  port.TimeoutNext(2);
  state.DeliverUpdate(Command("twice", 40));
  ASSERT_TRUE(port.WaitForCalls(2));
  ASSERT_TRUE(mgr->StartLink("B").ok());
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 0, 1));
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(3, 900ms));
  const auto writes = port.Frames();
  ASSERT_EQ(writes.at(2), writes.at(1));
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(4, 1s));
  EXPECT_EQ(port.Frames().at(3), writes.front());
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(5, 1s));
  const auto frames = port.Frames();
  EXPECT_EQ(frames.at(4)[0], 8);
  EXPECT_EQ(frames.at(4)[1], 3);
  ASSERT_EQ(state.GetPublishCount(connId, "power"), 2u);
  const auto updates = state.GetPublishedUpdates(connId, "power");
  EXPECT_EQ(updates.back().value().decimal_value(), updates.front().value().decimal_value());
  EXPECT_FALSE(updates.back().has_agc_feedback());
  EXPECT_EQ(updates.back().quality(), DataCenterProto::QUALITY_GOOD);
  ModbusRTUProto::LinkInfo link;
  ASSERT_TRUE(mgr->GetLink("A", &link).ok());
  EXPECT_FALSE(link.last_error().empty());
  port.Release();
  port.TimeoutNext();
  state.DeliverUpdate(Command("delta", 5, false));
  ASSERT_TRUE(port.WaitForCalls(6));
  EXPECT_EQ(port.Frames().at(5)[5], 5);
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(7));
  EXPECT_EQ(port.Frames().at(6), frames.front());
  port.SetReadRegisters({133});
  port.Release();
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForNoAgcTask(*bus));
  const auto deltaSamples = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(deltaSamples.size(), 3u);
  EXPECT_EQ(deltaSamples.back().value().decimal_value(), "14.30000000000000000000");
  EXPECT_FALSE(deltaSamples.back().has_agc_feedback());
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcControl), 3u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcFeedback), 2u);
  port.SetReadRegisters({123});
  state.DeliverUpdate(MatchFirstRead(Command("recovered", 30), "30"));
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 4, 2s));
  const auto samples = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(samples.size(), 4u);
  EXPECT_EQ(samples.back().agc_feedback().token(), "recovered");
  EXPECT_EQ(port.Frames().at(7)[5], 30);
  EXPECT_EQ(port.Frames().size(), 9u);
}

// 验证：直连写未确认也要读配对的显式读块，实测不能继承上次已确认写的关联标识或步长。
TEST_F(AgcSerialLinkTest, UnconfirmedWriteRefreshesBlockWithoutPreviousFeedback) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink(true, 250));
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  state.DeliverUpdate(MatchFirstRead(Command("confirmed", 30), "30", true));
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForNoAgcTask(*bus));
  port.TimeoutNext(2);
  state.DeliverUpdate(MatchFirstRead(Command("lost", 40), "40", true));
  port.Release(3);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 3, 4s));
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForNoAgcTask(*bus));
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 6u);
  EXPECT_EQ(frames[4], frames[3]);
  EXPECT_EQ(frames[5], frames.front());
  const auto samples = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(samples.size(), 3u);
  EXPECT_EQ(samples[1].agc_feedback().token(), "confirmed");
  EXPECT_EQ(samples[2].value().decimal_value(), samples[1].value().decimal_value());
  EXPECT_GT(samples[2].ts_ms(), samples[1].ts_ms());
  EXPECT_FALSE(samples[2].has_agc_feedback());
}

// 验证：写未确认时首读让已确认首读先行，缺测重读让全部首读先行，上送成功后停止且不再重写。
TEST_F(AgcMqttLinkTest, UnconfirmedWriteRetriesMissingSampleUntilPublished) {
  using namespace std::chrono_literals;
  using ModbusRTU::AgcReadStage;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  // 同口另一台尚未发起首读，不能妨碍本台写和重试，但应阻止本台提前进入下一阶段。
  auto other = bus->beginAgcWrite();
  ASSERT_TRUE(other);
  other->beginFeedback(AgcReadStage::ConfirmedFirst);
  state.FailPublishForTag("power");
  port.TimeoutNext(3);
  state.DeliverUpdate(Command("lost", 40));
  port.Release(2);
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 1, 0));
  ASSERT_EQ(port.Frames().size(), 3u);
  other->beginFeedback(AgcReadStage::UnconfirmedFirst);
  ASSERT_TRUE(port.WaitForCalls(4));
  port.Release();
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 1, 0));
  ASSERT_EQ(port.Frames().size(), 4u);
  other->beginFeedback(AgcReadStage::MissingRetry);
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(6));
  other.reset();
  EXPECT_EQ(state.GetFailedPublishCount(connId, "power"), 1u);
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  state.AllowPublishForTag("power");
  port.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForNoAgcTask(*bus));
  const auto samples = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(samples.size(), 2u);
  EXPECT_FALSE(samples.back().has_agc_feedback());
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcControl), 2u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcFeedback), 3u);
}

// 验证：一台写成功但连续三次读超时后释放本口，普通采集恢复且不能伪造反馈或再次下发。
TEST_F(AgcMqttLinkTest, ThreeMissingReadbacksReleasePortWithoutRewriting) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  ASSERT_TRUE(Configure("B", 8, MakeHoldingRegisterPoint("voltage", 10)).ok());
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  state.DeliverUpdate(Command("unresponsive", 40));
  ASSERT_TRUE(port.WaitForCalls(2));
  ASSERT_TRUE(mgr->StartLink("B").ok());
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 0, 1));
  port.TimeoutNext(3);
  port.Release(4);
  ASSERT_TRUE(port.WaitForCalls(6, 1500ms));
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 6u);
  for (size_t i = 2; i < 5; ++i) EXPECT_EQ(frames[i], frames.front());
  EXPECT_EQ(frames.back()[0], 8);
  EXPECT_EQ(frames.back()[1], 3);
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcControl), 1u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcFeedback), 3u);
}

// 验证：连续两轮写读均无应答时只限制后续读次数，每轮继续写和重试，读到实测后恢复补读。
TEST_F(AgcMqttLinkTest, RepeatedMissingPowerLimitsReadsAndRecoversAfterOneSample) {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  size_t count = 1;
  const auto run = [&](uint16_t target, size_t reads, bool hasSample) {
    const auto first = count;
    count += 2 + reads;
    port.TimeoutNext(2 + reads - (hasSample ? 1 : 0));
    state.DeliverUpdate(Command(std::to_string(target), target));
    port.Release(2 + reads);
    ASSERT_TRUE(port.WaitForCalls(count));
    ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForNoAgcTask(*bus));
    const auto frames = port.Frames();
    ASSERT_EQ(frames.size(), count);
    EXPECT_EQ(frames[first][1], 6);
    EXPECT_EQ(frames[first], frames[first + 1]);
    for (auto i = first + 2; i < count; ++i) EXPECT_EQ(frames[i], frames.front());
  };
  ASSERT_NO_FATAL_FAILURE(run(10, 3, false));
  ASSERT_NO_FATAL_FAILURE(run(20, 3, false));
  ASSERT_NO_FATAL_FAILURE(run(30, 1, false));
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  ASSERT_NO_FATAL_FAILURE(run(40, 1, true));
  ASSERT_NO_FATAL_FAILURE(run(50, 3, true));
  const auto samples = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(samples.size(), 3u);
  EXPECT_FALSE(samples[1].has_agc_feedback());
  EXPECT_FALSE(samples[2].has_agc_feedback());
}

// 验证：未确认写的实测请求已发出时收到新目标，旧回包不能作为新功率发布，后续目标照常执行。
TEST_F(AgcMqttLinkTest, NewTargetDiscardsInFlightUnconfirmedRead) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  port.TimeoutNext(2);
  state.DeliverUpdate(Command("old", 40));
  port.Release(2);
  ASSERT_TRUE(port.WaitForCalls(4));
  ASSERT_EQ(port.Frames().at(3)[1], 3);
  ASSERT_TRUE(DeliverAndWaitForWithdrawal(MatchFirstRead(Command("new", 50), "50")));
  port.Release(3);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 6u);
  EXPECT_EQ(frames[4][1], 6);
  EXPECT_EQ(frames[4][5], 50);
  EXPECT_EQ(frames[5], frames.front());
  const auto samples = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(samples.size(), 2u);
  EXPECT_EQ(samples.back().agc_feedback().token(), "new");
}

// 验证：同连接新写接替旧补读时普通请求不能插队，重复快照不取消补读，同值两次后恢复普通读。
TEST_F(AgcMqttLinkTest, NewTargetPreemptsFollowupAndTwoEqualSamplesEndReads) {
  using namespace std::chrono_literals;
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  ASSERT_TRUE(Configure("B", 8, MakeHoldingRegisterPoint("voltage", 10)).ok());
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  state.DeliverUpdate(Command("old", 40));
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, 2s));
  auto next = Command("new", 50);
  // 跨来源的命令不能与旧设点合并，但仍要让等待中的旧补读退出。
  next.set_src_conn_id(100);
  ASSERT_TRUE(port.WaitForCalls(4, 1500ms));
  ASSERT_EQ(port.Frames().at(3)[1], 3);
  ASSERT_TRUE(mgr->StartLink("B").ok());
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 0, 1));
  ASSERT_TRUE(DeliverAndWaitForWithdrawal(next));
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(5, 1500ms));
  EXPECT_EQ(port.Frames().at(4)[1], 6);
  EXPECT_EQ(port.Frames().at(4)[5], 50);
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 3, 2s));
  state.DeliverUpdate(next);
  ASSERT_TRUE(port.WaitForCalls(7, 1500ms));
  const auto frames = port.Frames();
  EXPECT_EQ(frames.at(6), frames.front());
  port.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 4, 2s));
  const auto samples = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(samples.size(), 4u);
  EXPECT_EQ(samples[1].agc_feedback().token(), "old");
  EXPECT_EQ(samples[2].agc_feedback().token(), "new");
  EXPECT_EQ(samples[3].agc_feedback().token(), "new");
  EXPECT_EQ(samples[3].agc_feedback().group_conn_id(), 100u);
  EXPECT_EQ(samples[3].value().decimal_value(), samples[2].value().decimal_value());
  ASSERT_TRUE(port.WaitForCalls(8, 1500ms));
  EXPECT_EQ(port.Frames().at(7)[0], 8);
  port.Release();
  EXPECT_FALSE(port.WaitForCalls(9, 1500ms));
}

struct AgcWriteGridCase {
  ModbusRTUProto::DataType type;
  const char* scale;
  const char* offset;
  const char* requested;
  std::vector<uint8_t> payload;
  const char* step;
  const char* setpoint;
  uint32_t increase;
  uint32_t decrease;
};

class AgcMqttWriteGridTest : public AgcMqttLinkTest, public ::testing::WithParamInterface<AgcWriteGridCase> {};

// 验证：按实际写入整数回传可用步数及工程值，后续增量复用量测窗口时不能继承旧参数。
TEST_P(AgcMqttWriteGridTest, UsesEncodedRegisterAndClearsGridOnDelta) {
  const auto& example = GetParam();
  const bool wide = example.payload.size() == 4;
  auto point = wide ? MakeWriteMultipleRegistersPoint("setpoint", 21) : MakeWriteSingleRegisterPoint("setpoint", 21);
  point.set_type(example.type);
  point.set_scale_decimal(example.scale);
  point.set_offset_decimal(example.offset);
  point.set_byte_order(ModbusRTUProto::BYTE_ORDER_BA);
  if (wide) point.set_word_order(ModbusRTUProto::WORD_ORDER_LH);
  ASSERT_NO_FATAL_FAILURE(StartPowerLink(false, 8000, point));
  auto absolute = Command("absolute", 0);
  absolute.mutable_value()->set_decimal_value(example.requested);
  state.DeliverUpdate(MatchFirstRead(absolute, example.setpoint));
  mqtt.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, std::chrono::seconds(2)));
  const auto frames = mqtt.Frames();
  ASSERT_EQ(frames.size(), 3u);
  const auto& write = frames[1];
  ASSERT_EQ(write.size(), wide ? 13u : 8u);
  EXPECT_EQ(write[1], wide ? 0x10 : 0x06);
  EXPECT_EQ(std::vector<uint8_t>(write.begin() + (wide ? 7 : 4), write.end() - 2), example.payload);
  const auto updates = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(updates.size(), 2u);
  EXPECT_EQ(updates.back().value().decimal_value(), "13.30000000000000000000");
  const auto& feedback = updates.back().agc_feedback();
  EXPECT_EQ(feedback.token(), "absolute");
  ASSERT_TRUE(feedback.has_write_grid());
  EXPECT_EQ(feedback.write_grid().step_decimal(), example.step);
  EXPECT_EQ(feedback.write_grid().setpoint_decimal(), example.setpoint);
  EXPECT_EQ(feedback.write_grid().increase_steps(), example.increase);
  EXPECT_EQ(feedback.write_grid().decrease_steps(), example.decrease);

  auto delta = Command("delta", 0, false);
  delta.mutable_value()->set_decimal_value(example.requested);
  state.DeliverUpdate(MatchFirstRead(delta, "13.3"));
  mqtt.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 3, std::chrono::seconds(2)));
  const auto afterDelta = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(afterDelta.size(), 3u);
  EXPECT_EQ(afterDelta.back().agc_feedback().token(), "delta");
  EXPECT_FALSE(afterDelta.back().agc_feedback().has_write_grid());
  EXPECT_EQ(mqtt.Frames().size(), 5u);
}

INSTANTIATE_TEST_SUITE_P(IntegerWrites, AgcMqttWriteGridTest, ::testing::Values(
    // 两个有符号设点均反算为 -1.5，实际写 -2。负倍率时增大工程值要减小原始码。
    AgcWriteGridCase{ModbusRTUProto::DATA_TYPE_INT16, "-0.2", "1.01", "1.31", {0xfe, 0xff},
                     "0.20000000000000000000", "1.41000000000000000000", 32766u, 32769u},
    AgcWriteGridCase{ModbusRTUProto::DATA_TYPE_INT32, "0.1", "0.125", "-0.025", {0xfe, 0xff, 0xff, 0xff},
                     "0.10000000000000000000", "-0.07500000000000000000", 2147483649u, 2147483646u},
    AgcWriteGridCase{ModbusRTUProto::DATA_TYPE_UINT32, "-0.01", "42949672.95", "0", {0xff, 0xff, 0xff, 0xff},
                     "0.01000000000000000000", "0.00000000000000000000", 4294967295u, 0u}));

// 验证：重连快照中的已执行设点不会重复写，断流期间的新设点仍可收到。
TEST_F(AgcMqttLinkTest, ReconnectSkipsAppliedDispatchButAcceptsNewSnapshot) {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  state.DeliverUpdate(MatchFirstRead(Command("first", 40), "40"));
  mqtt.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, std::chrono::seconds(2)));
  state.CloseSubscriptions(connId);
  ASSERT_TRUE(WaitForSubscriptionCreateCount(state, connId, 2));
  // 同一订阅中的普通写作屏障，若重复执行快照，第四帧的值会错误。
  state.DeliverUpdate(MakeDeliveredUpdate(92, connId, "setpoint", 41));
  ASSERT_TRUE(mqtt.WaitForCalls(4));
  EXPECT_EQ(mqtt.Frames().at(3)[5], 41);
  mqtt.Release();
  state.CloseSubscriptions(connId);
  state.DeliverUpdate(Command("offline", 42));
  ASSERT_TRUE(WaitForSubscriptionCreateCount(state, connId, 3));
  ASSERT_TRUE(mqtt.WaitForCalls(5));
  EXPECT_EQ(mqtt.Frames().at(4)[5], 42);
  mqtt.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 3, std::chrono::seconds(2)));
  const auto updates = state.GetPublishedUpdates(connId, "power");
  EXPECT_EQ(updates.back().agc_feedback().token(), "offline");
}

// 验证：链路功能停用再启用后再次重连，旧的增量设点只能执行一次。
TEST_F(AgcMqttLinkTest, AppliedDeltaIsNotReplayedAfterRestartAndResubscribe) {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  state.DeliverUpdate(MatchFirstRead(Command("delta", 5, false), "13.3"));
  mqtt.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, std::chrono::seconds(2)));
  ASSERT_TRUE(mgr->StopLink("A").ok());
  ASSERT_TRUE(mgr->StartLink("A").ok());
  ASSERT_TRUE(WaitForSubscriptionCreateCount(state, connId, 2));
  ASSERT_TRUE(mqtt.WaitForCalls(4));
  EXPECT_EQ(mqtt.Frames().at(3)[1], 3);
  mqtt.Release();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 4, std::chrono::seconds(2)));
  state.CloseSubscriptions(connId);
  ASSERT_TRUE(WaitForSubscriptionCreateCount(state, connId, 3));
  state.DeliverUpdate(MakeDeliveredUpdate(92, connId, "setpoint", 42));
  ASSERT_TRUE(mqtt.WaitForCalls(5));
  EXPECT_EQ(mqtt.Frames().at(4)[1], 6);
  EXPECT_EQ(mqtt.Frames().at(4)[5], 42);
}

template <class Fixture>
void AgcRtuLinkTest<Fixture>::CheckRejectedFeedback() {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink(false, 500));
  port.TimeoutNext();
  state.DeliverUpdate(Command("failed-write", 10));
  ASSERT_TRUE(port.WaitForCalls(2));
  auto mismatch = Command("other-device", 11);
  mismatch.mutable_agc_dispatch()->set_measurement_conn_id(connId + 1);
  ASSERT_TRUE(DeliverAndWaitForWithdrawal(mismatch));
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(3, std::chrono::seconds(3)));
  EXPECT_EQ(port.Frames().at(2)[1], 6);
  EXPECT_EQ(port.Frames().at(2)[5], 11);
  port.Release();
  state.DeliverUpdate(Command("failed-read", 12));
  ASSERT_TRUE(port.WaitForCalls(4));
  EXPECT_EQ(port.Frames().at(3)[1], 6);
  port.TimeoutNext();
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(5));
  EXPECT_EQ(port.Frames().at(4)[1], 3);
  ASSERT_TRUE(DeliverAndWaitForWithdrawal(MakeDeliveredUpdate(92, connId, "setpoint", 14)));
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(6, std::chrono::seconds(3)));
  EXPECT_EQ(port.Frames().at(5)[5], 14);
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  port.Release();
  state.DeliverUpdate(Command("success", 13));
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, std::chrono::seconds(2)));
  const auto updates = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(updates.size(), 2u);
  EXPECT_EQ(updates.back().agc_feedback().token(), "success");
}

// 验证：新命令撤销旧写的待发回读，读超时不以旧值补齐，错误配对不访问另一台设备。
TEST_F(AgcMqttLinkTest, FailedOrMismatchedDispatchCannotConfirmPower) {
  CheckRejectedFeedback();
}

// 验证：直连超时和错误配对均不能用历史采样确认，后续成功写读仍可确认新标识。
TEST_F(AgcSerialLinkTest, FailedOrMismatchedDispatchCannotConfirmPower) {
  CheckRejectedFeedback();
}

template <class Fixture>
void AgcRtuLinkTest<Fixture>::CheckReplacedAbsoluteWrite() {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  ASSERT_TRUE(this->Configure("B", 8, MakeHoldingRegisterPoint("voltage", 10)).ok());
  ASSERT_TRUE(mgr->StartLink("B").ok());
  ASSERT_TRUE(port.WaitForCalls(2));
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  state.DeliverUpdate(Command("old", 30));
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 1, 0, 0));
  state.DeliverUpdate(MatchFirstRead(Command("latest", 40), "40"));
  ASSERT_TRUE(WaitForReplacedCommandCount(*mgr, "A", 1));
  port.Release();
  ASSERT_TRUE(port.WaitForCalls(3));
  EXPECT_EQ(port.Frames().at(2)[1], 6);
  EXPECT_EQ(port.Frames().at(2)[5], 40);
  port.Release(2);
  ASSERT_TRUE(state.WaitForPublishCount(connId, "power", 2, std::chrono::seconds(2)));
  const auto updates = state.GetPublishedUpdates(connId, "power");
  EXPECT_EQ(updates.back().agc_feedback().token(), "latest");
  EXPECT_EQ(port.Frames().size(), 4u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcControl), 1u);
}

// 验证：普通读已在途时只替换排队中的旧绝对值，同一路只会真正发送最新一笔控制。
TEST_F(AgcMqttLinkTest, SupersedesQueuedAbsoluteWriteBeforeItReachesMqtt) {
  CheckReplacedAbsoluteWrite();
}

// 验证：直连同口排队时新绝对值取代旧值，只允许最新写请求及其反馈占用串口。
TEST_F(AgcSerialLinkTest, SupersedesQueuedAbsoluteWriteBeforeItReachesSerialPort) {
  CheckReplacedAbsoluteWrite();
}

// 验证：区间读在发帧前失败，轮末不能用旧错误覆盖其后成功的回读，也不能漏报实际故障。
TEST(ModbusRtuLinkManagerTest, DeferredPollFailurePreservesNewerFeedbackQuality) {
  const auto replaced = ModbusRTULinkManagerTestPeer::ReplacedFailure;
  EXPECT_TRUE(replaced(0, 10, 11));
  EXPECT_FALSE(replaced(0, 10, 10));
  EXPECT_FALSE(replaced(0, 0, 0));
  EXPECT_TRUE(replaced(11, 10, 12));
  EXPECT_TRUE(replaced(11, 10, 11));
  EXPECT_FALSE(replaced(11, 10, 10));
}

// 验证：写后普通轮询先读到目标时，撤销还在排队的首读和后续补读。
TEST_F(AgcMqttLinkTest, OrdinaryPollAtTargetWithdrawsQueuedFirstRead) {
  using Scenario = ModbusRTULinkManagerTestPeer::PowerWindowCase;
  uint32_t id = 37;
  for (auto scenario : {Scenario::PollFirst, Scenario::PollFirstWithoutFollowUps}) {
    ModbusRTULinkManagerTestPeer::FeedPowerWindow(*mgr, id, scenario);
    const auto updates = state.GetPublishedUpdates(id, "power");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates.back().agc_feedback().token(), "latest");
    ++id;
  }
}

// 验证：仅在写后新采集且有效的有限窗口内跳过死区，落后的普通读不会覆盖新回读。
TEST_F(AgcMqttLinkTest, AccountsForFreshPollsWithoutReorderingOrBypassingDeadbandForever) {
  ModbusRTULinkManagerTestPeer::FeedPowerWindow(*mgr, 37);
  const auto updates = state.GetPublishedUpdates(37, "power");
  ASSERT_EQ(updates.size(), 6u);
  EXPECT_FALSE(updates.front().has_agc_feedback());
  EXPECT_EQ(updates.front().ts_ms(), 1009);
  for (size_t i = 1; i <= 4; ++i) {
    EXPECT_EQ(updates[i].agc_feedback().token(), "latest");
    EXPECT_EQ(updates[i].agc_feedback().write_grid().step_decimal(), "0.1");
    EXPECT_EQ(updates[i].ts_ms(), 1010 + static_cast<int64_t>(i));
    EXPECT_EQ(updates[i].value().decimal_value(), "50.00000000000000000000");
  }
  EXPECT_FALSE(updates.back().has_agc_feedback());
  EXPECT_EQ(updates.back().ts_ms(), 1016);
  EXPECT_EQ(updates.back().value().decimal_value(), "62.00000000000000000000");
}

// 验证：正常上送的功率爬坡不占用同值反馈次数，超过三笔变化后仍能确认稳定。
TEST_F(AgcMqttLinkTest, OrdinaryPowerChangesDoNotConsumeSameValueAllowance) {
  ModbusRTULinkManagerTestPeer::FeedPowerWindow(*mgr, 37, ModbusRTULinkManagerTestPeer::PowerWindowCase::Ramp);
  const auto updates = state.GetPublishedUpdates(37, "power");
  ASSERT_EQ(updates.size(), 7u);
  EXPECT_FALSE(updates.front().has_agc_feedback());
  for (size_t i = 1; i < updates.size(); ++i) {
    EXPECT_EQ(updates[i].agc_feedback().token(), "latest");
    EXPECT_EQ(updates[i].agc_feedback().write_grid().setpoint_decimal(), "50");
    EXPECT_EQ(updates[i].ts_ms(), 1010 + static_cast<int64_t>(i));
  }
  EXPECT_EQ(updates[5].value().decimal_value(), "90.00000000000000000000");
  EXPECT_EQ(updates[6].value().decimal_value(), updates[5].value().decimal_value());
}

template <class Fixture>
void AgcRtuLinkTest<Fixture>::CheckQueuedFeedbackWithdrawal() {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  ASSERT_TRUE(this->Configure("B", 8, MakeHoldingRegisterPoint("voltage", 10)).ok());
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  // 保持另一台设备的写阶段，避免把启动、停止线程的时间算进直连应答超时。
  auto otherTask = bus->beginAgcWrite();
  ASSERT_NE(otherTask, nullptr);
  auto start = std::async(std::launch::async, [&] { return mgr->StartLink("B"); });
  ASSERT_TRUE(WaitForResult(start));
  ASSERT_TRUE(start.get().ok());
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 0, 1));
  state.DeliverUpdate(Command("stopped", 45));
  port.Release();
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 1, 1));
  auto stopping = std::async(std::launch::async, [&] { return mgr->StopLink("A"); });
  ASSERT_TRUE(WaitForResult(stopping));
  EXPECT_TRUE(stopping.get().ok());
  EXPECT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 0, 1));
  const auto updates = state.GetPublishedUpdates(connId, "power");
  ASSERT_EQ(updates.size(), 2u);
  EXPECT_NE(updates.back().quality_flags() & DataCenterProto::QUALITY_FLAG_NOT_TOPICAL, 0u);
  EXPECT_FALSE(updates.back().has_agc_feedback());
  EXPECT_EQ(port.Frames().size(), 2u);
  ModbusRTUProto::LinkInfo other;
  ASSERT_TRUE(mgr->GetLink("B", &other).ok());
  otherTask.reset();
  port.ReleaseAll();
  ASSERT_TRUE(state.WaitForPublishCount(other.conn_id(), "voltage", 1, std::chrono::seconds(2)));
  ASSERT_EQ(port.Frames().size(), 3u);
  EXPECT_EQ(port.Frames().at(2)[0], 8);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcFeedback), 0u);
}

// 验证：停止连接时撤销排队的反馈，不能等另一台应答后补发或给停止品质附加反馈标识。
TEST_F(AgcMqttLinkTest, StopWithdrawsQueuedReadbackWithoutWaitingForAnotherDevice) {
  CheckQueuedFeedbackWithdrawal();
}

// 验证：直连反馈排队时停止连接无需等待其他设备应答，放行另一台后也不补发反馈读。
TEST_F(AgcSerialLinkTest, StopWithdrawsQueuedReadbackWithoutWaitingForAnotherDevice) {
  CheckQueuedFeedbackWithdrawal();
}

template <class Fixture>
void AgcRtuLinkTest<Fixture>::CheckManualWriteSupersedesFeedback(bool retryQueued) {
  ASSERT_NO_FATAL_FAILURE(StartPowerLink());
  if (retryQueued) port.TimeoutNext();
  state.DeliverUpdate(Command("first", 40));
  ASSERT_TRUE(port.WaitForCalls(2));
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  std::future<grpc::Status> otherWrite;
  if (retryQueued) {
    // B 占用串口，等 A 的旧重试实际进入优先队列后再提交手动命令。
    otherWrite = QueueOtherWrite(bus);
    ASSERT_TRUE(ReleaseOnFailure(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 1, 0, 0)));
    port.Release();
    ASSERT_TRUE(ReleaseOnFailure(port.WaitForCalls(3)));
    ASSERT_EQ(port.Frames().at(2)[0], 8);
    ASSERT_TRUE(ReleaseOnFailure(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 1, 0, 0)));
  }
  DataCenterProto::ExecuteCommandRequest manual;
  manual.mutable_dst()->set_conn_id(connId);
  manual.mutable_dst()->set_tag("setpoint");
  manual.mutable_value()->set_double_value(45);
  manual.set_quality(DataCenterProto::QUALITY_GOOD);
  DataCenterProto::ExecuteCommandResponse result;
  auto writing = std::async(std::launch::async, [&] { return mgr->ExecuteCommand(manual, &result); });
  ASSERT_TRUE(ReleaseOnFailure(ModbusRTU::ScheduledBusTestAccess::WaitForPriorityWaiters(*bus, 0, 0, 1)));
  const size_t manualIndex = retryQueued ? 3 : 2;
  port.Release();
  if (retryQueued) {
    ASSERT_TRUE(WaitForResult(otherWrite));
    EXPECT_TRUE(otherWrite.get().ok());
  }
  ASSERT_TRUE(ReleaseOnFailure(port.WaitForCalls(manualIndex + 1)));
  EXPECT_EQ(port.Frames().at(manualIndex)[5], 45);
  port.Release();
  ASSERT_TRUE(WaitForResult(writing));
  EXPECT_TRUE(writing.get().ok());
  EXPECT_EQ(result.status(), DataCenterProto::COMMAND_ACCEPTED);
  state.DeliverUpdate(MakeDeliveredUpdate(92, connId, "setpoint", 46));
  ASSERT_TRUE(port.WaitForCalls(manualIndex + 2));
  EXPECT_EQ(port.Frames().at(manualIndex + 1)[1], 6);
  EXPECT_EQ(port.Frames().at(manualIndex + 1)[5], 46);
  EXPECT_EQ(state.GetPublishCount(connId, "power"), 1u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcControl), retryQueued ? 2u : 1u);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::AgcFeedback), 0u);
}

// 验证：同一串口被其他站占用时，已排队的旧重试也必须让位于后到的同步手动写。
TEST_F(AgcMqttLinkTest, ManualWriteCancelsQueuedAgcRetryBeforeBusIsFree) {
  CheckManualWriteSupersedesFeedback(true);
}

// 验证：同步手动写若先于回读真正发送，不能把手动改变的功率关联到旧 AGC。
TEST_F(AgcMqttLinkTest, ManualWriteToSamePointInvalidatesPreviousAgcFeedback) {
  CheckManualWriteSupersedesFeedback();
}

// 验证：直连同步手动写覆盖同一设点后，不得再提交旧 AGC 的关联回读。
TEST_F(AgcSerialLinkTest, ManualWriteToSamePointInvalidatesPreviousAgcFeedback) {
  CheckManualWriteSupersedesFeedback();
}

class SharedMqttDrainTest : public SharedMqttLinkTest, public ::testing::WithParamInterface<bool> {};

template <class Port>
void SharedRtuLinkTest<Port>::CheckQueuedReadWithdrawal(bool remove) {
  ASSERT_TRUE(Configure("A", 7, MakeHoldingRegisterPoint("sample", 10)).ok());
  ASSERT_TRUE(Configure("B", 5, remove ? MakeHoldingRegisterPoint("block", 10)
                                       : MakeCoilPoint("coil", 10), remove).ok());
  ASSERT_TRUE(mgr->StartLink("A").ok());
  ASSERT_TRUE(port.WaitForCalls(1));
  auto bus = ModbusRTULinkManagerTestPeer::GetScheduledBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  auto start = std::async(std::launch::async, [&] { return mgr->StartLink("B"); });
  ASSERT_TRUE(WaitForResult(start));
  ASSERT_TRUE(start.get().ok());
  ASSERT_TRUE(ModbusRTULinkManagerTestPeer::SharesBus(*mgr, "A", "B"));
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForWaiters(*bus, 1, 0));

  auto stop = std::async(std::launch::async, [&] {
    return remove ? mgr->DeleteLink("B") : mgr->StopLink("B");
  });
  ASSERT_TRUE(WaitForResult(stop));
  ASSERT_TRUE(stop.get().ok());
  ASSERT_TRUE(ModbusRTU::ScheduledBusTestAccess::WaitForWaiters(*bus, 0, 0));
  ModbusRTUProto::LinkInfo info;
  if (remove) {
    EXPECT_EQ(mgr->GetLink("B", &info).error_code(), grpc::StatusCode::NOT_FOUND);
  } else {
    ASSERT_TRUE(mgr->GetLink("B", &info).ok());
    EXPECT_EQ(info.state(), ModbusRTUProto::LINK_STATE_STOPPED);
    EXPECT_TRUE(info.last_error().empty());
  }
  ASSERT_TRUE(mgr->GetLink("A", &info).ok());
  EXPECT_EQ(info.state(), ModbusRTUProto::LINK_STATE_RUNNING);
  ASSERT_EQ(port.Frames().size(), 1u);
  ASSERT_EQ(state.GetPublishCount(info.conn_id(), "sample"), 0u);
  port.ReleaseAll();
  ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), "sample", 1, std::chrono::seconds(2)));
  ASSERT_TRUE(mgr->StopLink("A").ok());
  const auto frames = port.Frames();
  ASSERT_EQ(frames.size(), 1u);
  ASSERT_FALSE(frames.front().empty());
  EXPECT_EQ(frames.front().front(), 7);
  EXPECT_EQ(ModbusRTU::ScheduledBusTestAccess::Submitted(*bus, ModbusRTU::BusPriority::Normal), 1u);
}

// 验证：共用串口时，另一连接可以启动轮询，停止或删除可撤销已排队的线圈读和显式块读。
TEST_P(SharedMqttDrainTest, StartsAndWithdrawsQueuedReadBeforeOtherResponse) {
  CheckQueuedReadWithdrawal(GetParam());
}

class SharedSerialDrainTest : public SharedSerialLinkTest, public ::testing::WithParamInterface<bool> {};

// 验证：直连首站仍等应答时，同口另一站可以启动和停止或删除，排队读被撤销且不会补发。
TEST_P(SharedSerialDrainTest, StartsAndWithdrawsQueuedReadBeforeOtherResponse) {
  CheckQueuedReadWithdrawal(GetParam());
}

INSTANTIATE_TEST_SUITE_P(StopAndDelete, SharedSerialDrainTest, ::testing::Bool());

// 验证：等待已发读返回时，同口另一连接仍可新增、启动连接轮询和删除，且不会抢占串口。
TEST_P(SharedMqttDrainTest, DrainsActivePollWithoutBlockingOtherLifecycle) {
  const bool remove = GetParam();
  ASSERT_TRUE(Configure("A", 7, MakeHoldingRegisterPoint("sample", 10)).ok());
  ASSERT_TRUE(mgr->StartLink("A").ok());
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  auto bus = ModbusRTULinkManagerTestPeer::GetMqttBus(*mgr, "A");
  ASSERT_NE(bus, nullptr);
  auto gate = ModbusRTULinkManagerTestPeer::GetCommandGate(*mgr, "A");
  auto draining = std::async(std::launch::async, [&] {
    return remove ? mgr->DeleteLink("A") : mgr->StopLink("A");
  });
  ASSERT_TRUE(ReleaseOnFailure(ModbusRTULinkManagerTestPeer::WaitForCommandGateClosed(gate)));
  auto changes = std::async(std::launch::async, [&] {
    ASSERT_TRUE(Configure("C", 3, MakeHoldingRegisterPoint("sample", 10)).ok());
    ASSERT_TRUE(mgr->StartLink("C").ok());
    ASSERT_TRUE(ModbusRTU::MqttBusTestAccess::WaitForWaiters(*bus, 1, 0));
    EXPECT_TRUE(mgr->DeleteLink("C").ok());
  });
  ASSERT_TRUE(WaitForResult(changes));
  changes.get();
  EXPECT_EQ(draining.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  mqtt.ReleaseAll();
  ASSERT_TRUE(WaitForResult(draining));
  EXPECT_TRUE(draining.get().ok());
  EXPECT_EQ(mqtt.Frames().size(), 1u);
}

// 验证：停止或删除会排空已发同步写，只保留当前名称，其他连接的配置增删在重载后仍生效。
TEST_P(SharedMqttDrainTest, DrainsIssuedWriteWithoutBlockingUnrelatedChanges) {
  const bool remove = GetParam();
  ASSERT_TRUE(Configure("A", 7, MakeWriteSingleRegisterPoint("setpoint", 10)).ok());
  ASSERT_TRUE(Configure("C", 3, MakeWriteSingleRegisterPoint("old", 10)).ok());
  ASSERT_TRUE(mgr->StartLink("A").ok());
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr->GetLink("A", &info).ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));
  auto gate = ModbusRTULinkManagerTestPeer::GetCommandGate(*mgr, "A");

  DataCenterProto::ExecuteCommandRequest command;
  command.mutable_dst()->set_conn_name("A");
  command.mutable_dst()->set_conn_id(info.conn_id());
  command.mutable_dst()->set_tag("setpoint");
  command.mutable_value()->set_double_value(42);
  command.set_quality(DataCenterProto::QUALITY_GOOD);
  DataCenterProto::ExecuteCommandResponse result;
  auto writing = std::async(std::launch::async, [&] { return mgr->ExecuteCommand(command, &result); });
  ASSERT_TRUE(ReleaseOnFailure(mqtt.WaitForCalls(1)));
  auto draining = std::async(std::launch::async, [&] {
    return remove ? mgr->DeleteLink("A") : mgr->StopLink("A");
  });
  ASSERT_TRUE(ReleaseOnFailure(ModbusRTULinkManagerTestPeer::WaitForCommandGateClosed(gate)));
  auto changes = std::async(std::launch::async, [&] {
    ModbusRTUProto::LinkInfo other;
    const auto busy = grpc::StatusCode::FAILED_PRECONDITION;
    EXPECT_EQ(mgr->StartLink("A").error_code(), busy);
    EXPECT_EQ(mgr->StopLink("A").error_code(), busy);
    EXPECT_EQ(mgr->DeleteLink("A").error_code(), busy);
    auto sameName = MakeMqttLinkReq("A", "RS485-1", 7);
    EXPECT_EQ(mgr->UpsertLink(sameName, &other).error_code(), busy);
    sameName.set_create_only(true);
    EXPECT_EQ(mgr->UpsertLink(sameName, &other).error_code(), busy);
    EXPECT_EQ(mgr->UpsertPointTable(Table("A", MakeWriteSingleRegisterPoint("replacement", 11))).error_code(), busy);
    EXPECT_EQ(mgr->RenameLink("A", "X", &other).error_code(), busy);
    EXPECT_EQ(mgr->RenameLink("C", "A", &other).error_code(), busy);
    DataCenterProto::ExecuteCommandResponse rejected;
    EXPECT_TRUE(mgr->ExecuteCommand(command, &rejected).ok());
    EXPECT_EQ(rejected.status(), DataCenterProto::COMMAND_TARGET_UNAVAILABLE);

    EXPECT_TRUE(mgr->DeleteLink("C").ok());
    EXPECT_TRUE(Configure("D", 4, MakeWriteSingleRegisterPoint("new", 10)).ok());
    EXPECT_TRUE(mgr->UpsertPointTable(Table("D", MakeWriteSingleRegisterPoint("saved", 11))).ok());
    EXPECT_TRUE(mgr->StartLink("D").ok());
  });
  ASSERT_TRUE(WaitForResult(changes));
  changes.get();
  EXPECT_EQ(draining.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  EXPECT_TRUE(state.HasConnection("ModbusRTU", "A"));
  mqtt.ReleaseAll();
  ASSERT_TRUE(WaitForResult(writing));
  ASSERT_TRUE(WaitForResult(draining));
  ASSERT_TRUE(writing.get().ok());
  EXPECT_EQ(result.status(), DataCenterProto::COMMAND_ACCEPTED);
  ASSERT_TRUE(draining.get().ok());
  EXPECT_EQ(state.GetSubscriptionCount(info.conn_id()), 0u);
  const auto frames = mqtt.Frames();
  ASSERT_EQ(frames.size(), 1u);
  ASSERT_GE(frames.front().size(), 2u);
  EXPECT_EQ(frames.front()[1], 0x06);
  if (remove) {
    EXPECT_EQ(mgr->GetLink("A", &info).error_code(), grpc::StatusCode::NOT_FOUND);
  } else {
    ASSERT_TRUE(mgr->GetLink("A", &info).ok());
    EXPECT_EQ(info.state(), ModbusRTUProto::LINK_STATE_STOPPED);
    EXPECT_TRUE(mgr->StartLink("A").ok());
  }

  Reload();
  EXPECT_EQ(mgr->GetLink("C", &info).error_code(), grpc::StatusCode::NOT_FOUND);
  EXPECT_EQ(mgr->GetLink("A", &info).ok(), !remove);
  ModbusRTUProto::PointTable table;
  ASSERT_TRUE(mgr->GetPointTable("D", &table).ok());
  ASSERT_EQ(table.points_size(), 1);
  EXPECT_EQ(table.points(0).tag(), "saved");
  EXPECT_EQ(table.points(0).address(), 11u);
}

INSTANTIATE_TEST_SUITE_P(StopAndDelete, SharedMqttDrainTest, ::testing::Bool());

// 验证：删除时只排空已发订阅写，丢弃尚未取出的命令；删除失败不遗留占用，允许重试和同名重建。
TEST_F(SharedMqttLinkTest, FailedDeleteDrainsSubscriptionAndReleasesNameForRetry) {
  ASSERT_TRUE(Configure("A", 7, MakeWriteSingleRegisterPoint("setpoint", 10)).ok());
  ASSERT_TRUE(mgr->StartLink("A").ok());
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr->GetLink("A", &info).ok());
  const auto original = info.conn_id();
  ASSERT_TRUE(WaitForSubscriptionCount(state, original, 1));
  // 收到写线程停止信号时，待执行的命令队列应已被清空。
  std::promise<void> stopRequested;
  auto writerStopping = stopRequested.get_future();
  std::stop_callback notify(ModbusRTULinkManagerTestPeer::CommandWriterToken(*mgr, "A"),
                            [&] { stopRequested.set_value(); });
  state.DeliverUpdate(MakeDeliveredUpdate(99, original, "setpoint", 1));
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  state.DeliverUpdate(MakeDeliveredUpdate(99, original, "setpoint", 2));
  state.DeliverUpdate(MakeDeliveredUpdate(99, original, "setpoint", 3));
  ASSERT_TRUE(WaitForReplacedCommandCount(*mgr, "A", 1));

  state.FailDeleteForConnName("A");
  auto deleting = std::async(std::launch::async, [&] { return mgr->DeleteLink("A"); });
  ASSERT_TRUE(WaitForResult(writerStopping));
  EXPECT_EQ(deleting.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  mqtt.ReleaseAll();
  ASSERT_TRUE(WaitForResult(deleting));
  EXPECT_EQ(deleting.get().error_code(), grpc::StatusCode::INTERNAL);
  EXPECT_EQ(state.GetSubscriptionCount(original), 0u);
  EXPECT_EQ(mqtt.Frames().size(), 1u);
  ASSERT_TRUE(mgr->GetLink("A", &info).ok());
  ASSERT_EQ(info.state(), ModbusRTUProto::LINK_STATE_PENDING_DELETE);
  EXPECT_TRUE(state.HasConnection("ModbusRTU", "A"));
  state.AllowDeleteForConnName("A");
  ASSERT_TRUE(mgr->DeleteLink("A").ok());
  EXPECT_FALSE(state.HasConnection("ModbusRTU", "A"));
  ASSERT_TRUE(Configure("A", 5, MakeWriteSingleRegisterPoint("fresh", 11)).ok());
  ASSERT_TRUE(mgr->GetLink("A", &info).ok());
  EXPECT_NE(info.conn_id(), original);
  EXPECT_TRUE(mgr->StartLink("A").ok());
}

// 验证：模块退出时先通知所有连接，不能先等首条在途读返回，再通知同口排队的连接。
TEST_F(SharedMqttLinkTest, ShutdownWithdrawsAllQueuedReadsBeforeJoiningActivePoll) {
  ASSERT_TRUE(Configure("A", 7, MakeHoldingRegisterPoint("sample", 10)).ok());
  ASSERT_TRUE(Configure("B", 5, MakeHoldingRegisterPoint("sample", 10)).ok());
  // 让顺序清理时首先遍历到的连接占用总线，避免哈希表顺序恰好掩盖逐条停止的缺陷。
  const auto first = ModbusRTULinkManagerTestPeer::FirstLinkName(*mgr);
  ASSERT_FALSE(first.empty());
  const auto second = first == "A" ? "B" : "A";
  ASSERT_TRUE(mgr->StartLink(first).ok());
  ASSERT_TRUE(mqtt.WaitForCalls(1));
  ASSERT_TRUE(mgr->StartLink(second).ok());
  auto bus = ModbusRTULinkManagerTestPeer::GetMqttBus(*mgr, first);
  ASSERT_NE(bus, nullptr);
  ASSERT_TRUE(ModbusRTU::MqttBusTestAccess::WaitForWaiters(*bus, 1, 0));
  auto activeGate = ModbusRTULinkManagerTestPeer::GetCommandGate(*mgr, first);
  auto queuedGate = ModbusRTULinkManagerTestPeer::GetCommandGate(*mgr, second);
  auto shutdown = std::async(std::launch::async, [&] { mgr.reset(); });
  ASSERT_TRUE(ReleaseOnFailure(ModbusRTULinkManagerTestPeer::WaitForCommandGateClosed(activeGate)));
  ASSERT_TRUE(ReleaseOnFailure(ModbusRTULinkManagerTestPeer::WaitForCommandGateClosed(queuedGate)));
  ASSERT_TRUE(ReleaseOnFailure(ModbusRTU::MqttBusTestAccess::WaitForWaiters(*bus, 0, 0)));
  EXPECT_EQ(shutdown.wait_for(std::chrono::seconds(0)), std::future_status::timeout);
  mqtt.ReleaseAll();
  ASSERT_TRUE(WaitForResult(shutdown));
  shutdown.get();
  EXPECT_EQ(mqtt.Frames().size(), 1u);
}

// 验证：模块收到退出请求后，即使连接已具备启动条件，也不能再启动连接轮询。
TEST_F(SharedMqttLinkTest, RejectsStartAfterModuleStopRequested) {
  ASSERT_TRUE(Configure("A", 7, MakeHoldingRegisterPoint("sample", 10)).ok());
  mgr->RequestStop();
  EXPECT_EQ(mgr->StartLink("A").error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_TRUE(mqtt.Frames().empty());
}
}  // 命名空间结束

// 验证：UpsertPointTable 成功后链路保持 STOPPED，需显式调用 StartLink 才启动链路功能。
TEST(ModbusRtuLinkManagerTest, UpsertPointTableKeepsStoppedUntilExplicitStart) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-start-explicit", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-start-explicit");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("reg-a", 1);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  ModbusRTUProto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-start-explicit", &got).ok());
  EXPECT_EQ(got.state(), ModbusRTUProto::LINK_STATE_STOPPED);
  EXPECT_TRUE(got.last_error().empty());

  ASSERT_TRUE(mgr.StartLink("conn-start-explicit").ok());
  ASSERT_TRUE(mgr.GetLink("conn-start-explicit", &got).ok());
  EXPECT_EQ(got.state(), ModbusRTUProto::LINK_STATE_RUNNING);
  EXPECT_TRUE(got.last_error().empty());

  ASSERT_TRUE(mgr.StopLink("conn-start-explicit").ok());
}

// 验证：生效点表直接提供整数档位，失败保存不污染旧版本，换点、改名和删除及时撤回旧绑定。
TEST(ModbusRtuLinkManagerTest, ExposesOnlyCommittedIntegerWritePointsBeforeFirstCommand) {
  using namespace mskdsp::agc;
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("grid", "/dev/ttyUSB0", 1), &info).ok());
  const auto id = info.conn_id();
  WriteRouteSource routes;
  auto bind = [&](const std::string& name) {
    routes.Replace({{10, "设点", id, name, "set"}}, {{10, "量测", id, name, "power"}});
  };
  bind("grid");
  const auto resolve = [] { return ResolveWritePoints(10, {{"设点", "量测"}}); };
  EXPECT_FALSE(resolve());
  ModbusRTUProto::UpsertPointTableRequest request;
  request.set_conn_name("grid");
  request.set_replace(true);
  *request.add_points() = MakeHoldingRegisterPoint("power", 13);
  *request.add_points() = MakeWriteSingleRegisterPoint("set", 21);
  request.mutable_points(1)->set_scale_decimal("0.66");
  ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
  const auto first = resolve();
  ASSERT_TRUE(first);
  ASSERT_EQ(first->points.size(), 1u);
  EXPECT_EQ(first->points.front().stepKw.ToString(), "0.66");
  EXPECT_EQ(first->points.front().minCode, 0);
  EXPECT_EQ(first->points.front().maxCode, 65535);
  request.set_expected_revision(1);
  *request.mutable_points(1) = MakeWriteMultipleRegistersPoint("set", 21);
  request.mutable_points(1)->set_type(ModbusRTUProto::DATA_TYPE_INT32);
  request.mutable_points(1)->set_scale_decimal("0.125");
  request.mutable_points(1)->set_offset_decimal("-1.5");
  EXPECT_EQ(mgr.UpsertPointTable(request).error_code(), grpc::StatusCode::ABORTED);
  EXPECT_TRUE(WritePointsCurrent(first->revision));
  request.clear_expected_revision();
  ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
  EXPECT_FALSE(WritePointsCurrent(first->revision));
  const auto wide = resolve();
  ASSERT_TRUE(wide);
  EXPECT_EQ(wide->points.front().stepKw.ToString(), "0.125");
  EXPECT_EQ(wide->points.front().offsetKw.ToString(), "-1.5");
  EXPECT_EQ(wide->points.front().minCode, -2147483648LL);
  EXPECT_EQ(wide->points.front().maxCode, 2147483647);
  *request.mutable_points(1) = MakeWriteSingleRegisterBoolPoint("set", 21);
  ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
  EXPECT_FALSE(resolve());
  *request.mutable_points(1) = MakeWriteSingleRegisterPoint("set", 21);
  ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
  ASSERT_TRUE(mgr.RenameLink("grid", "renamed", &info).ok());
  EXPECT_FALSE(resolve());
  bind("renamed");
  ASSERT_TRUE(resolve());
  ASSERT_TRUE(mgr.DeleteLink("renamed").ok());
  EXPECT_FALSE(resolve());
}

// 验证：停止态且点表已就绪的链路执行 UpsertLink 更新后，仍保持 STOPPED。
TEST(ModbusRtuLinkManagerTest, UpsertLinkUpdateKeepsStoppedWhenPointTableReady) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo created;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-update-ready", pty.slavePath().c_str(), 1), &created).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-update-ready");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("reg-a", 1);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StopLink("conn-update-ready").ok());

  auto updateReq = MakeMinimalLinkReq("conn-update-ready", pty.slavePath().c_str(), 1);
  updateReq.mutable_config()->set_poll_interval_ms(2000);
  ModbusRTUProto::LinkInfo updated;
  ASSERT_TRUE(mgr.UpsertLink(updateReq, &updated).ok());
  EXPECT_EQ(updated.config().poll_interval_ms(), 2000u);

  ModbusRTUProto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-update-ready", &got).ok());
  EXPECT_EQ(got.state(), ModbusRTUProto::LINK_STATE_STOPPED);
  EXPECT_TRUE(got.last_error().empty());
}

// 验证：UpdateConfig 成功后不会自动启动已具备运行条件的停止态链路。
TEST(ModbusRtuLinkManagerTest, UpdateConfigKeepsStoppedWhenReadyLinkExists) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-update-config", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-update-config");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("reg-a", 1);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StopLink("conn-update-config").ok());

  auto req = MakeMqttUpdateRequest("127.0.0.1", 1883, "modbus-rtu-test");
  ModbusRTUProto::UpdateConfigResponse resp;
  ASSERT_TRUE(mgr.UpdateConfig(req, &resp).ok());
  EXPECT_TRUE(resp.ok());

  ModbusRTUProto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-update-config", &got).ok());
  EXPECT_EQ(got.state(), ModbusRTUProto::LINK_STATE_STOPPED);
  EXPECT_TRUE(got.last_error().empty());
}

// 验证：首个串口写阻塞期间，同一写点连续到达的新命令只执行最新值。
TEST(ModbusRtuLinkManagerTest, DataCenterCommandSubscriptionUsesLatestValueWhileWriteBlocked) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-latest-command", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-latest-command");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("active-power-setpoint", 1);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-latest-command").ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "active-power-setpoint", 100.0));

  std::vector<uint8_t> firstFrame;
  ASSERT_TRUE(pty.readExact(&firstFrame, 8, 3000));
  ASSERT_EQ(firstFrame.size(), 8u);
  EXPECT_EQ(firstFrame[1], 0x06);
  EXPECT_EQ(firstFrame[4], 0x00);
  EXPECT_EQ(firstFrame[5], 0x64);

  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "active-power-setpoint", 101.0));
  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "active-power-setpoint", 102.0));
  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "active-power-setpoint", 1124.0));
  ASSERT_TRUE(WaitForReplacedCommandCount(mgr, "conn-latest-command", 2));
  ASSERT_TRUE(pty.writeAll(firstFrame));

  std::vector<uint8_t> latestFrame;
  ASSERT_TRUE(pty.readExact(&latestFrame, 8, 3000));
  ASSERT_EQ(latestFrame.size(), 8u);
  EXPECT_EQ(latestFrame[1], 0x06);
  EXPECT_EQ(latestFrame[4], 0x04);
  EXPECT_EQ(latestFrame[5], 0x64);
  ASSERT_TRUE(pty.writeAll(latestFrame));

  EXPECT_EQ(DrainAndEchoWriteFrames(pty, 1, 100), 0u);
  ASSERT_TRUE(mgr.StopLink("conn-latest-command").ok());
}

// 验证：首个串口写阻塞期间，不同写点分别保留最新值，并按首次待执行顺序公平写出。
TEST(ModbusRtuLinkManagerTest, DataCenterCommandSubscriptionKeepsLatestValuePerTagWhileWriteBlocked) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-latest-per-tag", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-latest-per-tag");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("setpoint-a", 1);
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("setpoint-b", 2);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-latest-per-tag").ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "setpoint-a", 10.0));

  std::vector<uint8_t> blockedFrame;
  ASSERT_TRUE(pty.readExact(&blockedFrame, 8, 3000));
  ASSERT_EQ(blockedFrame.size(), 8u);
  EXPECT_EQ(blockedFrame[2], 0x00);
  EXPECT_EQ(blockedFrame[3], 0x01);
  EXPECT_EQ(blockedFrame[4], 0x00);
  EXPECT_EQ(blockedFrame[5], 0x0A);

  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "setpoint-a", 11.0));
  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "setpoint-b", 20.0));
  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "setpoint-a", 12.0));
  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "setpoint-b", 21.0));
  ASSERT_TRUE(WaitForReplacedCommandCount(mgr, "conn-latest-per-tag", 2));
  ASSERT_TRUE(pty.writeAll(blockedFrame));

  std::vector<uint8_t> latestAFrame;
  ASSERT_TRUE(pty.readExact(&latestAFrame, 8, 3000));
  ASSERT_EQ(latestAFrame.size(), 8u);
  EXPECT_EQ(latestAFrame[2], 0x00);
  EXPECT_EQ(latestAFrame[3], 0x01);
  EXPECT_EQ(latestAFrame[4], 0x00);
  EXPECT_EQ(latestAFrame[5], 0x0C);
  ASSERT_TRUE(pty.writeAll(latestAFrame));

  std::vector<uint8_t> latestBFrame;
  ASSERT_TRUE(pty.readExact(&latestBFrame, 8, 3000));
  ASSERT_EQ(latestBFrame.size(), 8u);
  EXPECT_EQ(latestBFrame[2], 0x00);
  EXPECT_EQ(latestBFrame[3], 0x02);
  EXPECT_EQ(latestBFrame[4], 0x00);
  EXPECT_EQ(latestBFrame[5], 0x15);
  ASSERT_TRUE(pty.writeAll(latestBFrame));

  EXPECT_EQ(DrainAndEchoWriteFrames(pty, 1, 100), 0u);
  ASSERT_TRUE(mgr.StopLink("conn-latest-per-tag").ok());
}

// 验证：显式关闭当前 DataCenter 命令订阅后会自动重连，断流期间的新设点仍可写入串口。
TEST(ModbusRtuLinkManagerTest, DataCenterCommandSubscriptionReconnectsAfterStreamEnds) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-command-reconnect", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-command-reconnect");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("active-power-setpoint", 1);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-command-reconnect").ok());
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));
  // 仅关闭现有订阅队列，保持连接和最新值缓存可用于重连，不依赖空闲超时制造断流。
  state.CloseSubscriptions(info.conn_id());
  state.DeliverUpdate(MakeDeliveredUpdate(99, info.conn_id(), "active-power-setpoint", 1124.0));
  ASSERT_TRUE(WaitForSubscriptionCreateCount(state, info.conn_id(), 2));
  ASSERT_TRUE(WaitForSubscriptionCount(state, info.conn_id(), 1));

  std::vector<uint8_t> frame;
  ASSERT_TRUE(pty.readExact(&frame, 8, 3000));
  ASSERT_EQ(frame.size(), 8u);
  EXPECT_EQ(frame[1], 0x06);
  EXPECT_EQ(frame[4], 0x04);
  EXPECT_EQ(frame[5], 0x64);
  ASSERT_TRUE(pty.writeAll(frame));

  ASSERT_TRUE(mgr.StopLink("conn-command-reconnect").ok());
}

// 验证：同步命令会按目的连接与写点发送 0x10 报文，并在收到合法从站响应后返回已接受。
TEST(ModbusRtuLinkManagerTest, ExecuteCommandWritesMultipleRegistersAndReturnsAccepted) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-command", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-command");
  *ptReq.add_points() = MakeWriteMultipleRegistersPoint("active-power-setpoint", 100);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-command").ok());
  ModbusRTULinkManagerTestPeer::SetError(
      mgr,
      "conn-command",
      "写寄存器等待响应超时",
      ModbusRTULinkManagerTestPeer::LastErrorSource::kCommand);

  std::vector<uint8_t> requestFrame;
  bool responseWritten = false;
  std::jthread responder([&]() {
    if (!pty.readExact(&requestFrame, 11, 3000)) {
      return;
    }
    std::vector<uint8_t> responseFrame(requestFrame.begin(), requestFrame.begin() + 6);
    ModbusRTU::SerialBus::appendCrc(&responseFrame);
    responseWritten = pty.writeAll(responseFrame);
  });

  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_src()->set_conn_id(99);
  request.mutable_src()->set_tag("iec104-setpoint");
  request.mutable_dst()->set_conn_id(info.conn_id());
  request.mutable_dst()->set_module_name("ModbusRTU");
  request.mutable_dst()->set_conn_name("conn-command");
  request.mutable_dst()->set_tag("active-power-setpoint");
  request.mutable_value()->set_double_value(10.0);
  request.set_quality(DataCenterProto::QUALITY_GOOD);

  DataCenterProto::ExecuteCommandResponse response;
  auto status = mgr.ExecuteCommand(request, &response);
  responder.join();

  EXPECT_TRUE(status.ok()) << status.error_message();
  EXPECT_TRUE(responseWritten);
  ASSERT_EQ(requestFrame.size(), 11u);
  EXPECT_EQ(requestFrame[0], 0x01);
  EXPECT_EQ(requestFrame[1], 0x10);
  EXPECT_EQ(requestFrame[2], 0x00);
  EXPECT_EQ(requestFrame[3], 0x64);
  EXPECT_EQ(requestFrame[4], 0x00);
  EXPECT_EQ(requestFrame[5], 0x01);
  EXPECT_EQ(requestFrame[6], 0x02);
  EXPECT_EQ(requestFrame[7], 0x00);
  EXPECT_EQ(requestFrame[8], 0x0A);
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(response.dst().conn_id(), info.conn_id());
  EXPECT_DOUBLE_EQ(response.requested_value(), 10.0);
  EXPECT_DOUBLE_EQ(response.accepted_value(), 10.0);
  ModbusRTUProto::LinkInfo recovered;
  ASSERT_TRUE(mgr.GetLink("conn-command", &recovered).ok());
  EXPECT_TRUE(recovered.last_error().empty());

  ASSERT_TRUE(mgr.StopLink("conn-command").ok());
}

// 验证：十进制命令经精确反向换算后，在 1.5 寄存器边界按半数远离零量化为 2。
TEST(ModbusRtuLinkManagerTest, DecimalCommandRoundsRegisterTieAwayFromZero) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(
      MakeMinimalLinkReq("conn-decimal-command", pty.slavePath().c_str(), 1),
      &info).ok());

  ModbusRTUProto::UpsertPointTableRequest pointRequest;
  pointRequest.set_conn_name("conn-decimal-command");
  auto point = MakeWriteMultipleRegistersPoint("decimal-setpoint", 100);
  point.set_scale_decimal("0.2");
  *pointRequest.add_points() = point;
  pointRequest.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(pointRequest).ok());
  ASSERT_TRUE(mgr.StartLink("conn-decimal-command").ok());

  std::vector<uint8_t> requestFrame;
  bool responseWritten = false;
  std::jthread responder([&]() {
    if (!pty.readExact(&requestFrame, 11, 3000)) {
      return;
    }
    std::vector<uint8_t> responseFrame(requestFrame.begin(),
                                       requestFrame.begin() + 6);
    ModbusRTU::SerialBus::appendCrc(&responseFrame);
    responseWritten = pty.writeAll(responseFrame);
  });

  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_id(info.conn_id());
  request.mutable_dst()->set_module_name("ModbusRTU");
  request.mutable_dst()->set_conn_name("conn-decimal-command");
  request.mutable_dst()->set_tag("decimal-setpoint");
  request.mutable_value()->set_decimal_value("0.3");

  DataCenterProto::ExecuteCommandResponse response;
  const auto status = mgr.ExecuteCommand(request, &response);
  responder.join();

  EXPECT_TRUE(status.ok()) << status.error_message();
  EXPECT_TRUE(responseWritten);
  ASSERT_EQ(requestFrame.size(), 11u);
  EXPECT_EQ(requestFrame[7], 0x00);
  EXPECT_EQ(requestFrame[8], 0x02);
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_ACCEPTED);
  EXPECT_EQ(response.requested_value_decimal(),
            "0.30000000000000000000");
  EXPECT_EQ(response.accepted_value_decimal(),
            "0.30000000000000000000");

  ASSERT_TRUE(mgr.StopLink("conn-decimal-command").ok());
}

// 验证：采集值按精确 scale/offset 换算，并在等于精确死区的边界连续上报 Decimal20。
TEST(ModbusRtuLinkManagerTest, PollingReportsExactDecimalAtDeadbandBoundary) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto linkRequest = MakeMinimalLinkReq(
      "conn-decimal-poll", pty.slavePath().c_str(), 1);
  linkRequest.mutable_config()->set_poll_interval_ms(5);
  linkRequest.mutable_config()->mutable_serial()->set_read_timeout_ms(100);
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(linkRequest, &info).ok());

  ModbusRTUProto::UpsertPointTableRequest pointRequest;
  pointRequest.set_conn_name("conn-decimal-poll");
  auto point = MakeHoldingRegisterPoint("decimal-measurement", 10);
  point.set_scale_decimal("0.2");
  point.set_offset_decimal("0.1");
  point.set_deadband_decimal("0.2");
  *pointRequest.add_points() = point;
  pointRequest.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(pointRequest).ok());
  ASSERT_TRUE(mgr.StartLink("conn-decimal-poll").ok());

  std::jthread responder([&](std::stop_token stopToken) {
    size_t responseCount = 0;
    while (!stopToken.stop_requested()) {
      std::vector<uint8_t> requestFrame;
      if (!pty.readExact(&requestFrame, 8, 500)) {
        return;
      }
      const uint16_t raw = responseCount == 0 ? 1u : 2u;
      std::vector<uint8_t> responseFrame{
          1, 3, 2, static_cast<uint8_t>(raw >> 8),
          static_cast<uint8_t>(raw & 0xFF)};
      ModbusRTU::SerialBus::appendCrc(&responseFrame);
      if (!pty.writeAll(responseFrame)) {
        return;
      }
      ++responseCount;
    }
  });

  ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(),
                                        "decimal-measurement",
                                        2,
                                        std::chrono::seconds(2)));
  const auto updates = state.GetPublishedUpdates(info.conn_id(),
                                                  "decimal-measurement");
  ASSERT_GE(updates.size(), 2u);
  ASSERT_TRUE(updates[0].value().has_decimal_value());
  ASSERT_TRUE(updates[1].value().has_decimal_value());
  EXPECT_EQ(updates[0].value().decimal_value(),
            "0.30000000000000000000");
  EXPECT_EQ(updates[1].value().decimal_value(),
            "0.50000000000000000000");

  ASSERT_TRUE(mgr.StopLink("conn-decimal-poll").ok());
  responder.request_stop();
}


// 验证：两种抄读方式均保留最近采样值与时间，坏品质重试及同值恢复绕过死区。
TEST(ModbusRtuLinkManagerTest, PollingQualityRetainsSampleAndRecoversAtSameValue) {
  for (const auto mode : {ModbusRTUProto::READ_PLAN_MODE_POINT,
                          ModbusRTUProto::READ_PLAN_MODE_EXPLICIT}) {
    SCOPED_TRACE(mode);
    ScopedPseudoTty pty;
    ASSERT_TRUE(pty.ok()) << pty.error();
    FakeDataCenterState state;
    LinkManagerTestEnv env;
    env.mgr.setDataCenterStub(MakeStub(&state));
    auto request = MakeMinimalLinkReq("quality", pty.slavePath().c_str(), 1);
    auto* config = request.mutable_config();
    config->set_poll_interval_ms(5);
    config->mutable_serial()->set_read_timeout_ms(100);
    auto* plan = config->mutable_read_plan();
    plan->set_mode(mode);
    if (mode == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT) {
      auto* block = plan->add_blocks();
      block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
      block->set_start(10);
      block->set_quantity(1);
    }
    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(env.mgr.UpsertLink(request, &info).ok());
    ModbusRTUProto::UpsertPointTableRequest points;
    points.set_conn_name("quality");
    points.set_replace(true);
    *points.add_points() = MakeHoldingRegisterPoint("sample", 10);
    points.mutable_points(0)->set_deadband(10);
    ASSERT_TRUE(env.mgr.UpsertPointTable(points).ok());
    ASSERT_TRUE(env.mgr.StartLink("quality").ok());

    std::vector<uint8_t> frame;
    const auto read = [&] { return pty.readExact(&frame, 8, 1000); };
    const auto respond = [&](std::vector<uint8_t> response) {
      ModbusRTU::SerialBus::appendCrc(&response);
      return pty.writeAll(response);
    };
    const auto connId = info.conn_id();
    const auto wait = [&](size_t count) {
      return state.WaitForPublishCount(connId, "sample", count, std::chrono::seconds(2));
    };
    ASSERT_TRUE(read());  // 首次请求超时，下一请求开始前没有占位值。
    ASSERT_TRUE(read());
    EXPECT_EQ(state.GetPublishCount(connId, "sample"), 0u);
    ASSERT_TRUE(respond({1, 3, 2, 0, 100}));
    ASSERT_TRUE(wait(1));

    ASSERT_TRUE(read());
    ASSERT_TRUE(respond({1, 3, 2, 0, 101}));  // 死区内仍应更新最近成功样本。
    ASSERT_TRUE(read());
    state.FailPublishForTag("sample");  // 首次坏品质发布失败。
    ASSERT_TRUE(read());
    EXPECT_GE(state.GetFailedPublishCount(connId, "sample"), 1u);
    state.AllowPublishForTag("sample");  // 本次也超时，应该重试 NT。
    ASSERT_TRUE(wait(2));

    ASSERT_TRUE(read());
    ASSERT_TRUE(respond({1, 0x83, 2}));
    ASSERT_TRUE(wait(3));
    ASSERT_TRUE(read());
    ASSERT_TRUE(respond({1, 3, 2, 0, 100}));
    ASSERT_TRUE(wait(4));
    ASSERT_TRUE(read());
    std::vector<uint8_t> corruptException{1, 0x83, 2};
    ModbusRTU::SerialBus::appendCrc(&corruptException);
    corruptException.back() ^= 0x01;
    ASSERT_TRUE(pty.writeAll(corruptException));
    ASSERT_TRUE(wait(5));
    ASSERT_TRUE(read());
    ASSERT_TRUE(respond({1, 0x83, 2}));
    ASSERT_TRUE(wait(6));
    ASSERT_TRUE(env.mgr.StopLink("quality").ok());

    const auto updates = state.GetPublishedUpdates(connId, "sample");
    ASSERT_EQ(updates.size(), 6u);  // 停止仍为 IV|NT，无重复发布。
    const std::vector<uint32_t> expected{0, 0x40, 0xC0, 0, 0x40, 0xC0};
    for (size_t index = 0; index < expected.size(); ++index) {
      ASSERT_TRUE(updates[index].has_quality_flags());
      EXPECT_EQ(updates[index].quality_flags(), expected[index]);
      EXPECT_GT(updates[index].ts_ms(), 0);
    }
    EXPECT_EQ(updates[0].value().decimal_value(), "100.00000000000000000000");
    EXPECT_EQ(updates[1].value().decimal_value(), "101.00000000000000000000");
    EXPECT_EQ(updates[2].value().decimal_value(), updates[1].value().decimal_value());
    EXPECT_EQ(updates[2].ts_ms(), updates[1].ts_ms());
    EXPECT_GE(updates[1].ts_ms(), updates[0].ts_ms());
    EXPECT_EQ(updates[3].value().decimal_value(), updates[0].value().decimal_value());
    EXPECT_EQ(updates[4].ts_ms(), updates[3].ts_ms());
    EXPECT_EQ(updates[5].ts_ms(), updates[3].ts_ms());
  }
}

// 验证：两种抄读方式在第三个失败轮触发告警，部分采样恢复，主动停止按已停止结束。
TEST(ModbusRtuLinkManagerTest, AcquisitionAlarmFollowsCompletedRoundsInBothReadModes) {
  const auto service = std::static_pointer_cast<AlarmProto::AlarmService::Service>(mskdsp::alarm::MakeService());
  for (const auto mode : {ModbusRTUProto::READ_PLAN_MODE_POINT,
                          ModbusRTUProto::READ_PLAN_MODE_EXPLICIT}) {
    SCOPED_TRACE(mode);
    ScopedPseudoTty pty;
    ASSERT_TRUE(pty.ok()) << pty.error();
    FakeDataCenterState state;
    LinkManagerTestEnv env;
    auto& mgr = env.mgr;
    mgr.setDataCenterStub(MakeStub(&state));
    const auto connName = "acquisition-alarm-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    auto request = MakeMinimalLinkReq(connName.c_str(), pty.slavePath().c_str(), 1);
    auto* config = request.mutable_config();
    config->set_poll_interval_ms(5);
    auto* plan = config->mutable_read_plan();
    plan->set_mode(mode);
    if (mode == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT) {
      for (const auto address : {10, 11}) {
        auto* block = plan->add_blocks();
        block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
        block->set_start(address);
        block->set_quantity(1);
      }
    }
    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(request, &info).ok());
    ModbusRTUProto::UpsertPointTableRequest points;
    points.set_conn_name(connName);
    points.set_replace(true);
    *points.add_points() = MakeHoldingRegisterPoint("first", 10);
    *points.add_points() = MakeHoldingRegisterPoint("second", 11);
    ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
    ASSERT_TRUE(mgr.StartLink(connName).ok());

    const auto pollRound = [&](bool allowSample) {
      size_t previousHeartbeats = 0;
      for (int index = 0; index < 2; ++index) {
        std::vector<uint8_t> frame;
        if (!pty.readExact(&frame, 8, 1000)) return false;
        if (index == 0) previousHeartbeats = state.GetPublishCount(info.conn_id(), "__communication_state");
        auto response = allowSample && frame[3] == 10 ? std::vector<uint8_t>{1, 3, 2, 0, 42}
                                                     : std::vector<uint8_t>{1, 0x83, 2};
        ModbusRTU::SerialBus::appendCrc(&response);
        if (!pty.writeAll(response)) return false;
      }
      return state.WaitForPublishCount(info.conn_id(), "__communication_state", previousHeartbeats + 1,
                                       std::chrono::seconds(2));
    };
    const auto loadAlarms = [&](bool activeOnly) {
      AlarmProto::ListAlarmsRequest query;
      query.set_module("ModbusRTU");
      query.set_active_only(activeOnly);
      AlarmProto::ListAlarmsResponse page;
      const auto status = service->ListAlarms(nullptr, &query, &page);
      EXPECT_TRUE(status.ok()) << status.error_message();
      std::vector<AlarmProto::AlarmRecord> alarms;
      for (const auto& alarm : page.alarms()) {
        if (alarm.connection() == connName) alarms.push_back(alarm);
      }
      return alarms;
    };

    ASSERT_TRUE(pollRound(false));
    ASSERT_TRUE(pollRound(false));
    EXPECT_TRUE(loadAlarms(false).empty());
    ASSERT_TRUE(pollRound(true));
    ASSERT_TRUE(pollRound(false));
    ASSERT_TRUE(pollRound(false));
    EXPECT_TRUE(loadAlarms(false).empty());
    ASSERT_TRUE(pollRound(false));
    auto alarms = loadAlarms(true);
    ASSERT_EQ(alarms.size(), 1u);
    EXPECT_EQ(alarms.front().kind(), AlarmProto::ALARM_KIND_RTU_ACQUISITION);
    EXPECT_EQ(alarms.front().occurrences(), 3u);
    const auto firstId = alarms.front().id();

    ASSERT_TRUE(pollRound(false));
    alarms = loadAlarms(true);
    ASSERT_EQ(alarms.size(), 1u);
    EXPECT_EQ(alarms.front().id(), firstId);
    EXPECT_EQ(alarms.front().occurrences(), 4u);
    ASSERT_TRUE(pollRound(true));
    EXPECT_TRUE(loadAlarms(true).empty());

    ASSERT_TRUE(pollRound(false));
    ASSERT_TRUE(pollRound(false));
    ASSERT_TRUE(pollRound(false));
    ASSERT_TRUE(mgr.StopLink(connName).ok());
    alarms = loadAlarms(false);
    ASSERT_EQ(alarms.size(), 2u);
    EXPECT_EQ(alarms[0].occurrences(), 3u);
    EXPECT_EQ(alarms[0].end_reason(), AlarmProto::ALARM_END_REASON_STOPPED);
    EXPECT_EQ(alarms[1].id(), firstId);
    EXPECT_EQ(alarms[1].end_reason(), AlarmProto::ALARM_END_REASON_RECOVERED);
  }
}

// 验证：点读和显式块读都能在 30 秒轮询间隔内及时停止，清理完成后连接可删除。
TEST(ModbusRtuLinkManagerTest, StopWakesLongPollingIntervalInBothReadModes) {
  for (const auto mode : {ModbusRTUProto::READ_PLAN_MODE_POINT,
                          ModbusRTUProto::READ_PLAN_MODE_EXPLICIT}) {
    SCOPED_TRACE(mode);
    ScopedPseudoTty pty;
    ASSERT_TRUE(pty.ok()) << pty.error();
    FakeDataCenterState state;
    LinkManagerTestEnv env;
    auto& mgr = env.mgr;
    auto stub = MakeStub(&state);
    mgr.setDataCenterStub(stub);
    constexpr auto connName = "long-interval-stop";
    auto request = MakeMinimalLinkReq(connName, pty.slavePath().c_str(), 1);
    auto* config = request.mutable_config();
    config->set_poll_interval_ms(30000);
    auto* plan = config->mutable_read_plan();
    plan->set_mode(mode);
    if (mode == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT) {
      auto* block = plan->add_blocks();
      block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
      block->set_start(10);
      block->set_quantity(1);
    }
    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(request, &info).ok());
    ModbusRTUProto::UpsertPointTableRequest points;
    points.set_conn_name(connName);
    points.set_replace(true);
    *points.add_points() = MakeHoldingRegisterPoint("sample", 10);
    ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
    EXPECT_CALL(*stub, BatchPublish(_, _, _))
        .WillOnce([&](grpc::ClientContext*, const DataCenterProto::BatchPublishRequest& batch,
                      DataCenterProto::Empty*) {
          ModbusRTUProto::LinkInfo stopping;
          EXPECT_TRUE(mgr.GetLink(connName, &stopping).ok());
          EXPECT_EQ(stopping.state(), ModbusRTUProto::LINK_STATE_RUNNING);
          return state.BatchPublish(batch);
        });
    ASSERT_TRUE(mgr.StartLink(connName).ok());

    std::vector<uint8_t> frame;
    ASSERT_TRUE(pty.readExact(&frame, 8, 1000));
    std::vector<uint8_t> response{1, 3, 2, 0, 42};
    ModbusRTU::SerialBus::appendCrc(&response);
    ASSERT_TRUE(pty.writeAll(response));
    constexpr auto timeout = std::chrono::seconds(2);
    ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), "sample", 1, timeout));
    ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), "__communication_state", 3, timeout));
    EXPECT_FALSE(pty.readExact(&frame, 8, 100));

    const auto stopStarted = std::chrono::steady_clock::now();
    ASSERT_TRUE(mgr.StopLink(connName).ok());
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - stopStarted);
    ASSERT_LT(elapsed.count(), 5000);
    ASSERT_TRUE(mgr.GetLink(connName, &info).ok());
    EXPECT_EQ(info.state(), ModbusRTUProto::LINK_STATE_STOPPED);
    ASSERT_TRUE(mgr.DeleteLink(connName).ok());
    EXPECT_EQ(mgr.GetLink(connName, &info).error_code(), grpc::StatusCode::NOT_FOUND);
  }
}

// 验证：区间失败仅使没有被同轮重叠区间补读的点非当前。
TEST(ModbusRtuLinkManagerTest, OverlappingBlockSuccessPreventsInvalidQuality) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();
  FakeDataCenterState state;
  LinkManagerTestEnv env;
  env.mgr.setDataCenterStub(MakeStub(&state));
  auto request = MakeMinimalLinkReq("overlap-quality", pty.slavePath().c_str(), 1);
  auto* config = request.mutable_config();
  config->set_poll_interval_ms(5);
  config->mutable_serial()->set_read_timeout_ms(100);
  auto* plan = config->mutable_read_plan();
  plan->set_mode(ModbusRTUProto::READ_PLAN_MODE_EXPLICIT);
  for (auto address : {10, 11}) {
    auto* block = plan->add_blocks();
    block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
    block->set_start(address);
    block->set_quantity(address == 10 ? 2 : 1);
  }
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(env.mgr.UpsertLink(request, &info).ok());
  ModbusRTUProto::UpsertPointTableRequest points;
  points.set_conn_name("overlap-quality");
  points.set_replace(true);
  *points.add_points() = MakeHoldingRegisterPoint("first-only", 10);
  *points.add_points() = MakeHoldingRegisterPoint("shared", 11);
  for (auto& point : *points.mutable_points()) point.set_deadband(10);
  ASSERT_TRUE(env.mgr.UpsertPointTable(points).ok());
  ASSERT_TRUE(env.mgr.StartLink("overlap-quality").ok());
  std::vector<uint8_t> frame;
  const auto respond = [&](std::vector<uint8_t> response) {
    ModbusRTU::SerialBus::appendCrc(&response);
    return pty.writeAll(response);
  };
  ASSERT_TRUE(pty.readExact(&frame, 8, 1000));
  ASSERT_TRUE(respond({1, 3, 4, 0, 100, 0, 101}));
  ASSERT_TRUE(pty.readExact(&frame, 8, 1000));
  ASSERT_TRUE(respond({1, 3, 2, 0, 101}));
  ASSERT_TRUE(pty.readExact(&frame, 8, 1000));
  ASSERT_TRUE(respond({1, 0x83, 2}));
  ASSERT_TRUE(pty.readExact(&frame, 8, 1000));
  ASSERT_TRUE(respond({1, 3, 2, 0, 101}));
  const auto connId = info.conn_id();
  ASSERT_TRUE(state.WaitForPublishCount(connId, "first-only", 2, std::chrono::seconds(2)));
  const auto first = state.GetPublishedUpdates(connId, "first-only");
  const auto shared = state.GetPublishedUpdates(connId, "shared");
  ASSERT_EQ(first.size(), 2u);
  EXPECT_EQ(first.back().quality_flags(), 0xC0u);
  ASSERT_EQ(shared.size(), 1u);
  ASSERT_TRUE(shared.back().has_quality_flags());
  EXPECT_EQ(shared.back().quality_flags(), 0u);
}

// 验证：RTU 单点/区间读取在字节和字序归一化后发布枚举 BOOL，兼容 0x03/0x04 与 16/32 位。
TEST(ModbusRtuLinkManagerTest, PollsEnumBoolInPointAndExplicitModes) {
  for (auto mode : {ModbusRTUProto::READ_PLAN_MODE_POINT, ModbusRTUProto::READ_PLAN_MODE_EXPLICIT}) {
    for (uint32_t count : {1u, 2u}) {
      ScopedPseudoTty pty;
      ASSERT_TRUE(pty.ok()) << pty.error();
      FakeDataCenterState state;
      LinkManagerTestEnv env;
      auto& mgr = env.mgr;
      mgr.setDataCenterStub(MakeStub(&state));
      const auto function = count == 1 ? ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS
                                       : ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS;
      auto link = MakeMinimalLinkReq("enum-poll", pty.slavePath().c_str(), 1);
      link.mutable_config()->set_poll_interval_ms(5);
      link.mutable_config()->mutable_serial()->set_read_timeout_ms(200);
      auto* plan = link.mutable_config()->mutable_read_plan();
      plan->set_mode(mode);
      if (mode == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT) {
        auto* block = plan->add_blocks();
        block->set_function(function);
        block->set_start(10);
        block->set_quantity(count);
      }
      ModbusRTUProto::LinkInfo info;
      ASSERT_TRUE(mgr.UpsertLink(link, &info).ok());
      const uint32_t expected = count == 1 ? 0x1234u : 0x12345678u;
      ModbusRTUProto::UpsertPointTableRequest points;
      points.set_conn_name("enum-poll");
      points.set_replace(true);
      for (bool matches : {true, false}) {
        auto point = MakeHoldingRegisterPoint(matches ? "enum-match" : "enum-other", 10);
        point.set_function(function);
        point.set_type(ModbusRTUProto::DATA_TYPE_BOOL);
        point.set_reg_count(count);
        point.set_byte_order(ModbusRTUProto::BYTE_ORDER_BA);
        point.set_word_order(ModbusRTUProto::WORD_ORDER_LH);
        point.set_enum_value(matches ? expected : 7u);
        *points.add_points() = point;
      }
      std::jthread responder([&](std::stop_token stop) {
        while (!stop.stop_requested()) {
          std::vector<uint8_t> request;
          if (!pty.readExact(&request, 8, 500)) return;
          std::vector<uint8_t> response{1, request[1], static_cast<uint8_t>(count * 2)};
          if (count == 1) response.insert(response.end(), {0x34, 0x12});
          else response.insert(response.end(), {0x78, 0x56, 0x34, 0x12});
          ModbusRTU::SerialBus::appendCrc(&response);
          if (!pty.writeAll(response)) return;
        }
      });
      ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
      ASSERT_TRUE(mgr.StartLink("enum-poll").ok());
      for (const char* tag : {"enum-match", "enum-other"}) {
        ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), tag, 1, std::chrono::seconds(2)));
        const auto updates = state.GetPublishedUpdates(info.conn_id(), tag);
        ASSERT_FALSE(updates.empty());
        ASSERT_TRUE(updates[0].value().has_bool_value());
        EXPECT_EQ(updates[0].value().bool_value(), std::string(tag) == "enum-match");
        EXPECT_EQ(updates[0].quality(), DataCenterProto::QUALITY_GOOD);
      }
      ASSERT_TRUE(mgr.StopLink("enum-poll").ok());
      responder.request_stop();
    }
  }
}

// 验证：同步 BOOL 命令通过 0x05 写单线圈，并按标准发送 true=FF00、false=0000。
TEST(ModbusRtuLinkManagerTest, ExecuteCommandWritesSingleCoilBoolOnAndOff) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-coil-command", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest pointRequest;
  pointRequest.set_conn_name("conn-coil-command");
  *pointRequest.add_points() = MakeWriteSingleCoilPoint("coil-command", 10);
  pointRequest.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(pointRequest).ok());
  ASSERT_TRUE(mgr.StartLink("conn-coil-command").ok());

  std::vector<std::vector<uint8_t>> requestFrames(2);
  std::jthread responder([&]() {
    for (auto& requestFrame : requestFrames) {
      if (!pty.readExact(&requestFrame, 8, 3000)) {
        return;
      }
      std::vector<uint8_t> responseFrame(requestFrame.begin(), requestFrame.begin() + 6);
      ModbusRTU::SerialBus::appendCrc(&responseFrame);
      if (!pty.writeAll(responseFrame)) {
        return;
      }
    }
  });

  DataCenterProto::ExecuteCommandRequest onRequest;
  onRequest.mutable_src()->set_conn_id(99);
  onRequest.mutable_src()->set_tag("control-source");
  onRequest.mutable_dst()->set_conn_id(info.conn_id());
  onRequest.mutable_dst()->set_module_name("ModbusRTU");
  onRequest.mutable_dst()->set_conn_name("conn-coil-command");
  onRequest.mutable_dst()->set_tag("coil-command");
  onRequest.mutable_value()->set_bool_value(true);
  onRequest.set_quality(DataCenterProto::QUALITY_GOOD);
  DataCenterProto::ExecuteCommandResponse onResponse;
  ASSERT_TRUE(mgr.ExecuteCommand(onRequest, &onResponse).ok());
  EXPECT_EQ(onResponse.status(), DataCenterProto::COMMAND_ACCEPTED);

  DataCenterProto::ExecuteCommandRequest offRequest = onRequest;
  offRequest.mutable_value()->set_bool_value(false);
  DataCenterProto::ExecuteCommandResponse offResponse;
  ASSERT_TRUE(mgr.ExecuteCommand(offRequest, &offResponse).ok());
  EXPECT_EQ(offResponse.status(), DataCenterProto::COMMAND_ACCEPTED);
  responder.join();

  ASSERT_EQ(requestFrames.size(), 2u);
  ASSERT_EQ(requestFrames[0].size(), 8u);
  EXPECT_EQ(requestFrames[0][0], 0x01);
  EXPECT_EQ(requestFrames[0][1], 0x05);
  EXPECT_EQ(requestFrames[0][2], 0x00);
  EXPECT_EQ(requestFrames[0][3], 0x0A);
  EXPECT_EQ(requestFrames[0][4], 0xFF);
  EXPECT_EQ(requestFrames[0][5], 0x00);
  ASSERT_EQ(requestFrames[1].size(), 8u);
  EXPECT_EQ(requestFrames[1][0], 0x01);
  EXPECT_EQ(requestFrames[1][1], 0x05);
  EXPECT_EQ(requestFrames[1][2], 0x00);
  EXPECT_EQ(requestFrames[1][3], 0x0A);
  EXPECT_EQ(requestFrames[1][4], 0x00);
  EXPECT_EQ(requestFrames[1][5], 0x00);

  ASSERT_TRUE(mgr.StopLink("conn-coil-command").ok());
}

// 验证：同步 BOOL 命令通过 0x06 写单寄存器，并按工程约定发送寄存器值 1/0。
TEST(ModbusRtuLinkManagerTest, ExecuteCommandWritesSingleRegisterBoolAsOneOrZero) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-register-bool-command", pty.slavePath().c_str(), 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest pointRequest;
  pointRequest.set_conn_name("conn-register-bool-command");
  *pointRequest.add_points() = MakeWriteSingleRegisterBoolPoint("register-command", 20);
  pointRequest.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(pointRequest).ok());
  ASSERT_TRUE(mgr.StartLink("conn-register-bool-command").ok());

  std::vector<std::vector<uint8_t>> requestFrames(2);
  std::jthread responder([&]() {
    for (auto& requestFrame : requestFrames) {
      if (!pty.readExact(&requestFrame, 8, 3000)) {
        return;
      }
      std::vector<uint8_t> responseFrame(requestFrame.begin(), requestFrame.begin() + 6);
      ModbusRTU::SerialBus::appendCrc(&responseFrame);
      if (!pty.writeAll(responseFrame)) {
        return;
      }
    }
  });

  DataCenterProto::ExecuteCommandRequest onRequest;
  onRequest.mutable_src()->set_conn_id(99);
  onRequest.mutable_src()->set_tag("control-source");
  onRequest.mutable_dst()->set_conn_id(info.conn_id());
  onRequest.mutable_dst()->set_module_name("ModbusRTU");
  onRequest.mutable_dst()->set_conn_name("conn-register-bool-command");
  onRequest.mutable_dst()->set_tag("register-command");
  onRequest.mutable_value()->set_bool_value(true);
  onRequest.set_quality(DataCenterProto::QUALITY_GOOD);
  DataCenterProto::ExecuteCommandResponse onResponse;
  ASSERT_TRUE(mgr.ExecuteCommand(onRequest, &onResponse).ok());
  EXPECT_EQ(onResponse.status(), DataCenterProto::COMMAND_ACCEPTED);

  DataCenterProto::ExecuteCommandRequest offRequest = onRequest;
  offRequest.mutable_value()->set_bool_value(false);
  DataCenterProto::ExecuteCommandResponse offResponse;
  ASSERT_TRUE(mgr.ExecuteCommand(offRequest, &offResponse).ok());
  EXPECT_EQ(offResponse.status(), DataCenterProto::COMMAND_ACCEPTED);
  responder.join();

  ASSERT_EQ(requestFrames.size(), 2u);
  ASSERT_EQ(requestFrames[0].size(), 8u);
  EXPECT_EQ(requestFrames[0][0], 0x01);
  EXPECT_EQ(requestFrames[0][1], 0x06);
  EXPECT_EQ(requestFrames[0][2], 0x00);
  EXPECT_EQ(requestFrames[0][3], 0x14);
  EXPECT_EQ(requestFrames[0][4], 0x00);
  EXPECT_EQ(requestFrames[0][5], 0x01);
  ASSERT_EQ(requestFrames[1].size(), 8u);
  EXPECT_EQ(requestFrames[1][0], 0x01);
  EXPECT_EQ(requestFrames[1][1], 0x06);
  EXPECT_EQ(requestFrames[1][2], 0x00);
  EXPECT_EQ(requestFrames[1][3], 0x14);
  EXPECT_EQ(requestFrames[1][4], 0x00);
  EXPECT_EQ(requestFrames[1][5], 0x00);

  ASSERT_TRUE(mgr.StopLink("conn-register-bool-command").ok());
}

// 验证：目的 ModbusRTU 链路未运行时，同步命令返回目标不可用且不会尝试写串口。
TEST(ModbusRtuLinkManagerTest, ExecuteCommandRejectsStoppedLink) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-stopped-command", "/dev/tty-not-opened", 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-stopped-command");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("active-power-setpoint", 100);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());

  DataCenterProto::ExecuteCommandRequest request;
  request.mutable_dst()->set_conn_id(info.conn_id());
  request.mutable_dst()->set_module_name("ModbusRTU");
  request.mutable_dst()->set_conn_name("conn-stopped-command");
  request.mutable_dst()->set_tag("active-power-setpoint");
  request.mutable_value()->set_double_value(10.0);

  DataCenterProto::ExecuteCommandResponse response;
  auto status = mgr.ExecuteCommand(request, &response);

  EXPECT_TRUE(status.ok()) << status.error_message();
  EXPECT_EQ(response.status(), DataCenterProto::COMMAND_TARGET_UNAVAILABLE);
  EXPECT_THAT(response.reason(), HasSubstr("链路未运行"));
}

// 验证：串口 data_bits 越界时 UpsertLink 拒绝。
TEST(ModbusRtuLinkManagerTest, UpsertLinkRejectsInvalidDataBits) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req = MakeMinimalLinkReq("conn-bad-bits", "/dev/ttyUSB0", 1);
  req.mutable_config()->mutable_serial()->set_data_bits(4);
  ModbusRTUProto::LinkInfo info;
  auto st = mgr.UpsertLink(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：device_id 超出范围时 UpsertLink 拒绝。
TEST(ModbusRtuLinkManagerTest, UpsertLinkRejectsInvalidDeviceId) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req = MakeMinimalLinkReq("conn-bad-id", "/dev/ttyUSB0", 0);
  ModbusRTUProto::LinkInfo info;
  auto st = mgr.UpsertLink(req, &info);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INVALID_ARGUMENT);
}

// 验证：create_only=false 时可更新已有链接配置。
TEST(ModbusRtuLinkManagerTest, UpsertLinkUpdatesExistingConfig) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  auto req1 = MakeMinimalLinkReq("conn-update", "/dev/ttyUSB0", 1);
  ModbusRTUProto::LinkInfo info1;
  ASSERT_TRUE(mgr.UpsertLink(req1, &info1).ok());

  auto req2 = MakeMinimalLinkReq("conn-update", "/dev/ttyUSB0", 1);
  req2.mutable_config()->set_poll_interval_ms(2000);
  ModbusRTUProto::LinkInfo info2;
  ASSERT_TRUE(mgr.UpsertLink(req2, &info2).ok());
  EXPECT_EQ(info2.conn_id(), info1.conn_id());
  EXPECT_EQ(info2.config().poll_interval_ms(), 2000u);
}

// 验证：RenameLink 成功后保留 conn_id，旧名字失效，新名字可继续操作点表与启停。
TEST(ModbusRtuLinkManagerTest, RenameLinkKeepsConnIdAndMovesPointTable) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo created;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-old", pty.slavePath().c_str(), 1), &created).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-old");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("reg-a", 1);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StopLink("conn-old").ok());

  ModbusRTUProto::LinkInfo renamed;
  ASSERT_TRUE(mgr.RenameLink("conn-old", "conn-new", &renamed).ok());
  EXPECT_EQ(renamed.conn_id(), created.conn_id());
  EXPECT_EQ(renamed.config().conn_name(), "conn-new");
  EXPECT_FALSE(state.HasConnection("ModbusRTU", "conn-old"));
  EXPECT_TRUE(state.HasConnection("ModbusRTU", "conn-new"));

  ModbusRTUProto::LinkInfo oldInfo;
  auto oldStatus = mgr.GetLink("conn-old", &oldInfo);
  EXPECT_EQ(oldStatus.error_code(), grpc::StatusCode::NOT_FOUND);

  ModbusRTUProto::ListLinksResponse listResp;
  ASSERT_TRUE(mgr.ListLinks(&listResp).ok());
  ASSERT_EQ(listResp.links_size(), 1);
  EXPECT_EQ(listResp.links(0).config().conn_name(), "conn-new");

  ModbusRTUProto::PointTable pointTable;
  ASSERT_TRUE(mgr.GetPointTable("conn-new", &pointTable).ok());
  ASSERT_EQ(pointTable.points_size(), 1);
  EXPECT_EQ(pointTable.points(0).tag(), "reg-a");

  ModbusRTUProto::UpsertPointTableRequest ptUpdateReq;
  ptUpdateReq.set_conn_name("conn-new");
  *ptUpdateReq.add_points() = MakeCoilPoint("coil-b", 2);
  ptUpdateReq.set_replace(false);
  ASSERT_TRUE(mgr.UpsertPointTable(ptUpdateReq).ok());

  ASSERT_TRUE(mgr.GetPointTable("conn-new", &pointTable).ok());
  ASSERT_EQ(pointTable.points_size(), 2);
  std::unordered_set<std::string> pointTags;
  for (const auto& point : pointTable.points()) {
    pointTags.insert(point.tag());
  }
  EXPECT_EQ(pointTags, (std::unordered_set<std::string>{"reg-a", "coil-b"}));

  ASSERT_TRUE(mgr.StartLink("conn-new").ok());
  ASSERT_TRUE(mgr.StopLink("conn-new").ok());
  ASSERT_TRUE(mgr.DeleteLink("conn-new").ok());
  EXPECT_FALSE(state.HasConnection("ModbusRTU", "conn-new"));
}

// 验证：RenameLink 在目标名字已存在时返回 ALREADY_EXISTS。
TEST(ModbusRtuLinkManagerTest, RenameLinkRejectsWhenNewConnNameExists) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo oldInfo;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-old", "/dev/ttyUSB0", 1), &oldInfo).ok());
  ModbusRTUProto::LinkInfo newInfo;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-new", "/dev/ttyUSB1", 2), &newInfo).ok());

  ModbusRTUProto::LinkInfo renamed;
  auto status = mgr.RenameLink("conn-old", "conn-new", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::ALREADY_EXISTS);
}

// 验证：RenameLink 在旧名字不存在时返回 NOT_FOUND。
TEST(ModbusRtuLinkManagerTest, RenameLinkRejectsWhenOldConnNameMissing) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  auto status = mgr.RenameLink("missing", "conn-new", &info);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::NOT_FOUND);
}

// 验证：运行中的链路不允许 RenameLink。
TEST(ModbusRtuLinkManagerTest, RenameLinkRejectsWhenLinkRunning) {
  ScopedPseudoTty pty;
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo created;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-running-rename", pty.slavePath().c_str(), 1), &created).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-running-rename");
  *ptReq.add_points() = MakeWriteSingleRegisterPoint("reg-a", 1);
  ptReq.set_replace(true);
  ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  ASSERT_TRUE(mgr.StartLink("conn-running-rename").ok());

  ModbusRTUProto::LinkInfo renamed;
  auto status = mgr.RenameLink("conn-running-rename", "conn-renamed", &renamed);
  EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  ASSERT_TRUE(mgr.StopLink("conn-running-rename").ok());
}

// 验证：GetLink 与 ListLinks 能正确返回已配置的连接。
TEST(ModbusRtuLinkManagerTest, GetLinkAndListLinksReturnConfiguredLinks) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info1;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-a", "/dev/ttyUSB0", 1), &info1).ok());
  ModbusRTUProto::LinkInfo info2;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-b", "/dev/ttyUSB1", 2), &info2).ok());

  ModbusRTUProto::LinkInfo got;
  ASSERT_TRUE(mgr.GetLink("conn-a", &got).ok());
  EXPECT_EQ(got.config().conn_name(), "conn-a");

  ModbusRTUProto::ListLinksResponse resp;
  ASSERT_TRUE(mgr.ListLinks(&resp).ok());
  EXPECT_EQ(resp.links_size(), 2);
  std::unordered_set<std::string> names;
  for (const auto& link : resp.links()) {
    names.insert(link.config().conn_name());
  }
  EXPECT_TRUE(names.contains("conn-a"));
  EXPECT_TRUE(names.contains("conn-b"));
}

// 验证：pending delete 状态会阻止 StartLink 与 UpsertPointTable。
TEST(ModbusRtuLinkManagerTest, PendingDeleteBlocksStartAndPointTableUpdate) {
  FakeDataCenterState state;
  state.FailDeleteForConnName("conn-pending");
  auto stub = MakeStub(&state);

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-pending", "/dev/ttyUSB0", 1), &info).ok());

  auto del = mgr.DeleteLink("conn-pending");
  EXPECT_EQ(del.error_code(), grpc::StatusCode::INTERNAL);

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-pending");
  *ptReq.add_points() = MakeCoilPoint("coil-1", 1);
  ptReq.set_replace(true);
  auto upsert = mgr.UpsertPointTable(ptReq);
  EXPECT_EQ(upsert.error_code(), grpc::StatusCode::FAILED_PRECONDITION);

  auto start = mgr.StartLink("conn-pending");
  EXPECT_EQ(start.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
}

// 验证：DataCenter 更新失败时点表不落地到本地。
TEST(ModbusRtuLinkManagerTest, UpsertPointTableKeepsLocalOnDataCenterFailure) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillOnce(Return(grpc::Status::OK))  // 创建连接时先注册系统状态点。
      .WillOnce(Return(grpc::Status(grpc::StatusCode::INTERNAL, "dc failure")));

  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);

  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-pt", "/dev/ttyUSB0", 1), &info).ok());

  ModbusRTUProto::UpsertPointTableRequest ptReq;
  ptReq.set_conn_name("conn-pt");
  *ptReq.add_points() = MakeCoilPoint("coil-1", 1);
  ptReq.set_replace(true);
  auto st = mgr.UpsertPointTable(ptReq);
  EXPECT_EQ(st.error_code(), grpc::StatusCode::INTERNAL);

  ModbusRTUProto::PointTable out;
  ASSERT_TRUE(mgr.GetPointTable("conn-pt", &out).ok());
  EXPECT_EQ(out.points_size(), 0);
}

// 验证：UpdateConfig 成功后会将 MQTT 配置落盘到 SQLite。
TEST(ModbusRtuLinkManagerTest, UpdateConfigPersistsMqttConfigToSqliteOnly) {
  ScopedTempDir dir;
  const auto configDbPath = dir.path() / "config.db";

  LinkManager mgr("ModbusRTU", configDbPath);

  auto req = MakeMqttUpdateRequest("127.0.0.1", 1883, "modbus-rtu-persist");
  ModbusRTUProto::UpdateConfigResponse resp;
  ASSERT_TRUE(mgr.UpdateConfig(req, &resp).ok());
  EXPECT_TRUE(resp.ok());
  EXPECT_TRUE(std::filesystem::exists(configDbPath));

  LinkManager reloaded("ModbusRTU", configDbPath);
  reloaded.LoadPersistedConfig();
}

// 验证：恢复期间只公开处理进度，跳过的记录也计入分子，所有记录处理完才发布实际列表。
TEST(ModbusRtuLinkManagerTest, ReportsRestoreProgressBeforePublishingCompleteList) {
  ScopedTempDir dir;
  const auto db = dir.path() / "config.db";
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  {
    LinkManager writer("ModbusRTU", db);
    writer.setDataCenterStub(stub);
    ModbusRTUProto::LinkInfo link;
    ASSERT_TRUE(writer.UpsertLink(MakeMinimalLinkReq("A", "/dev/ttyFAKE", 1), &link).ok());
    ASSERT_TRUE(writer.UpsertLink(MakeMinimalLinkReq("B", "/dev/ttyFAKE", 2), &link).ok());
    ASSERT_TRUE(writer.UpsertLink(MakeMinimalLinkReq("C", "/dev/ttyFAKE", 3), &link).ok());
  }

  LinkManager reader("ModbusRTU", db);
  reader.setDataCenterStub(stub);
  ModbusRTUProto::ListLinksResponse list;
  reader.PrepareLinkRestore();
  ASSERT_TRUE(reader.ListLinks(&list).ok());
  ASSERT_TRUE(list.has_restore_progress());
  EXPECT_EQ(list.restore_progress().total(), 0u);
  ASSERT_TRUE(reader.ListLinks(&list, true).ok());
  EXPECT_TRUE(list.has_restore_progress());
  EXPECT_TRUE(list.has_total_links());
  EXPECT_EQ(list.total_links(), 0u);

  // 在同步调用中读取同一个管理器，确定性地观察每条记录开始时的快照。
  uint32_t processed = 0;
  EXPECT_CALL(*stub, GetOrCreateConnection(_, _, _))
      .Times(3)
      .WillRepeatedly([&](grpc::ClientContext*, const DataCenterProto::GetOrCreateConnectionRequest& request,
                          DataCenterProto::ConnectionInfo* out) -> grpc::Status {
        EXPECT_TRUE(reader.ListLinks(&list).ok());
        EXPECT_TRUE(list.has_restore_progress());
        EXPECT_EQ(list.restore_progress().processed(), processed);
        EXPECT_EQ(list.restore_progress().total(), 3u);
        EXPECT_EQ(list.links_size(), 0);
        if (++processed == 2) return {grpc::StatusCode::UNAVAILABLE, "模拟注册失败"};
        return state.GetOrCreateConnection(request, out);
      });
  reader.LoadPersistedConfig();
  ASSERT_TRUE(reader.ListLinks(&list).ok());
  EXPECT_FALSE(list.has_restore_progress());
  EXPECT_EQ(list.links_size(), 2);
  EXPECT_FALSE(list.has_total_links());
  ASSERT_TRUE(reader.ListLinks(&list, true).ok());
  EXPECT_FALSE(list.has_restore_progress());
  EXPECT_EQ(list.total_links(), 2u);
  EXPECT_EQ(list.links_size(), 0);
}

// 验证：持久化恢复时 DataCenter 不可用，不会把已有点表配置回写为空。
TEST(ModbusRtuLinkManagerTest, LoadPersistedConfigKeepsPointTablesWhenDataCenterUnavailable) {
  ScopedTempDir dir;
  const auto configDbPath = dir.path() / "config.db";

  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);

    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-dc-down", "/dev/ttyFAKE", 1), &info).ok());

    ModbusRTUProto::UpsertPointTableRequest ptReq;
    ptReq.set_conn_name("conn-dc-down");
    ptReq.set_replace(true);
    *ptReq.add_points() = MakeCoilPoint("coil-keep", 1);
    ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
  }

  auto failingStub = std::make_shared<DataCenterProto::MockDataCenterServiceStub>();
  EXPECT_CALL(*failingStub, GetOrCreateConnection(_, _, _))
      .WillRepeatedly(Return(grpc::Status(grpc::StatusCode::INTERNAL, "DataCenter 未就绪")));
  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(failingStub);
    mgr.LoadPersistedConfig();
    ModbusRTUProto::ListLinksResponse list;
    ASSERT_TRUE(mgr.ListLinks(&list).ok());
    EXPECT_FALSE(list.has_restore_progress());
    EXPECT_TRUE(list.links().empty());
  }

  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);
    mgr.LoadPersistedConfig();

    ModbusRTUProto::PointTable pointTable;
    ASSERT_TRUE(mgr.GetPointTable("conn-dc-down", &pointTable).ok());
    ASSERT_EQ(pointTable.points_size(), 1);
    EXPECT_EQ(pointTable.points(0).tag(), "coil-keep");
  }
}

// 验证：显式抄读区间必须完整覆盖反馈点，冷启动后无须先试写或重存点表即可识别。
TEST(ModbusRtuLinkManagerTest, RestoresWritePointsWithCoveredPowerReadOnly) {
  using namespace mskdsp::agc;
  ScopedTempDir dir;
  const auto configDbPath = dir.path() / "config.db";
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  WriteRouteSource routes;
  const auto resolve = [] { return ResolveWritePoints(10, {{"设点", "量测"}}); };
  uint64_t previous = 0;
  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);
    auto link = MakeMqttLinkReq("grid", "RS485-1", 9);
    auto* plan = link.mutable_config()->mutable_read_plan();
    plan->set_mode(ModbusRTUProto::READ_PLAN_MODE_EXPLICIT);
    auto* block = plan->add_blocks();
    block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
    block->set_start(13);
    block->set_quantity(1);
    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(link, &info).ok());
    routes.Replace({{10, "设点", info.conn_id(), "grid", "set"}}, {{10, "量测", info.conn_id(), "grid", "power"}});
    ModbusRTUProto::UpsertPointTableRequest request;
    request.set_conn_name("grid");
    request.set_replace(true);
    *request.add_points() = MakeHoldingRegisterPoint("power", 13);
    request.mutable_points(0)->set_type(ModbusRTUProto::DATA_TYPE_INT32);
    *request.add_points() = MakeWriteSingleRegisterPoint("set", 21);
    request.mutable_points(1)->set_scale_decimal("0.66");
    ASSERT_TRUE(mgr.UpsertPointTable(request).ok());
    EXPECT_FALSE(resolve());
    block->set_quantity(2);
    ASSERT_TRUE(mgr.UpsertLink(link, &info).ok());
    const auto ready = resolve();
    ASSERT_TRUE(ready);
    previous = ready->revision;
  }
  EXPECT_FALSE(WritePointsCurrent(previous));
  EXPECT_FALSE(resolve());
  LinkManager restored("ModbusRTU", configDbPath);
  restored.setDataCenterStub(stub);
  restored.LoadPersistedConfig();
  const auto current = resolve();
  ASSERT_TRUE(current);
  EXPECT_NE(current->revision, previous);
  EXPECT_EQ(current->points.front().stepKw.ToString(), "0.66");
}

// 验证：链路配置与点表在落盘后可被新 LinkManager 实例恢复，且恢复后会自动启动模块内连接功能。
TEST(ModbusRtuLinkManagerTest, LoadsPersistedLinkAndPointTableAfterRestart) {
  ScopedTempDir dir;
  ScopedPseudoTty pty;
  const auto configDbPath = dir.path() / "config.db";
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  uint32_t connId = 0;
  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);

    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-persist", pty.slavePath().c_str(), 1), &info).ok());
    connId = info.conn_id();

    ModbusRTUProto::UpsertPointTableRequest ptReq;
    ptReq.set_conn_name("conn-persist");
    ptReq.set_replace(true);
    *ptReq.add_points() = MakeWriteSingleRegisterPoint("reg-write-a", 1);
    ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
    ASSERT_TRUE(mgr.StopLink("conn-persist").ok());
  }

  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);
    mgr.LoadPersistedConfig();

    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.GetLink("conn-persist", &info).ok());
    EXPECT_EQ(info.conn_id(), connId);
    EXPECT_EQ(info.state(), ModbusRTUProto::LINK_STATE_RUNNING);
    EXPECT_TRUE(info.last_error().empty());

    ModbusRTUProto::PointTable pointTable;
    ASSERT_TRUE(mgr.GetPointTable("conn-persist", &pointTable).ok());
    ASSERT_EQ(pointTable.points_size(), 1);
    EXPECT_EQ(pointTable.points(0).tag(), "reg-write-a");
    EXPECT_EQ(pointTable.points(0).address(), 1u);

    ASSERT_TRUE(mgr.StopLink("conn-persist").ok());
  }
}

// 验证：RenameLink 落盘后，新实例恢复时仅保留新名字且点表仍可读取。
TEST(ModbusRtuLinkManagerTest, LoadsRenamedLinkAfterRestart) {
  ScopedTempDir dir;
  ScopedPseudoTty pty;
  const auto configDbPath = dir.path() / "config.db";
  ASSERT_TRUE(pty.ok()) << pty.error();

  FakeDataCenterState state;
  auto stub = MakeStub(&state);

  uint32_t connId = 0;
  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);

    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-old-persist", pty.slavePath().c_str(), 1), &info).ok());
    connId = info.conn_id();

    ModbusRTUProto::UpsertPointTableRequest ptReq;
    ptReq.set_conn_name("conn-old-persist");
    ptReq.set_replace(true);
    *ptReq.add_points() = MakeWriteSingleRegisterPoint("reg-write-a", 1);
    ASSERT_TRUE(mgr.UpsertPointTable(ptReq).ok());
    ASSERT_TRUE(mgr.RenameLink("conn-old-persist", "conn-new-persist", &info).ok());
    ASSERT_TRUE(mgr.StopLink("conn-new-persist").ok());
  }

  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);
    mgr.LoadPersistedConfig();

    ModbusRTUProto::LinkInfo info;
    auto oldStatus = mgr.GetLink("conn-old-persist", &info);
    EXPECT_EQ(oldStatus.error_code(), grpc::StatusCode::NOT_FOUND);

    ASSERT_TRUE(mgr.GetLink("conn-new-persist", &info).ok());
    EXPECT_EQ(info.conn_id(), connId);

    ModbusRTUProto::PointTable pointTable;
    ASSERT_TRUE(mgr.GetPointTable("conn-new-persist", &pointTable).ok());
    ASSERT_EQ(pointTable.points_size(), 1);
    EXPECT_EQ(pointTable.points(0).tag(), "reg-write-a");

    ASSERT_TRUE(mgr.StopLink("conn-new-persist").ok());
  }
}

// 验证：DeleteLink 进入 PENDING_DELETE 后会落盘，重启后仍阻止启动链路功能，并在 last_error 中反映阻塞原因。
TEST(ModbusRtuLinkManagerTest, LoadsPendingDeleteStateAfterRestart) {
  ScopedTempDir dir;
  const auto configDbPath = dir.path() / "config.db";

  FakeDataCenterState state;
  state.FailDeleteForConnName("conn-pending-persist");
  auto stub = MakeStub(&state);

  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);

    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("conn-pending-persist", "/dev/ttyUSB0", 1), &info).ok());

    auto status = mgr.DeleteLink("conn-pending-persist");
    ASSERT_EQ(status.error_code(), grpc::StatusCode::INTERNAL);
  }

  {
    LinkManager mgr("ModbusRTU", configDbPath);
    mgr.setDataCenterStub(stub);
    mgr.LoadPersistedConfig();

    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.GetLink("conn-pending-persist", &info).ok());
    EXPECT_EQ(info.state(), ModbusRTUProto::LINK_STATE_PENDING_DELETE);
    EXPECT_THAT(info.last_error(), HasSubstr("待删除状态"));

    auto status = mgr.StartLink("conn-pending-persist");
    EXPECT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  }
}


// 验证：连接创建即注册并发布系统状态，替换普通点表仍保留系统标签且拒绝用户占用。
TEST(ModbusRtuLinkManagerTest, CommunicationStateRegistrationSurvivesPointTableReplacement) {
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(stub);
  std::vector<std::string> registered;
  std::vector<bool> replaceFlags;
  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillRepeatedly(::testing::Invoke([&](grpc::ClientContext*, const DataCenterProto::UpsertConnTagsRequest& request, DataCenterProto::Empty*) {
        registered.assign(request.tags().begin(), request.tags().end());
        replaceFlags.push_back(request.replace());
        return grpc::Status::OK;
      }));
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("communication-tags", "/dev/unused", 1), &info).ok());
  EXPECT_EQ(registered, (std::vector<std::string>{"__communication_state"}));
  ASSERT_EQ(replaceFlags.size(), 1);
  EXPECT_FALSE(replaceFlags.front());
  const auto created = state.GetPublishedUpdates(info.conn_id(), "__communication_state");
  ASSERT_EQ(created.size(), 1);
  EXPECT_EQ(created.back().value().int_value(), 3);
  EXPECT_GT(created.back().ts_ms(), 0);
  ModbusRTUProto::UpsertPointTableRequest points;
  points.set_conn_name("communication-tags");
  points.set_replace(true);
  *points.add_points() = MakeHoldingRegisterPoint("ordinary", 10);
  ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
  EXPECT_THAT(registered, ::testing::UnorderedElementsAre("ordinary", "__communication_state"));
  ASSERT_EQ(replaceFlags.size(), 2);
  EXPECT_TRUE(replaceFlags.back());
  points.mutable_points(0)->set_tag("__communication_state");
  EXPECT_EQ(mgr.UpsertPointTable(points).error_code(), grpc::StatusCode::INVALID_ARGUMENT);
  ModbusRTUProto::PointTable saved;
  ASSERT_TRUE(mgr.GetPointTable("communication-tags", &saved).ok());
  ASSERT_EQ(saved.points_size(), 1);
  EXPECT_EQ(saved.points(0).tag(), "ordinary");
}

// 验证：点读与显式块读均发布未知、失败、恢复及停止，死区过滤期间同值健康心跳仍持续。
TEST(ModbusRtuLinkManagerTest, CommunicationStateHeartbeatRecoversInBothReadModes) {
  for (auto mode : {ModbusRTUProto::READ_PLAN_MODE_POINT, ModbusRTUProto::READ_PLAN_MODE_EXPLICIT}) {
    ScopedPseudoTty pty;
    ASSERT_TRUE(pty.ok()) << pty.error();
    FakeDataCenterState state;
    LinkManagerTestEnv env;
    auto& mgr = env.mgr;
    mgr.setDataCenterStub(MakeStub(&state));
    auto request = MakeMinimalLinkReq("communication-heartbeat", pty.slavePath().c_str(), 1);
    request.mutable_config()->set_poll_interval_ms(5);
    request.mutable_config()->mutable_serial()->set_read_timeout_ms(30);
    request.mutable_config()->mutable_read_plan()->set_mode(mode);
    if (mode == ModbusRTUProto::READ_PLAN_MODE_EXPLICIT) {
      auto* block = request.mutable_config()->mutable_read_plan()->add_blocks();
      block->set_function(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
      block->set_start(10);
      block->set_quantity(1);
    }
    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(request, &info).ok());
    ModbusRTUProto::UpsertPointTableRequest points;
    points.set_conn_name("communication-heartbeat");
    points.set_replace(true);
    *points.add_points() = MakeHoldingRegisterPoint("constant-value", 10);
    points.mutable_points(0)->set_deadband(1);
    ASSERT_TRUE(mgr.UpsertPointTable(points).ok());
    ASSERT_TRUE(mgr.StartLink("communication-heartbeat").ok());
    ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), "__communication_state", 3, std::chrono::seconds(2)));
    auto failed = state.GetPublishedUpdates(info.conn_id(), "__communication_state");
    ASSERT_GE(failed.size(), 3);
    EXPECT_EQ(failed[1].value().int_value(), 0);
    EXPECT_EQ(failed[2].value().int_value(), 2);
    state.FailPublishForTag("__communication_state");
    std::jthread responder([&](std::stop_token stop) {
      while (!stop.stop_requested()) {
        std::vector<uint8_t> frame;
        if (!pty.readExact(&frame, 8, 100)) continue;
        std::vector<uint8_t> response{1, 3, 2, 0, 42};
        ModbusRTU::SerialBus::appendCrc(&response);
        if (!pty.writeAll(response)) return;
      }
    });
    ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), "constant-value", 1, std::chrono::seconds(2)));
    const auto retryDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (state.GetFailedPublishCount(info.conn_id(), "__communication_state") == 0 &&
           std::chrono::steady_clock::now() < retryDeadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GT(state.GetFailedPublishCount(info.conn_id(), "__communication_state"), 0);
    state.AllowPublishForTag("__communication_state");
    const auto baseline = state.GetPublishCount(info.conn_id(), "__communication_state");
    ASSERT_TRUE(state.WaitForPublishCount(info.conn_id(), "__communication_state", baseline + 3, std::chrono::seconds(2)));
    EXPECT_EQ(state.GetPublishCount(info.conn_id(), "constant-value"), 1u);
    ASSERT_TRUE(mgr.StopLink("communication-heartbeat").ok());
    responder.request_stop();
    const auto updates = state.GetPublishedUpdates(info.conn_id(), "__communication_state");
    ASSERT_GE(updates.size(), baseline + 4);
    EXPECT_EQ(updates.back().value().int_value(), 3);
    size_t healthy = 0;
    for (const auto& update : updates) {
      EXPECT_EQ(update.quality(), DataCenterProto::QUALITY_GOOD);
      EXPECT_GT(update.ts_ms(), 0);
      if (update.value().int_value() == 1) ++healthy;
    }
    EXPECT_GE(healthy, 3);
    const auto pointUpdates = state.GetPublishedUpdates(info.conn_id(), "constant-value");
    ASSERT_EQ(pointUpdates.size(), 2u);
    ASSERT_TRUE(pointUpdates.back().has_quality_flags());
    EXPECT_EQ(pointUpdates.back().quality_flags(), 0x40u);
    EXPECT_GE(pointUpdates.back().ts_ms(), pointUpdates.front().ts_ms());
    EXPECT_EQ(pointUpdates.back().value().decimal_value(), pointUpdates.front().value().decimal_value());
  }
}


// 验证：停止后的旧轮询代次和非运行态正常值均不能覆盖最终停止状态。
TEST(ModbusRtuLinkManagerTest, CommunicationStateRejectsOldGenerationAfterStop) {
  FakeDataCenterState state;
  LinkManagerTestEnv env;
  auto& mgr = env.mgr;
  mgr.setDataCenterStub(MakeStub(&state));
  ModbusRTUProto::LinkInfo info;
  ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("communication-generation", "/dev/unused", 1), &info).ok());
  const auto oldGeneration = ModbusRTULinkManagerTestPeer::CommunicationGeneration(mgr, "communication-generation");
  ASSERT_TRUE(mgr.StopLink("communication-generation").ok());
  const auto stoppedCount = state.GetPublishCount(info.conn_id(), "__communication_state");
  ModbusRTULinkManagerTestPeer::PublishCommunication(mgr, "communication-generation", oldGeneration,
                                                    mskdsp::communication::State::Healthy);
  const auto currentGeneration = ModbusRTULinkManagerTestPeer::CommunicationGeneration(mgr, "communication-generation");
  ModbusRTULinkManagerTestPeer::PublishCommunication(mgr, "communication-generation", currentGeneration,
                                                    mskdsp::communication::State::Healthy);
  EXPECT_EQ(state.GetPublishCount(info.conn_id(), "__communication_state"), stoppedCount);
  const auto updates = state.GetPublishedUpdates(info.conn_id(), "__communication_state");
  ASSERT_FALSE(updates.empty());
  EXPECT_EQ(updates.back().value().int_value(), 3);
}

// 验证：恢复尚未配置点表的连接也会重新注册系统标签并刷新停止状态。
TEST(ModbusRtuLinkManagerTest, CommunicationStateRestoresStoppedConnection) {
  ScopedTempDir dir;
  const auto db = dir.path() / "config.db";
  FakeDataCenterState state;
  auto stub = MakeStub(&state);
  uint32_t connId = 0;
  {
    LinkManager mgr("ModbusRTU", db);
    mgr.setDataCenterStub(stub);
    ModbusRTUProto::LinkInfo info;
    ASSERT_TRUE(mgr.UpsertLink(MakeMinimalLinkReq("communication-restore", "/dev/unused", 1), &info).ok());
    connId = info.conn_id();
  }
  const auto baseline = state.GetPublishCount(connId, "__communication_state");
  std::vector<std::string> registered;
  EXPECT_CALL(*stub, UpsertConnTags(_, _, _))
      .WillOnce(::testing::Invoke([&](grpc::ClientContext*, const DataCenterProto::UpsertConnTagsRequest& request, DataCenterProto::Empty*) {
        registered.assign(request.tags().begin(), request.tags().end());
        return grpc::Status::OK;
      }));
  LinkManager restored("ModbusRTU", db);
  restored.setDataCenterStub(stub);
  restored.LoadPersistedConfig();
  EXPECT_EQ(registered, (std::vector<std::string>{"__communication_state"}));
  EXPECT_EQ(state.GetPublishCount(connId, "__communication_state"), baseline + 1);
  const auto updates = state.GetPublishedUpdates(connId, "__communication_state");
  ASSERT_FALSE(updates.empty());
  EXPECT_EQ(updates.back().value().int_value(), 3);
}
