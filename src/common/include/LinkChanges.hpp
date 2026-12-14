#pragma once

#include <google/protobuf/repeated_ptr_field.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

#include "DisplayCursor.hpp"

namespace mskdsp::display {
// 每个协议服务保存少量不可变快照。游标指向具体内容，客户端可重放或跳过中间版本。
template <typename Link>
class LinkSnapshots {
  struct Snapshot {
    std::string cursor;
    std::size_t bytes = sizeof(Snapshot);
    std::unordered_map<std::uint32_t, std::string> rows;
  };

public:
  explicit LinkSnapshots(std::size_t maxBytes = 8 * 1024 * 1024) : maxBytes_(maxBytes) {}

  template <typename Response>
  void Build(std::string cursor, const google::protobuf::RepeatedPtrField<Link>& links, Response& response) {
    response.Clear();
    auto current = std::make_shared<Snapshot>();
    for (const auto& link : links) {
      // 编号无法唯一匹配或配置缺失时仍保留原列表语义，避免将不完整的行解释为状态增量。
      if (!link.conn_id() || !link.has_config() || !AddRow(*current, link)) {
        Full(links, response);
        return;
      }
    }

    std::shared_ptr<const Snapshot> previous;
    {
      std::lock_guard lock(mutex_);
      for (const auto& entry : snapshots_) {
        if (entry->cursor == cursor) previous = entry;
      }
      if (previous && previous->rows == current->rows) {
        response.set_cursor(previous->cursor);
        return;
      }
      // 新开页面、多个客户端同一轮读到相同数据时共用快照。
      if (!snapshots_.empty() && snapshots_.back()->rows == current->rows) {
        response.set_cursor(snapshots_.back()->cursor);
      } else {
        current->cursor = NewCursor();
        if (!current->cursor.empty()) {
          while (!snapshots_.empty() &&
                 (snapshots_.size() >= 8 || bytes_ + current->bytes > maxBytes_)) {
            bytes_ -= snapshots_.front()->bytes;
            snapshots_.pop_front();
          }
          bytes_ += current->bytes;
          snapshots_.push_back(current);
          response.set_cursor(current->cursor);
        }
      }
    }

    if (!previous || response.cursor().empty()) {
      Full(links, response);
      return;
    }
    for (const auto& link : links) {
      const auto old = previous->rows.find(link.conn_id());
      if (old == previous->rows.end()) {
        *response.add_links() = link;
        continue;
      }
      if (old->second == current->rows.at(link.conn_id())) continue;

      // 仅在整行发生变化时再比较配置。保留全部非配置字段，包括清零和清空错误。
      auto* change = response.add_links();
      *change = link;
      Link baseline;
      if (baseline.ParseFromString(old->second) &&
          baseline.config().SerializeAsString() == link.config().SerializeAsString()) {
        change->clear_config();
      }
    }
    for (const auto& [id, row] : previous->rows) {
      if (!current->rows.contains(id)) response.add_removed_conn_ids(id);
    }
  }

private:
  bool AddRow(Snapshot& snapshot, const Link& link) const {
    auto [it, added] = snapshot.rows.try_emplace(link.conn_id());
    if (!added || !link.SerializeToString(&it->second)) return false;
    // 按字符串容量加上节点与桶的估算开销计费，避免大量小连接突破预算。
    snapshot.bytes += sizeof(*it) + 4 * sizeof(void*) + it->second.capacity();
    return snapshot.bytes <= maxBytes_;
  }

  template <typename Response>
  static void Full(const google::protobuf::RepeatedPtrField<Link>& links, Response& response) {
    response.set_full(true);
    response.mutable_links()->CopyFrom(links);
  }

  const std::size_t maxBytes_;
  std::mutex mutex_;
  std::deque<std::shared_ptr<const Snapshot>> snapshots_;
  std::size_t bytes_ = 0;
};
}  // namespace mskdsp::display
