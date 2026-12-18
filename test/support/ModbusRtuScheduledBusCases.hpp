#pragma once

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <stop_token>
#include <vector>

#include "ModbusRtuScheduledBus.hpp"

namespace ModbusRTU::test {
using namespace std::chrono_literals;

// 断言提前返回时先放行应答，再析构持有排队任务的 future。
struct ReleaseBeforeJoin {
  BlockingRtu &wire;
  ~ReleaseBeforeJoin() { wire.ReleaseAll(); }
};

// 两种传输使用相同请求和断言，实际提交顺序取自 MQTT 请求帧或 PTY 主端收到的帧。
class ScheduledBusCases {
public:
  ScheduledBusCases(ScheduledBus &target, BlockingRtu &transport) : bus(target), wire(transport) {}

  void StopsQueuedReadsWithoutWaitingForAnotherLink() {
    uint16_t activeValue = 0;
    auto active = std::async(std::launch::async, [&] { return bus.ReadHoldingRegister(1, 0, &activeValue); });
    ASSERT_TRUE(Ready(wire.WaitForCalls(1)));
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
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForWaiters(bus, 4, 0));
    stop.request_stop();
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    for (auto *read : {&a, &b, &c}) {
      EXPECT_EQ(read->wait_until(deadline), std::future_status::ready);
    }
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForWaiters(bus, 1, 0));
    EXPECT_EQ(other.wait_for(0ms), std::future_status::timeout);
    EXPECT_EQ(active.wait_for(0ms), std::future_status::timeout);
    wire.ReleaseAll();
    for (auto *read : {&a, &b, &c}) {
      ASSERT_TRUE(Completed(*read));
      EXPECT_EQ(read->get().error_code(), grpc::StatusCode::CANCELLED);
    }
    ASSERT_TRUE(Completed(active));
    ASSERT_TRUE(Completed(other));
    EXPECT_TRUE(active.get().ok());
    EXPECT_EQ(activeValue, 1);
    EXPECT_TRUE(other.get().ok());
    EXPECT_TRUE(otherValue);
    EXPECT_FALSE(coil);
    EXPECT_EQ(holding, 42);
    EXPECT_EQ(inputs, std::vector<uint16_t>{42});
    EXPECT_EQ(bus.ReadCoil(target, 4, &coil).error_code(), grpc::StatusCode::CANCELLED);
    const auto frames = wire.Frames();
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[0][0], 1);
    EXPECT_EQ(frames[1][0], 3);
  }

  void MixedQueuePreservesOrderAcrossMiddleAndHeadCancellation() {
    const auto read = [this](uint8_t id, std::stop_token token = {}) {
      return std::async(std::launch::async, [this, id, token] {
        uint16_t value = 0;
        return bus.ReadHoldingRegister(BusTarget{id, "排队读", token}, 0, &value);
      });
    };
    const auto write = [this](uint8_t id) {
      return std::async(std::launch::async, [this, id] { return bus.WriteSingleRegister(id, 0, 42); });
    };
    const auto queued = [&](size_t reads, size_t writes) {
      return Ready(ScheduledBusTestAccess::WaitForWaiters(bus, reads, writes));
    };

    std::stop_source headStop, middleStop;
    auto active = read(1);
    ASSERT_TRUE(Ready(wire.WaitForCalls(1)));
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
    ASSERT_TRUE(Ready(middle.wait_for(2s) == std::future_status::ready));
    EXPECT_EQ(middle.get().error_code(), grpc::StatusCode::CANCELLED);
    ASSERT_TRUE(queued(3, 2));
    headStop.request_stop();
    ASSERT_TRUE(Ready(head.wait_for(2s) == std::future_status::ready));
    EXPECT_EQ(head.get().error_code(), grpc::StatusCode::CANCELLED);
    ASSERT_TRUE(queued(2, 2));
    EXPECT_EQ(wire.Frames().size(), 1u);

    wire.Release();
    ASSERT_TRUE(Ready(wire.WaitForCalls(2)));
    ASSERT_TRUE(queued(2, 1));
    auto lateWrite = write(8);
    ASSERT_TRUE(queued(2, 2));
    auto lateRead = read(9);
    ASSERT_TRUE(queued(3, 2));
    wire.ReleaseAll();
    for (auto *request : {&active, &firstWrite, &firstRead, &secondWrite, &secondRead, &lateWrite, &lateRead}) {
      ASSERT_TRUE(Ready(request->wait_for(2s) == std::future_status::ready));
      EXPECT_TRUE(request->get().ok());
    }
    std::vector<uint8_t> order;
    for (const auto &frame : wire.Frames()) order.push_back(frame.front());
    EXPECT_EQ(order, (std::vector<uint8_t>{1, 3, 4, 6, 7, 8, 9}));
    EXPECT_EQ(wire.PeakInFlight(), 1u);
    EXPECT_TRUE(queued(0, 0));
  }

  void InFlightReadAndAcceptedWritesRemainSerialized() {
    std::stop_source stop;
    const BusTarget target{1, "在途", stop.get_token()};
    uint16_t value = 0;
    auto active = std::async(std::launch::async, [&] { return bus.ReadInputRegister(target, 0, &value); });
    ASSERT_TRUE(Ready(wire.WaitForCalls(1)));
    auto a = std::async(std::launch::async, [&] { return bus.WriteSingleCoil(target, 1, true); });
    auto b = std::async(std::launch::async, [&] { return bus.WriteSingleRegister(target, 2, 10); });
    auto c = std::async(std::launch::async, [&] { return bus.WriteMultipleRegisters(target, 3, {8, 9}); });
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForWaiters(bus, 0, 3));
    stop.request_stop();
    EXPECT_EQ(active.wait_for(0ms), std::future_status::timeout);
    EXPECT_EQ(wire.Frames().size(), 1u);
    wire.Release();
    EXPECT_TRUE(wire.WaitForCalls(2));
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForWaiters(bus, 0, 2));
    wire.ReleaseAll();
    for (auto *call : {&active, &a, &b, &c}) ASSERT_TRUE(Completed(*call));
    EXPECT_TRUE(active.get().ok());
    EXPECT_EQ(value, 1);
    EXPECT_TRUE(a.get().ok());
    EXPECT_TRUE(b.get().ok());
    EXPECT_TRUE(c.get().ok());
    EXPECT_EQ(wire.Frames().size(), 4u);
    EXPECT_EQ(wire.PeakInFlight(), 1u);
  }

  void CloseWaitsForCurrentWriteAndTimeoutReleasesBus() {
    auto write = std::async(std::launch::async, [&] { return bus.WriteSingleRegister(1, 0, 10); });
    ASSERT_TRUE(Ready(wire.WaitForCalls(1)));
    std::promise<void> started;
    auto close = std::async(std::launch::async, [&] {
      started.set_value();
      bus.Close();
    });
    ReleaseBeforeJoin cleanup{wire};
    ASSERT_TRUE(Ready(started.get_future().wait_for(2s) == std::future_status::ready));
    EXPECT_EQ(close.wait_for(50ms), std::future_status::timeout);
    wire.ReleaseAll();
    ASSERT_TRUE(Completed(write));
    ASSERT_TRUE(Completed(close));
    EXPECT_TRUE(write.get().ok());
    close.get();
    ASSERT_TRUE(bus.Open().ok());
    wire.TimeoutNext();
    uint16_t value = 0;
    EXPECT_EQ(bus.ReadHoldingRegister(1, 0, &value).error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
    // 前两笔没有请求返回序号，仍须计入同口顺序，包括超时的一笔。
    BusTarget last{1};
    last.transactionOrder = &orders[1];
    EXPECT_TRUE(bus.ReadHoldingRegister(last, 0, &value).ok());
    EXPECT_EQ(orders[1], 3u);
    EXPECT_EQ(value, 1);
  }

  void RetriesAndWritesPrecedeAllReadsWithoutQuotas() {
    std::vector<std::future<grpc::Status>> requests;
    ReleaseBeforeJoin cleanup{wire};
    requests.push_back(StartRequest(50, false, BusPriority::Normal));
    ASSERT_TRUE(wire.WaitForCalls(1));
    for (uint8_t i = 1; i <= 3; ++i) {
      requests.push_back(StartRequest(40 + i, i == 2, BusPriority::Normal));
      ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, i));
    }
    for (uint8_t i = 1; i <= 9; ++i) {
      requests.push_back(StartRequest(20 + i, false, BusPriority::AgcFeedback));
      ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, i, 3));
    }
    for (uint8_t i = 1; i <= 10; ++i) {
      requests.push_back(StartRequest(i, true, BusPriority::AgcControl));
      ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, i, 9, 3));
    }
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    for (uint8_t i = 11; i <= 12; ++i) {
      requests.push_back(StartRequest(i, true, BusPriority::AgcControl, {}, deadline, true));
      ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, i, 9, 3));
    }
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForWaiters(bus, 11, 13));
    // 站号 50 已在途。排队的两笔重试和十笔首写均须先于所有读。
    wire.Release(12);
    ASSERT_TRUE(wire.WaitForCalls(13));
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcControl), 12u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 0u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::Normal), 1u);
    wire.Release(9);
    ASSERT_TRUE(wire.WaitForCalls(22));
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 9u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::Normal), 1u);
    wire.ReleaseAll();
    for (auto &request : requests) {
      ASSERT_TRUE(Completed(request));
      ASSERT_TRUE(request.get().ok());
    }
    ExpectOrder({50, 11, 12, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 21, 22, 23, 24, 25, 26, 27, 28, 29, 41, 42, 43});
  }

  void FirstFeedbackThenFollowUpsPrecedeNormalTraffic() {
    std::vector<std::future<grpc::Status>> requests;
    ReleaseBeforeJoin cleanup{wire};
    requests.push_back(StartRequest(10, false, BusPriority::Normal));
    ASSERT_TRUE(wire.WaitForCalls(1));
    requests.push_back(StartRequest(11, false, BusPriority::Normal));
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 1));
    requests.push_back(StartRequest(12, true, BusPriority::Normal));
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 2));
    // 交错排入四类回读，逐笔确认已排队，固定同级请求的先后次序。
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    const std::array stages{AgcReadStage::FollowUp, AgcReadStage::UnconfirmedFirst,
                            AgcReadStage::MissingRetry, AgcReadStage::ConfirmedFirst};
    for (uint8_t id = 1; id <= 8; ++id) {
      requests.push_back(StartFeedback(id, stages[(id - 1) % stages.size()], {}, deadline));
      ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, id, 2));
    }
    // 四笔首读和两笔缺测重读完成，站号 1 的补读已在途。新首读和控制写均不能打断该笔补读。
    wire.Release(7);
    ASSERT_TRUE(wire.WaitForCalls(8));
    EXPECT_EQ(wire.Frames().at(7).front(), 1);
    requests.push_back(StartRequest(9, false, BusPriority::AgcFeedback));
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 2, 2));
    requests.push_back(StartRequest(13, true, BusPriority::AgcControl));
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 1, 2, 2));
    wire.ReleaseAll();
    for (auto &request : requests) {
      ASSERT_TRUE(Completed(request));
      ASSERT_TRUE(request.get().ok());
    }
    // 在途补读完成后先让新控制写执行，首读和补读都结束后才恢复普通读写。
    ExpectOrder({10, 4, 8, 2, 6, 3, 7, 1, 13, 9, 5, 11, 12});
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcControl), 1u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 9u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::Normal), 3u);
  }

  void FeedbackStagesReserveTurnsUntilTheNextRequestIsReady() {
    std::array<std::future<grpc::Status>, 7> calls;
    ReleaseBeforeJoin cleanup{wire};
    auto first = bus.beginAgcWrite();
    auto unconfirmed = bus.beginAgcWrite();
    auto measured = bus.beginAgcWrite();
    ASSERT_TRUE(first);
    ASSERT_TRUE(unconfirmed);
    ASSERT_TRUE(measured);
    measured->beginFeedback(AgcReadStage::FollowUp);
    unconfirmed->beginFeedback(AgcReadStage::UnconfirmedFirst);
    calls[1] = StartRequest(1, false, BusPriority::Normal);
    calls[2] = StartFeedback(2, AgcReadStage::FollowUp);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 1, 1));

    // 最后一笔写已确认但尚未发起首读。新到的未确认首读和已排队的补读都必须等待。
    first->beginFeedback(AgcReadStage::ConfirmedFirst);
    calls[3] = StartFeedback(3, AgcReadStage::UnconfirmedFirst);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 2, 1));
    EXPECT_TRUE(wire.Frames().empty());
    wire.ReleaseAll();
    calls[4] = StartFeedback(4, AgcReadStage::ConfirmedFirst);
    ASSERT_TRUE(Completed(calls[4]));
    ASSERT_TRUE(calls[4].get().ok());
    first->beginFeedback(AgcReadStage::MissingRetry);
    ASSERT_TRUE(Completed(calls[3]));
    ASSERT_TRUE(calls[3].get().ok());
    calls[5] = StartFeedback(5, AgcReadStage::MissingRetry);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 2, 1));
    unconfirmed.reset();
    ASSERT_TRUE(Completed(calls[5]));
    ASSERT_TRUE(calls[5].get().ok());
    EXPECT_EQ(wire.Frames().size(), 3u);

    // 缺测设备取得实测，转入补读。已有补读按原顺序放行，普通采集仍等待全部任务退出。
    first->beginFeedback(AgcReadStage::FollowUp);
    ASSERT_TRUE(Completed(calls[2]));
    ASSERT_TRUE(calls[2].get().ok());
    measured.reset();
    calls[6] = StartFeedback(6, AgcReadStage::FollowUp);
    ASSERT_TRUE(Completed(calls[6]));
    ASSERT_TRUE(calls[6].get().ok());
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 1));
    first.reset();
    ASSERT_TRUE(Completed(calls[1]));
    ASSERT_TRUE(calls[1].get().ok());
    ExpectOrder({4, 3, 5, 2, 6, 1});
  }

  void AgcTasksHoldThePortAcrossRetryAndFeedbackGaps() {
    std::array<std::future<grpc::Status>, 10> calls;
    ReleaseBeforeJoin cleanup{wire};
    auto first = bus.beginAgcWrite();
    auto second = bus.beginAgcWrite();
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    // 串口空闲也不能让普通请求直入。停止能撤销轮询，不能撤销已接收的普通写。
    std::stop_source stop;
    calls[1] = StartRequest(1, false, BusPriority::Normal, stop.get_token());
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 1));
    calls[2] = StartRequest(2, true, BusPriority::Normal, stop.get_token());
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 2));
    calls[3] = StartRequest(3, false, BusPriority::Normal);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 3));
    stop.request_stop();
    ASSERT_TRUE(Completed(calls[1]));
    EXPECT_EQ(calls[1].get().error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_TRUE(wire.Frames().empty());

    // 第一台写成功后，第二台仍在写阶段。首读不能在第二台首次写或重试前发出。
    wire.Release();
    calls[4] = StartRequest(4, true, BusPriority::AgcControl);
    ASSERT_TRUE(Completed(calls[4]));
    ASSERT_TRUE(calls[4].get().ok());
    first->beginFeedback();
    first->beginFeedback();
    calls[5] = StartRequest(5, false, BusPriority::AgcFeedback);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 1, 2));
    wire.TimeoutNext();
    wire.Release();
    calls[6] = StartRequest(6, true, BusPriority::AgcControl);
    ASSERT_TRUE(Completed(calls[6]));
    ASSERT_EQ(calls[6].get().error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 1, 2));
    wire.Release();
    calls[7] = StartRequest(7, true, BusPriority::AgcControl, {}, std::chrono::steady_clock::now() + 30s, true);
    ASSERT_TRUE(Completed(calls[7]));
    ASSERT_TRUE(calls[7].get().ok());
    EXPECT_EQ(wire.Frames().size(), 3u);
    second->beginFeedback();
    ASSERT_TRUE(wire.WaitForCalls(4));
    wire.Release();
    ASSERT_TRUE(Completed(calls[5]));
    ASSERT_TRUE(calls[5].get().ok());
    first.reset();

    // 两次回读之间没有帧在途，仍须保留已排队普通读写的顺序。
    calls[9] = StartRequest(9, false, BusPriority::Normal);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 3));
    calls[8] = StartRequest(8, false, BusPriority::AgcFeedback);
    ASSERT_TRUE(wire.WaitForCalls(5));
    wire.ReleaseAll();
    ASSERT_TRUE(Completed(calls[8]));
    ASSERT_TRUE(calls[8].get().ok());
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 3));
    second.reset();
    for (auto id : {2, 3, 9}) {
      ASSERT_TRUE(Completed(calls[id]));
      EXPECT_TRUE(calls[id].get().ok());
    }
    ExpectOrder({4, 6, 7, 5, 8, 2, 3, 9});
  }

  void CloseWaitsForAbandonedWriteAndFinalFeedback() {
    std::promise<void> started;
    std::future<void> close;
    auto failed = bus.beginAgcWrite();
    auto active = bus.beginAgcWrite();
    ASSERT_TRUE(failed);
    ASSERT_TRUE(active);
    active->beginFeedback();
    close = std::async(std::launch::async, [&] {
      started.set_value();
      bus.Close();
    });
    ASSERT_EQ(started.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_EQ(close.wait_for(50ms), std::future_status::timeout);
    failed.reset();
    EXPECT_EQ(close.wait_for(50ms), std::future_status::timeout);
    active->beginFeedback(AgcReadStage::MissingRetry);
    EXPECT_EQ(close.wait_for(50ms), std::future_status::timeout);
    active->beginFeedback(AgcReadStage::FollowUp);
    EXPECT_EQ(close.wait_for(50ms), std::future_status::timeout);
    active.reset();
    ASSERT_TRUE(Completed(close));
    close.get();
    ASSERT_TRUE(bus.Open().ok());
    EXPECT_TRUE(wire.Frames().empty());
  }

  void OnlyPendingAgcTransactionsCanBeSuperseded() {
    std::stop_source superseded;
    const auto token = superseded.get_token();
    orders.fill(99);
    std::array<std::future<grpc::Status>, 12> calls;
    ReleaseBeforeJoin cleanup{wire};
    calls[1] = StartRequest(1, true, BusPriority::AgcControl, token);
    ASSERT_TRUE(wire.WaitForCalls(1));
    calls[2] = StartRequest(2, true, BusPriority::Normal, token);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 1));
    calls[3] = StartRequest(3, false, BusPriority::Normal);
    const auto deadline = std::chrono::steady_clock::now() + 30s;
    calls[4] = StartRequest(4, true, BusPriority::AgcControl, token, deadline);
    calls[6] = StartRequest(6, false, BusPriority::AgcFeedback, token, deadline);
    calls[8] = StartFeedback(8, AgcReadStage::FollowUp, token, deadline);
    calls[9] = StartRequest(9, true, BusPriority::AgcControl, token, deadline, true);
    calls[10] = StartFeedback(10, AgcReadStage::UnconfirmedFirst, token, deadline);
    calls[11] = StartFeedback(11, AgcReadStage::MissingRetry, token, deadline);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 2, 4, 2));
    calls[5] = StartRequest(5, true, BusPriority::AgcControl);
    calls[7] = StartRequest(7, false, BusPriority::AgcFeedback);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 3, 5, 2));
    superseded.request_stop();
    for (auto id : {4, 6, 8, 9, 10, 11}) {
      ASSERT_EQ(calls[id].wait_for(2s), std::future_status::ready);
      EXPECT_EQ(calls[id].get().error_code(), grpc::StatusCode::CANCELLED);
      EXPECT_EQ(orders[id], 0u);
    }
    EXPECT_EQ(calls[1].wait_for(0ms), std::future_status::timeout);
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 1, 1, 2));
    EXPECT_EQ(wire.Frames().size(), 1u);
    wire.TimeoutNext();
    wire.ReleaseAll();
    for (auto id : {1, 2, 3, 5, 7}) ASSERT_TRUE(Completed(calls[id]));
    EXPECT_EQ(calls[5].get().error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
    for (auto id : {1, 2, 3, 7}) EXPECT_TRUE(calls[id].get().ok());
    BusTarget old{12, "过期的多寄存器设点", token, BusPriority::AgcControl};
    old.transactionOrder = &orders[12];
    EXPECT_EQ(bus.WriteMultipleRegisters(old, 10, {1, 2}).error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_EQ(orders[12], 0u);
    ExpectOrder({1, 5, 7, 2, 3});
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcControl), 2u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 1u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::Normal), 2u);
  }

  void AgcDeadlinesWithdrawQueuedRequestsOnly() {
    std::stop_source stop;
    orders.fill(99);
    std::array<std::future<grpc::Status>, 6> calls;
    ReleaseBeforeJoin cleanup{wire};
    const auto deadline = std::chrono::steady_clock::now() + 500ms;
    calls[1] = StartRequest(1, true, BusPriority::AgcControl, {}, deadline);
    ASSERT_TRUE(wire.WaitForCalls(1));
    calls[2] = StartRequest(2, true, BusPriority::AgcControl, stop.get_token(), deadline, true);
    calls[3] = StartRequest(3, false, BusPriority::AgcFeedback, {}, deadline);
    calls[4] = StartRequest(4, false, BusPriority::Normal, {}, deadline);
    calls[5] = StartFeedback(5, AgcReadStage::FollowUp, {}, deadline);
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 1, 2, 1));
    // 保持首笔应答阻塞，带或不带停止令牌的后续有功事务均须自行到期。
    for (auto id : {2, 3, 5}) {
      ASSERT_EQ(calls[id].wait_until(deadline + 1s), std::future_status::ready);
      EXPECT_EQ(calls[id].get().error_code(), grpc::StatusCode::CANCELLED);
      EXPECT_EQ(orders[id], 0u);
    }
    EXPECT_GE(std::chrono::steady_clock::now(), deadline);
    EXPECT_EQ(calls[1].wait_for(0ms), std::future_status::timeout);
    EXPECT_EQ(calls[4].wait_for(0ms), std::future_status::timeout);
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 1));
    wire.ReleaseAll();
    for (auto id : {1, 4}) {
      ASSERT_TRUE(Completed(calls[id]));
      ASSERT_TRUE(calls[id].get().ok());
    }
    // 无需排队时，已经过期的补读也不能发帧或取得序号。
    auto expired = StartFeedback(6, AgcReadStage::FollowUp, {}, deadline);
    EXPECT_EQ(expired.get().error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_EQ(orders[6], 0u);
    ExpectOrder({1, 4});
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcControl), 1u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 0u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::Normal), 1u);
  }

  void NewControlAndManualWriteInvalidateObsoleteFeedback() {
    std::atomic<uint64_t> lastWrite{0};
    uint64_t writeOrder = 0;
    uint64_t readOrder = 99;
    uint16_t sample = 777;
    BusTarget control{7, "有功设点", {}, BusPriority::AgcControl};
    control.lastWriteOrder = &lastWrite;
    control.transactionOrder = &writeOrder;
    BusTarget feedback{7, "关联回读", {}, BusPriority::AgcFeedback};
    feedback.lastWriteOrder = &lastWrite;
    feedback.transactionOrder = &readOrder;

    wire.Release();
    ASSERT_TRUE(bus.WriteSingleRegister(control, 10, 40).ok());
    ASSERT_EQ(writeOrder, 1u);
    ASSERT_EQ(lastWrite.load(), 1u);
    feedback.expectedWriteOrder = writeOrder;
    uint64_t retryOrder = 99;
    auto retry = control;
    retry.transactionOrder = &retryOrder;
    retry.expectedWriteOrder = writeOrder;
    retry.deadline = std::chrono::steady_clock::now() + 30s;

    // 入队时原写序号仍有效，新控制先取到串口，旧回读与重试都要在提交前重新核对。
    std::array<std::future<grpc::Status>, 4> calls;
    ReleaseBeforeJoin cleanup{wire};
    calls[0] = StartRequest(3, false, BusPriority::Normal);
    ASSERT_TRUE(wire.WaitForCalls(2));
    calls[1] = std::async(std::launch::async, [&] { return bus.ReadHoldingRegister(feedback, 20, &sample); });
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 1, 0));
    calls[2] = std::async(std::launch::async, [&] { return bus.WriteSingleRegister(control, 10, 45); });
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 1, 1, 0));
    calls[3] = std::async(std::launch::async, [&] { return bus.WriteSingleRegister(retry, 10, 40); });
    ASSERT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 2, 1, 0));
    EXPECT_EQ(lastWrite.load(), 1u);
    wire.Release();
    ASSERT_TRUE(wire.WaitForCalls(3));
    EXPECT_EQ(lastWrite.load(), 3u);
    wire.ReleaseAll();
    for (auto &call : calls) ASSERT_TRUE(Completed(call));
    ASSERT_TRUE(calls[0].get().ok());
    EXPECT_EQ(orders[3], 2u);
    EXPECT_EQ(calls[1].get().error_code(), grpc::StatusCode::CANCELLED);
    ASSERT_TRUE(calls[2].get().ok());
    EXPECT_EQ(calls[3].get().error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_EQ(retryOrder, 0u);
    EXPECT_EQ(writeOrder, 3u);
    EXPECT_EQ(readOrder, 0u);
    EXPECT_EQ(sample, 777);
    ASSERT_EQ(wire.Frames().size(), 3u);

    // 普通手动写即使携带了已停止的令牌，也不能被撤销。
    feedback.expectedWriteOrder = writeOrder;
    std::stop_source stopped;
    stopped.request_stop();
    BusTarget manual{7, "手动写", stopped.get_token()};
    manual.lastWriteOrder = &lastWrite;
    manual.deadline = std::chrono::steady_clock::now();
    ASSERT_TRUE(bus.WriteSingleRegister(manual, 10, 46).ok());
    ASSERT_EQ(lastWrite.load(), 4u);
    readOrder = 99;
    EXPECT_EQ(bus.ReadHoldingRegister(feedback, 20, &sample).error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_EQ(readOrder, 0u);
    EXPECT_EQ(sample, 777);
    ASSERT_EQ(wire.Frames().size(), 4u);

    // 新设点生效后只接受对应的新回读，回读本身不能改变最后写序号。
    ASSERT_TRUE(bus.WriteSingleRegister(control, 10, 50).ok());
    ASSERT_EQ(writeOrder, 5u);
    feedback.expectedWriteOrder = writeOrder;
    wire.SetReadRegisters({49});
    ASSERT_TRUE(bus.ReadHoldingRegister(feedback, 20, &sample).ok());
    EXPECT_EQ(sample, 49);
    EXPECT_EQ(readOrder, 6u);
    EXPECT_EQ(lastWrite.load(), 5u);
    EXPECT_EQ(wire.PeakInFlight(), 1u);
    EXPECT_EQ(wire.Frames().size(), 6u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcControl), 3u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 1u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::Normal), 2u);

    // 同点序号未变时可以重试，提交后必须切换到重试的新序号才能继续回读。
    retry.retryWrite = true;
    retry.expectedWriteOrder = writeOrder;
    ASSERT_TRUE(bus.WriteSingleRegister(retry, 10, 50).ok());
    ASSERT_EQ(retryOrder, 7u);
    ASSERT_EQ(lastWrite.load(), retryOrder);
    EXPECT_EQ(bus.ReadHoldingRegister(feedback, 20, &sample).error_code(), grpc::StatusCode::CANCELLED);
    EXPECT_EQ(readOrder, 0u);
    feedback.expectedWriteOrder = retryOrder;
    ASSERT_TRUE(bus.ReadHoldingRegister(feedback, 20, &sample).ok());
    EXPECT_EQ(readOrder, 8u);
    EXPECT_EQ(lastWrite.load(), retryOrder);
    EXPECT_EQ(wire.Frames().size(), 8u);
  }

  void MismatchedPriorityStaysInNormalQueue() {
    wire.ReleaseAll();
    uint16_t sample = 0;
    ASSERT_TRUE(bus.ReadHoldingRegister({1, "普通读", {}, BusPriority::AgcControl}, 10, &sample).ok());
    ASSERT_TRUE(bus.WriteSingleRegister({2, "普通写", {}, BusPriority::AgcFeedback}, 10, 42).ok());
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcControl), 0u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::AgcFeedback), 0u);
    EXPECT_EQ(ScheduledBusTestAccess::Submitted(bus, BusPriority::Normal), 2u);
  }

private:
  bool Ready(bool ready) {
    if (!ready) {
      wire.ReleaseAll();
      ScheduledBusTestAccess::WakeIdleBusAfterTimeout(bus);
    }
    return ready;
  }

  bool Completed(auto &call) {
    // 直连超时按真实串口计时，后续请求还需等待迟到帧隔离结束。
    return Ready(call.wait_for(8s) == std::future_status::ready);
  }

  // 单口顺序测试用不同站号标记每笔请求，方便核对真实提交顺序。
  std::future<grpc::Status> StartRequest(uint8_t id, bool write, BusPriority priority, std::stop_token stop = {},
                                         std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max(),
                                         bool retryWrite = false) {
    BusTarget target{id, "调度测试", stop, priority};
    target.deadline = deadline;
    target.retryWrite = retryWrite;
    return StartRequest(target, write);
  }

  std::future<grpc::Status> StartFeedback(uint8_t id, AgcReadStage stage, std::stop_token stop = {},
                                          std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max()) {
    BusTarget target{id, "回读调度测试", stop, BusPriority::AgcFeedback};
    target.deadline = deadline;
    target.readStage = stage;
    return StartRequest(target, false);
  }

  std::future<grpc::Status> StartRequest(BusTarget target, bool write) {
    target.transactionOrder = &orders[target.deviceId];
    return std::async(std::launch::async, [this, target, write] {
      if (write) return bus.WriteSingleRegister(target, 10, 42);
      uint16_t value = 0;
      return bus.ReadInputRegister(target, 20, &value);
    });
  }

  void ExpectOrder(const std::vector<uint8_t> &expected) {
    const auto frames = wire.Frames();
    ASSERT_EQ(frames.size(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
      EXPECT_EQ(frames[i][0], expected[i]);
      EXPECT_EQ(orders[expected[i]], i + 1);
    }
    EXPECT_EQ(wire.PeakInFlight(), 1u);
    EXPECT_TRUE(ScheduledBusTestAccess::WaitForPriorityWaiters(bus, 0, 0, 0));
  }

  std::array<uint64_t, 256> orders{};
  ScheduledBus &bus;
  BlockingRtu &wire;
};

}  // namespace ModbusRTU::test
