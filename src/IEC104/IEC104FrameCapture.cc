#include "IEC104FrameCapture.h"

#include <chrono>
#include <cstring>
#include <limits>
#include <utility>

namespace IEC104 {
namespace {
constexpr int64_t kSubscribed = std::numeric_limits<int64_t>::max();

int64_t steadyMs() noexcept {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string nextCaptureId() {
  // 不依赖可被对时调整的设备时间作为唯一标识。
  static std::atomic_uint64_t serial{0};
  return std::to_string(std::chrono::system_clock::now().time_since_epoch().count()) + "-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
         std::to_string(serial.fetch_add(1, std::memory_order_relaxed));
}
}  // namespace

bool FrameCapture::Slot::copy(uint64_t sequence, Record& out) noexcept {
  const int index = current.load();
  reading.store(index);
  const bool found = !writing.test() && records[index].sequence == sequence;
  if (found) {
    out = records[index];
  }
  reading.store(-1);
  return found;
}

void FrameCapture::Slot::markMissed(uint64_t sequence) noexcept {
  auto previous = missed.load();
  while (previous < sequence && !missed.compare_exchange_weak(previous, sequence)) {
  }
}

void FrameCapture::Slot::write(uint64_t sequence, const FrameCapture& source, IEC104Proto::FrameEventKind kind,
                               std::span<const uint8_t> apdu, std::string_view detail) noexcept {
  if (records[current.load()].sequence >= sequence) {
    return;
  }
  const int index = reading.load() == 0 ? 1 : 0;
  auto& record = records[index];
  if (apdu.size() > record.payload.size()) {
    markMissed(sequence);
    return;
  }
  record.sequence = sequence;
  record.timestampMs = TimestampMs();
  record.connId = source.connId_;
  record.connName = source.connName_;
  record.kind = kind;
  if (detail.size() > record.payload.size()) {
    detail = "诊断信息超过监看记录长度限制";
  }
  const auto bytes = apdu.empty() ? std::as_bytes(std::span(detail)) : std::as_bytes(apdu);
  record.size = static_cast<uint16_t>(bytes.size());
  if (!bytes.empty()) {
    std::memcpy(record.payload.data(), bytes.data(), bytes.size());
  }
  current.store(index);
}

FrameCapture::FrameCapture() = default;

FrameCapture::FrameCapture(std::chrono::milliseconds resumeWindow) :
    capacity_(kAllQueueCapacity), resumeWindow_(resumeWindow) {}

FrameCapture::FrameCapture(std::shared_ptr<FrameCapture> aggregate, uint32_t connId, std::string connName) :
    aggregate_(std::move(aggregate)), connId_(connId),
    connName_(std::make_shared<const std::string>(std::move(connName))) {}

int64_t FrameCapture::TimestampMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

bool FrameCapture::active() const noexcept {
  const auto deadline = activeUntilMs_.load(std::memory_order_acquire);
  return deadline == kSubscribed || (deadline != 0 && steadyMs() < deadline);
}

bool FrameCapture::HasSubscribers() const noexcept {
  return !closed_.load() && (active() || (aggregate_ && aggregate_->active()));
}

FrameCapture::Subscription::Subscription(std::shared_ptr<FrameCapture> capture) : capture_(std::move(capture)) {}

FrameCapture::Subscription::~Subscription() {
  std::lock_guard lock(capture_->mutex_);
  if (--capture_->subscriberCount_ != 0) {
    return;
  }
  if (capture_->resumeWindow_) {
    const auto duration = capture_->resumeWindow_->count();
    capture_->activeUntilMs_.store(!capture_->closed_ && duration > 0 ? steadyMs() + duration : 0);
    return;
  }
  // 关闭单连接写入入口后，等待已进入的写者退出。仅订阅线程等待，
  // 且此时持有订阅锁，后续订阅不会在释放之前重新打开入口。
  capture_->activeUntilMs_.store(0);
  while (const auto writers = capture_->singleWriters_.load()) {
    capture_->singleWriters_.wait(writers);
  }
  capture_->slots_.reset();
}

IEC104Proto::FrameEvent FrameCapture::Subscription::Ready() const {
  IEC104Proto::FrameEvent ready;
  ready.set_kind(IEC104Proto::FRAME_EVENT_KIND_READY);
  ready.set_timestamp_ms(TimestampMs());
  if (capture_->connName_) {
    ready.set_conn_name(*capture_->connName_);
  }
  if (!capture_->captureId_.empty()) {
    ready.set_capture_id(capture_->captureId_);
    ready.set_sequence(cursor_);
  }
  return ready;
}

std::optional<IEC104Proto::FrameEvent> FrameCapture::Subscription::Read(const std::function<bool()>& stopWaiting) {
  std::unique_lock lock(capture_->mutex_);
  while (!capture_->closed_) {
    const auto latest = capture_->latest_.load();
    if (cursor_ < latest) {
      const uint64_t sequence = cursor_ + 1;
      auto& slot = capture_->slots_[sequence % capture_->capacity_];
      const bool overwritten = latest - cursor_ > capture_->capacity_;
      if (overwritten || slot.missed.load() == sequence) {
        const auto last = overwritten ? latest - capture_->capacity_ : sequence;
        IEC104Proto::FrameEvent event;
        event.set_kind(IEC104Proto::FRAME_EVENT_KIND_DROPPED);
        event.set_timestamp_ms(TimestampMs());
        event.set_dropped_count(last - cursor_);
        event.set_sequence(last);
        event.set_detail(overwritten ? "监看缓冲已覆盖" : "监看采集入口溢出");
        if (capture_->connName_) {
          event.set_conn_name(*capture_->connName_);
        }
        cursor_ = last;
        return event;
      }

      Record record;
      if (slot.copy(sequence, record)) {
        cursor_ = sequence;
        lock.unlock();
        IEC104Proto::FrameEvent event;
        event.set_kind(record.kind);
        event.set_timestamp_ms(record.timestampMs);
        event.set_sequence(sequence);
        event.set_conn_id(record.connId);
        if (record.connName) {
          event.set_conn_name(*record.connName);
        }
        if (record.kind == IEC104Proto::FRAME_EVENT_KIND_RX || record.kind == IEC104Proto::FRAME_EVENT_KIND_TX) {
          event.set_apdu(record.payload.data(), record.size);
        } else {
          event.set_detail(reinterpret_cast<const char*>(record.payload.data()), record.size);
        }
        return event;
      }
      // 较早取号的生产者可能尚未写完。只有确认被覆盖或明确报失时才能跨过它。
    }
    if (stopWaiting()) {
      break;
    }
    // 生产者不持有订阅锁。定时复查处理恰好发生在检查与等待之间的通知及取消。
    capture_->changed_.wait_for(lock, std::chrono::milliseconds(20));
  }
  return std::nullopt;
}

std::unique_ptr<FrameCapture::Subscription> FrameCapture::Subscribe(std::string_view captureId, uint64_t afterSequence) {
  std::lock_guard lock(mutex_);
  if (closed_ || (captureId.empty() && afterSequence != 0)) {
    return nullptr;
  }
  bool resume = !captureId.empty() && captureId == captureId_;
  if (resume && active() && (afterSequence < instanceStart_ || afterSequence > latest_.load())) {
    return nullptr;
  }
  // 先在局部准备好所有资源，若后续分配失败，未启用的缓冲也随之释放。
  auto allocation = slots_ ? nullptr : std::make_unique<Slot[]>(capacity_);
  auto nextId = resumeWindow_ && subscriberCount_ == 0 ? nextCaptureId() : std::string{};
  auto subscription = std::unique_ptr<Subscription>(new Subscription(shared_from_this()));
  if (allocation) {
    slots_ = std::move(allocation);
  }
  ++subscriberCount_;
  // 先恢复采集，再判断原期限，避免检查之后因线程挂起越过续传期仍沿用旧标识。
  const auto previous = activeUntilMs_.exchange(kSubscribed);
  if (resumeWindow_ && previous != kSubscribed && (previous == 0 || steadyMs() >= previous)) {
    captureId_ = std::move(nextId);
    instanceStart_ = latest_.load();
    resume = false;
  }
  subscription->cursor_ = resume ? afterSequence : latest_.load();
  return subscription;
}

void FrameCapture::Publish(IEC104Proto::FrameEventKind kind, std::span<const uint8_t> apdu,
                           std::string_view detail) noexcept {
  if (closed_.load()) {
    return;
  }
  if (aggregate_ && aggregate_->active()) {
    aggregate_->commit(aggregate_->latest_.fetch_add(1) + 1, *this, kind, apdu, detail);
  }
  if (!active()) {
    return;
  }
  if (resumeWindow_) {
    commit(latest_.fetch_add(1) + 1, *this, kind, apdu, detail);
    return;
  }
  // 旧接口在最后一个订阅退出时回收独立缓冲。进入后再次确认入口开启，
  // 与回收侧先关闭入口再读计数配对，确保业务线程从不访问已释放的槽位。
  singleWriters_.fetch_add(1);
  if (activeUntilMs_.load() == kSubscribed) {
    commit(latest_.fetch_add(1) + 1, *this, kind, apdu, detail);
  }
  if (singleWriters_.fetch_sub(1) == 1 && activeUntilMs_.load() == 0) {
    singleWriters_.notify_all();
  }
}

void FrameCapture::commit(uint64_t sequence, const FrameCapture& source, IEC104Proto::FrameEventKind kind,
                          std::span<const uint8_t> apdu, std::string_view detail) noexcept {
  if (latest_.load() - sequence >= capacity_) {
    return;
  }
  auto& slot = slots_[sequence % capacity_];
  if (slot.writing.test_and_set()) {
    // 两个写者占用同一位置意味着已绕过整环。不能等待旧写者，也不能静默跳过末帧。
    slot.markMissed(sequence);
  } else {
    slot.write(sequence, source, kind, apdu, detail);
    slot.writing.clear();
  }
  changed_.notify_all();
}

void FrameCapture::Close() {
  {
    std::lock_guard lock(mutex_);
    closed_ = true;
    activeUntilMs_.store(0, std::memory_order_release);
  }
  changed_.notify_all();
}

}  // namespace IEC104
