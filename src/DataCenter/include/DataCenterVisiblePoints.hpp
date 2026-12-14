#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "DataCenterCore.h"
#include "DisplayCursor.hpp"
#include "Logger.h"

namespace DataCenter {
// 服务实例独享。游标仅保存显示视图，不参与采集、发布和配置持久化。
class VisiblePointViews {
  using Clock = std::chrono::steady_clock;
  using Request = DataCenterProto::ReadVisiblePointsRequest;
  using Response = DataCenterProto::ReadVisiblePointsResponse;

  static constexpr size_t kMaxViews = 256;
  static constexpr size_t kMaxViewBytes = 1024 * 1024;
  static constexpr size_t kMaxTotalBytes = 16 * kMaxViewBytes;
  static constexpr auto kIdleLimit = std::chrono::seconds(60);

  struct Sample {
    // 只序列化值本身，保留类型、浮点位模式和精确十进制表示，序号不参与比较。
    std::string value;
    DataCenterProto::Quality quality{};
    std::optional<uint32_t> flags;
    int64_t timestamp{};
  };

  struct View {
    uint32_t connId{};
    bool destination{};
    std::vector<std::string> tags;
    std::vector<std::optional<Sample>> samples;
    std::string cursor;
    Clock::time_point touched;
    size_t bytes{};
  };

public:
  grpc::Status Read(const Request& request, Response* response, const DataCenterCore& core,
                    std::mutex& coreMutex, Clock::time_point now = Clock::now()) {
    response->Clear();
    View view;
    const bool initial = request.cursor().empty();
    if (request.conn_id() == 0 || (!initial && !request.tags().empty())) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "连接编号不能为空，增量请求不能携带标签"};
    }
    if (initial) {
      if (request.tags_size() == 0 || request.tags_size() > 512) {
        return {grpc::StatusCode::INVALID_ARGUMENT, "可见标签数必须为 1 至 512"};
      }
      std::unordered_set<std::string_view> unique;
      for (const auto& tag : request.tags()) {
        if (tag.empty() || !unique.emplace(tag).second) {
          return {grpc::StatusCode::INVALID_ARGUMENT, "可见标签不能为空或重复"};
        }
      }
      view.connId = request.conn_id();
      view.destination = request.destination();
      view.tags.assign(request.tags().begin(), request.tags().end());
      view.samples.resize(view.tags.size());
    } else if (!Take(request, now, view)) {
      response->set_reset_required(true);
      return grpc::Status::OK;
    }

    std::vector<DataCenterProto::VisiblePointChange> points;
    points.reserve(view.tags.size());
    {
      std::lock_guard lock(coreMutex);
      const auto status = core.CopyVisiblePoints(view.connId, view.destination, view.tags, points);
      if (!status.ok()) {
        if (initial || status.error_code() != grpc::StatusCode::NOT_FOUND) return status;
        response->set_reset_required(true);
        return grpc::Status::OK;
      }
    }

    // 预留链表节点和游标字符串的开销，标签和点值按分配容量计入缓存预算。
    view.bytes = sizeof(View) + 128 + view.tags.capacity() * sizeof(std::string) +
                 view.samples.capacity() * sizeof(std::optional<Sample>);
    for (size_t i = 0; i < points.size(); ++i) {
      view.bytes += view.tags[i].capacity();
      auto& previous = view.samples[i];
      auto& point = points[i];
      if (!point.has_value()) {
        if (previous) {
          previous.reset();
          auto* removed = response->add_changes();
          removed->set_index(static_cast<uint32_t>(i));
          removed->set_removed(true);
        }
        continue;
      }
      Sample sample;
      sample.value = point.value().SerializeAsString();
      sample.quality = point.quality();
      if (point.has_quality_flags()) sample.flags = point.quality_flags();
      sample.timestamp = point.ts_ms();
      if (!previous || sample.value != previous->value || sample.quality != previous->quality ||
          sample.flags != previous->flags) {
        *response->add_changes() = std::move(point);
      } else if (sample.timestamp != previous->timestamp) {
        auto* time = response->add_times();
        time->set_index(static_cast<uint32_t>(i));
        time->set_ts_ms(sample.timestamp);
      }
      view.bytes += sample.value.capacity();
      if (view.bytes <= kMaxViewBytes) previous.emplace(std::move(sample));
    }
    if (view.bytes > kMaxViewBytes) {
      LOG_DEBUG("DataCenter 可见点基线超出单视图预算，下次重新拉取: 连接={}, 字节数={}", view.connId, view.bytes);
      return grpc::Status::OK;
    }
    if (initial || !response->changes().empty() || !response->times().empty()) {
      view.cursor = mskdsp::display::NewCursor();
      if (view.cursor.empty()) {
        LOG_WARNING("DataCenter 生成可见点游标失败，下次重新拉取: 连接={}", view.connId);
        return grpc::Status::OK;
      }
    }
    response->set_cursor(view.cursor);
    Store(std::move(view), now);
    return grpc::Status::OK;
  }

private:
  void Expire(Clock::time_point now) {
    while (!views_.empty() && now - views_.front().touched >= kIdleLimit) {
      bytes_ -= views_.front().bytes;
      views_.pop_front();
    }
  }

  // 独占取走旧基线。并发重放同一游标必须重拉，不允许两个响应分别推进同一客户端。
  bool Take(const Request& request, Clock::time_point now, View& view) {
    std::lock_guard lock(mutex_);
    Expire(now);
    const auto it = std::find_if(views_.begin(), views_.end(), [&](const View& candidate) {
      return candidate.cursor == request.cursor() && candidate.connId == request.conn_id() &&
             candidate.destination == request.destination();
    });
    if (it == views_.end()) return false;
    bytes_ -= it->bytes;
    view = std::move(*it);
    views_.erase(it);
    return true;
  }

  void Store(View view, Clock::time_point now) {
    std::lock_guard lock(mutex_);
    Expire(now);
    while (views_.size() >= kMaxViews || bytes_ + view.bytes > kMaxTotalBytes) {
      bytes_ -= views_.front().bytes;
      views_.pop_front();
    }
    // 并发请求的结束顺序可能与开始顺序不同，保持队首最早过期。
    view.touched = views_.empty() ? now : std::max(now, views_.back().touched);
    bytes_ += view.bytes;
    views_.push_back(std::move(view));
  }

  std::mutex mutex_;
  std::list<View> views_;
  size_t bytes_{};
};
}  // namespace DataCenter
