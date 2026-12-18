#include "ModbusRTUScheduledBus.h"

#include <algorithm>
#include <chrono>
#include <optional>

#include "Logger.h"

namespace ModbusRTU {
namespace {

bool expired(const BusTarget& target) {
  return target.deadline != std::chrono::steady_clock::time_point::max() &&
         std::chrono::steady_clock::now() >= target.deadline;
}

bool cancelled(const BusTarget& target) {
  return target.stopToken.stop_requested() || expired(target) ||
         (target.expectedWriteOrder && target.lastWriteOrder &&
          target.lastWriteOrder->load() != target.expectedWriteOrder);
}

}  // 匿名命名空间结束

// 一个任务对应一台设备的本次设点。只在登记、切换阶段和退出时持有串口锁。
class ScheduledBus::ActiveAgcTask final : public AgcTask {
public:
  explicit ActiveAgcTask(ScheduledBus &bus) : bus_(bus) {
    std::lock_guard lock(bus_.mu_);
    ++bus_.activeWrites_;
  }

  ActiveAgcTask(const ActiveAgcTask &) = delete;
  ActiveAgcTask &operator=(const ActiveAgcTask &) = delete;

  void beginFeedback(AgcReadStage stage) override {
    std::lock_guard lock(bus_.mu_);
    if (stage_ == stage) return;
    --countLocked();
    stage_ = stage;
    ++countLocked();
    bus_.wakeNextLocked();
  }

  ~ActiveAgcTask() override {
    std::lock_guard lock(bus_.mu_);
    --countLocked();
    bus_.wakeNextLocked();
  }

private:
  std::size_t &countLocked() {
    if (!stage_) return bus_.activeWrites_;
    return bus_.feedbackStages_[static_cast<std::size_t>(*stage_)].active;
  }

  ScheduledBus &bus_;
  std::optional<AgcReadStage> stage_;
};

std::unique_ptr<AgcTask> ScheduledBus::beginAgcWrite() {
  return std::make_unique<ActiveAgcTask>(*this);
}

std::string_view ScheduledBus::priorityName(BusPriority priority) {
  if (priority == BusPriority::AgcControl) return "有功控制";
  if (priority == BusPriority::AgcFeedback) return "有功反馈";
  return "普通读写";
}

grpc::Status ScheduledBus::Open() {
  std::lock_guard lock(mu_);
  return ensureOpenLocked();
}

grpc::Status ScheduledBus::ensureOpenLocked() {
  if (opened_) return grpc::Status::OK;
  auto status = openTransportLocked();
  opened_ = status.ok();
  if (opened_) reportOnClose_ = true;
  return status;
}

void ScheduledBus::Close() {
  std::unique_lock lock(mu_);
  drained_.wait(lock, [this] {
    return !inFlight_ && !granted_ && !waitingReads_ && !waitingWrites_ && !blockedByAgcLocked(BusPriority::Normal);
  });
  // 直连串口自动重置后仍可能需要释放面板灯位。
  closeTransportLocked();
  opened_ = false;
  if (!reportOnClose_) return;
  reportOnClose_ = false;
  LOG_INFO("ModbusRTU 串口总线已关闭: {}, 有功控制={}, 优先回读={}, 普通读写={}, 最长排队微秒(控制/回读/普通)={}/{}/{}",
           context_, controlCounters_.submitted, feedbackCounters_.submitted, normalCounters_.submitted,
           controlCounters_.longestWaitUs, feedbackCounters_.longestWaitUs, normalCounters_.longestWaitUs);
}

grpc::Status ScheduledBus::Transaction::acquire(BusTarget& target, uint8_t function) {
  if (target.transactionOrder) *target.transactionOrder = 0;
  const bool read = function == 0x01 || function == 0x03 || function == 0x04;
  // 优先级来自业务关联，功能码只用于校验方向。普通写即使收到停止信号也必须排空。
  if (read) {
    if (target.priority != BusPriority::AgcFeedback) {
      target.priority = BusPriority::Normal;
      target.lastWriteOrder = nullptr;
    }
  } else if (target.priority != BusPriority::AgcControl) {
    target.priority = BusPriority::Normal;
    target.stopToken = {};
  }
  if (target.priority == BusPriority::Normal) target.deadline = std::chrono::steady_clock::time_point::max();
  const auto start = std::chrono::steady_clock::now();
  std::unique_lock lock(bus_.mu_);
  if (cancelled(target)) {
    lock.unlock();
    return bus_.cancelledBeforeSend(target);
  }
  // 已授权的请求不能被抢占。即使串口空闲，也不能在写重试和回读的间隙绕过任务阶段。
  if (bus_.inFlight_ || bus_.granted_ || bus_.blockedByAgcLocked(target.priority, target.readStage)) {
    auto &queue = bus_.waitersFor(target);
    const auto ticket = queue.emplace(queue.end());
    auto &waiting = read ? bus_.waitingReads_ : bus_.waitingWrites_;
    ++waiting;
    const auto available = [&] { return bus_.granted_ == &*ticket; };
    const auto withdraw = [&] {
      if (available()) bus_.granted_ = nullptr;
      --waiting;
      queue.erase(ticket);
    };
    try {
      if (target.deadline != std::chrono::steady_clock::time_point::max()) {
        ticket->wait_until(lock, target.stopToken, target.deadline, available);
      } else if (target.stopToken.stop_possible()) {
        ticket->wait(lock, target.stopToken, available);
      } else {
        ticket->wait(lock, available);
      }
    } catch (...) {
      withdraw();
      bus_.wakeNextLocked();
      throw;
    }
    // 被选中、到期与撤销可能同时发生。未获准或已失效的事务让出机会。
    const bool granted = available();
    withdraw();
    if (!granted || cancelled(target)) {
      bus_.wakeNextLocked();
      lock.unlock();
      return bus_.cancelledBeforeSend(target);
    }
  }
  if (target.precedingOrder) *target.precedingOrder = bus_.lastTransactionOrder_;
  bus_.inFlight_ = true;
  acquired_ = true;
  waitUs_ = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
  // 打开失败也交由当前事务的析构函数放行下一笔。
  return bus_.ensureOpenLocked();
}

grpc::Status ScheduledBus::Transaction::commit(const BusTarget& target) {
  std::unique_lock lock(bus_.mu_);
  // 等待线路静默或封装透传请求期间，重试和补读仍可能到期或被新命令撤销。
  if (cancelled(target)) {
    lock.unlock();
    return bus_.cancelledBeforeSend(target);
  }
  auto& counters = bus_.countersFor(target.priority);
  ++counters.submitted;
  counters.longestWaitUs = std::max(counters.longestWaitUs, waitUs_);
  order_ = ++bus_.lastTransactionOrder_;
  if (target.transactionOrder) *target.transactionOrder = order_;
  if (target.lastWriteOrder && target.priority != BusPriority::AgcFeedback) target.lastWriteOrder->store(order_);
  return grpc::Status::OK;
}

ScheduledBus::Transaction::~Transaction() {
  if (!acquired_) return;
  std::lock_guard lock(bus_.mu_);
  bus_.inFlight_ = false;
  bus_.wakeNextLocked();
}

ScheduledBus::Counters &ScheduledBus::countersFor(BusPriority priority) {
  if (priority == BusPriority::AgcControl) return controlCounters_;
  if (priority == BusPriority::AgcFeedback) return feedbackCounters_;
  return normalCounters_;
}

ScheduledBus::Waiters& ScheduledBus::waitersFor(const BusTarget& target) {
  if (target.priority == BusPriority::AgcControl) return target.retryWrite ? retryWaiters_ : controlWaiters_;
  if (target.priority == BusPriority::AgcFeedback) {
    return feedbackStages_[static_cast<std::size_t>(target.readStage)].waiters;
  }
  return normalWaiters_;
}

bool ScheduledBus::blockedByAgcLocked(BusPriority priority, AgcReadStage stage) const {
  if (priority == BusPriority::AgcControl) return false;
  if (activeWrites_ != 0) return true;
  const auto limit = priority == BusPriority::Normal ? feedbackStages_.size() : static_cast<std::size_t>(stage);
  for (std::size_t i = 0; i < limit; ++i) {
    if (feedbackStages_[i].active != 0) return true;
  }
  return false;
}

void ScheduledBus::wakeNextLocked() {
  if (inFlight_ || granted_) return;
  const auto grant = [this](Waiters &waiters) {
    if (waiters.empty()) return false;
    granted_ = &waiters.front();
    granted_->notify_one();
    return true;
  };
  // 同阶段就绪的事务可以继续。即使队列暂空，也要等该阶段的任务全部切换或退出才允许下一级。
  if (grant(retryWaiters_) || grant(controlWaiters_) || activeWrites_ != 0) return;
  for (auto &stage : feedbackStages_) {
    if (grant(stage.waiters) || stage.active != 0) return;
  }
  if (!grant(normalWaiters_)) drained_.notify_all();
}

grpc::Status ScheduledBus::cancelledBeforeSend(const BusTarget& target) const {
  LOG_DEBUG("ModbusRTU 撤销未提交事务: {}, conn_name={}, device_id={}, 类别={}, 重试写={}, 回读阶段={}, 已到期={}, 预期写序号={}",
            context_, target.connName, target.deviceId, priorityName(target.priority), target.retryWrite,
            target.priority == BusPriority::AgcFeedback ? agcReadStageName(target.readStage) : std::string_view("无"),
            expired(target), target.expectedWriteOrder);
  if (target.priority == BusPriority::AgcControl) {
    return {grpc::StatusCode::CANCELLED, "旧有功设点已撤销，未发送串口写请求"};
  }
  if (target.priority == BusPriority::AgcFeedback) {
    return {grpc::StatusCode::CANCELLED, "有功反馈已撤销，未发送串口读请求"};
  }
  return {grpc::StatusCode::CANCELLED, "轮询已停止，未发送串口读请求"};
}

}  // ModbusRTU 命名空间结束
