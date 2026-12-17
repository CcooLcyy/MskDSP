#pragma once

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "ModbusRTUBus.h"

namespace ModbusRTU {

// 每个直连或透传串口实例独立排队。只在选取、提交和释放事务时持锁，收发期间仍可排队或撤销。
class ScheduledBus : public Bus {
  struct WaitQueue {
    explicit WaitQueue(std::size_t limit) : quota(limit) {}
    const std::size_t quota;
    std::size_t served = 0;
    uint64_t submitted = 0;
    int64_t longestWaitUs = 0;
    std::list<std::condition_variable_any> waiters;
  };

public:
  grpc::Status Open() final;
  void Close() final;

protected:
  explicit ScheduledBus(std::string context) : context_(std::move(context)) {}

  // 从取得串口开始独占本次交互，提交点紧邻各自的底层发送。任何返回路径都释放占用。
  class Transaction {
  public:
    explicit Transaction(ScheduledBus& bus) : bus_(bus) {}
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;
    ~Transaction();

    grpc::Status acquire(BusTarget& target, uint8_t function);
    grpc::Status commit(const BusTarget& target);
    int64_t waitUs() const { return waitUs_; }
    uint64_t order() const { return order_; }

  private:
    ScheduledBus& bus_;
    WaitQueue* queued_ = nullptr;
    int64_t waitUs_ = 0;
    uint64_t order_ = 0;
    bool acquired_ = false;
  };

  static std::string_view priorityName(BusPriority priority);
  // 连续超时重置物理串口时也要与显式打开互斥，重置后下一笔事务会重新打开。
  std::mutex mu_;
  bool opened_ = false;

private:
  friend struct ScheduledBusTestAccess;
  virtual grpc::Status openTransportLocked() = 0;
  virtual void closeTransportLocked() {}
  grpc::Status ensureOpenLocked();
  grpc::Status cancelledBeforeSend(const BusTarget& target) const;
  WaitQueue& queueFor(BusPriority priority);
  void wakeNextLocked();

  const std::string context_;
  WaitQueue controlQueue_{8};
  WaitQueue feedbackQueue_{8};
  // 补读独立排队，仍使用 feedbackQueue_ 的额度、提交计数与等待时间统计。
  std::list<std::condition_variable_any> followUpWaiters_;
  WaitQueue normalQueue_{2};
  // 通知到重新持锁之间保留已选节点，后来者不能抢走它的机会。
  std::condition_variable_any* granted_ = nullptr;
  std::condition_variable drained_;
  std::size_t waitingReads_ = 0;
  std::size_t waitingWrites_ = 0;
  bool inFlight_ = false;
  // 直连超时复位只清除打开状态，最终关闭时仍需汇总本次使用的调度统计。
  bool reportOnClose_ = false;
  uint64_t lastTransactionOrder_ = 0;
};

}  // ModbusRTU 命名空间结束
