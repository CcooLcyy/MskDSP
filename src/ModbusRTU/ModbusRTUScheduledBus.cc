#include "ModbusRTUScheduledBus.h"

#include <algorithm>
#include <chrono>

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
  drained_.wait(lock, [this] { return !inFlight_ && waitingReads_ == 0 && waitingWrites_ == 0; });
  // 直连串口自动重置后仍可能需要释放面板灯位。
  closeTransportLocked();
  opened_ = false;
  if (!reportOnClose_) return;
  reportOnClose_ = false;
  LOG_INFO("ModbusRTU 串口总线已关闭: {}, 有功控制={}, 关联回读={}, 普通读写={}, 最长排队微秒(控制/回读/普通)={}/{}/{}",
           context_, controlQueue_.submitted, feedbackQueue_.submitted, normalQueue_.submitted,
           controlQueue_.longestWaitUs, feedbackQueue_.longestWaitUs, normalQueue_.longestWaitUs);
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
  // 已经通知的节点还未拿回锁时，新请求也必须排队。
  if (bus_.inFlight_ || bus_.granted_) {
    queued_ = &bus_.queueFor(target.priority);
    const bool followUp = target.priority == BusPriority::AgcFeedback && target.followUpRead;
    auto &queue = followUp ? bus_.followUpWaiters_ : queued_->waiters;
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
    // 被选中、到期与撤销可能同时发生。未获准或已失效的事务让出机会，不消耗额度。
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
  if (queued_) ++queued_->served;
  auto& counters = bus_.queueFor(target.priority);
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

ScheduledBus::WaitQueue& ScheduledBus::queueFor(BusPriority priority) {
  if (priority == BusPriority::AgcControl) return controlQueue_;
  if (priority == BusPriority::AgcFeedback) return feedbackQueue_;
  return normalQueue_;
}

void ScheduledBus::wakeNextLocked() {
  if (inFlight_ || granted_) return;
  WaitQueue *const queues[] = {&controlQueue_, &feedbackQueue_, &normalQueue_};
  const auto grant = [&] {
    for (auto *queue : queues) {
      if (queue->served >= queue->quota) continue;
      // 只在本次授权时选择首读或补读，后来者不能替换已获授权的节点。
      auto &waiters = queue == &feedbackQueue_ && queue->waiters.empty() ? followUpWaiters_ : queue->waiters;
      if (waiters.empty()) continue;
      granted_ = &waiters.front();
      granted_->notify_one();
      return true;
    }
    return false;
  };
  if (grant()) return;
  // 所有非空队列的额度已用完，立即开启下一轮。完全空闲时也重置额度。
  for (auto *queue : queues) queue->served = 0;
  if (!grant()) drained_.notify_all();
}

grpc::Status ScheduledBus::cancelledBeforeSend(const BusTarget& target) const {
  LOG_DEBUG("ModbusRTU 撤销未提交事务: {}, conn_name={}, device_id={}, 类别={}, 补读={}, 已到期={}, 预期写序号={}",
            context_, target.connName, target.deviceId, priorityName(target.priority), target.followUpRead, expired(target), target.expectedWriteOrder);
  if (target.priority == BusPriority::AgcControl) {
    return {grpc::StatusCode::CANCELLED, "旧有功设点已撤销，未发送串口写请求"};
  }
  if (target.priority == BusPriority::AgcFeedback) {
    return {grpc::StatusCode::CANCELLED, "有功反馈已撤销，未发送串口读请求"};
  }
  return {grpc::StatusCode::CANCELLED, "轮询已停止，未发送串口读请求"};
}

}  // ModbusRTU 命名空间结束
