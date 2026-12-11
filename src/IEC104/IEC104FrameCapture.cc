#include "IEC104FrameCapture.h"

#include <algorithm>
#include <chrono>
#include <new>
#include <utility>

namespace IEC104 {

int64_t FrameCapture::TimestampMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

FrameCapture::Subscription::Subscription(std::shared_ptr<FrameCapture> capture) :
    capture_(std::move(capture)),
    nextSequence_(capture_->nextSequence_),
    observedMisses_(capture_->missedPublications_.load(std::memory_order_relaxed)) {}

FrameCapture::Subscription::~Subscription() {
  std::lock_guard lock(capture_->mutex_);
  if (capture_->subscriberCount_.fetch_sub(1, std::memory_order_relaxed) == 1) {
    capture_->events_.clear();
  }
}

std::optional<IEC104Proto::FrameEvent> FrameCapture::Subscription::Read(const std::function<bool()>& stopWaiting) {
  std::unique_lock lock(capture_->mutex_);
  while (!capture_->closed_) {
    const auto oldestSequence = capture_->nextSequence_ - capture_->events_.size();
    const auto missedPublications = capture_->missedPublications_.load(std::memory_order_relaxed);
    const auto nextAvailable = std::max(nextSequence_, oldestSequence);
    const auto dropped = (missedPublications - observedMisses_) + (nextAvailable - nextSequence_);
    observedMisses_ = missedPublications;
    nextSequence_ = nextAvailable;
    if (dropped != 0) {
      IEC104Proto::FrameEvent event;
      event.set_kind(IEC104Proto::FRAME_EVENT_KIND_DROPPED);
      event.set_timestamp_ms(TimestampMs());
      event.set_dropped_count(dropped);
      return event;
    }
    if (nextSequence_ < capture_->nextSequence_) {
      return capture_->events_[nextSequence_++ - oldestSequence];
    }
    if (stopWaiting()) {
      break;
    }
    // 取消及争锁丢弃无需等待下一个完整报文才可被观察到。
    capture_->changed_.wait_for(lock, std::chrono::milliseconds(100));
  }
  return std::nullopt;
}

std::unique_ptr<FrameCapture::Subscription> FrameCapture::Subscribe() {
  std::lock_guard lock(mutex_);
  if (closed_) {
    return nullptr;
  }
  auto subscription = std::unique_ptr<Subscription>(new Subscription(shared_from_this()));
  subscriberCount_.fetch_add(1, std::memory_order_relaxed);
  return subscription;
}

void FrameCapture::Publish(IEC104Proto::FrameEventKind kind, std::span<const uint8_t> apdu,
                           std::string_view detail) noexcept {
  if (!HasSubscribers()) {
    return;
  }
  {
    std::unique_lock lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock()) {
      missedPublications_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
    if (closed_ || !HasSubscribers()) {
      return;
    }
    try {
      IEC104Proto::FrameEvent event;
      event.set_kind(kind);
      event.set_timestamp_ms(TimestampMs());
      if (!apdu.empty()) {
        event.set_apdu(apdu.data(), apdu.size());
      }
      if (!detail.empty()) {
        event.set_detail(detail.data(), detail.size());
      }
      events_.push_back(std::move(event));
      ++nextSequence_;
      if (events_.size() > kQueueCapacity) {
        events_.pop_front();
      }
    } catch (const std::bad_alloc&) {
      missedPublications_.fetch_add(1, std::memory_order_relaxed);
      return;
    }
  }
  changed_.notify_all();
}

void FrameCapture::Close() {
  {
    std::lock_guard lock(mutex_);
    closed_ = true;
    events_.clear();
  }
  changed_.notify_all();
}

}  // namespace IEC104
