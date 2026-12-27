#pragma once

#include <grpcpp/support/status.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DisplayCursor.hpp"

namespace mskdsp::display {
// IEC104 和 DLT645 未持久化点表版本。实例前缀区分模块重载，序号区分同进程内的替换和重建。
inline std::string NewTableRevision() {
  static const auto prefix = NewCursor();
  static std::atomic<uint64_t> sequence{
      static_cast<uint64_t>(std::chrono::system_clock::now().time_since_epoch().count())};
  return prefix + "-" + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed));
}

inline char FoldAscii(char ch) {
  return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
}

inline std::string PointSearchText(std::string_view text) {
  constexpr std::string_view spaces = " \t\r\n\f\v";
  const auto first = text.find_first_not_of(spaces);
  if (first == std::string_view::npos) return {};
  std::string result(text.substr(first, text.find_last_not_of(spaces) - first + 1));
  std::transform(result.begin(), result.end(), result.begin(), FoldAscii);
  return result;
}

inline bool PointTextContains(std::string_view value, std::string_view search) {
  return search.empty() || std::search(value.begin(), value.end(), search.begin(), search.end(),
      [](char ch, char target) { return FoldAscii(ch) == target; }) != value.end();
}

template <typename Info>
void SetTableCounts(Info *info, std::size_t points, std::size_t blocks, const std::string &revision) {
  info->set_revision(revision);
  info->set_point_count(points);
  info->set_block_count(blocks);
  info->set_total(points);
  info->set_unfiltered_total(points);
}

// 调用方持有链路管理器锁。每个集合只保留最近一次查询的行指针，不复制点位或序列化整表。
// 索引只属于原表，复制、移动点表时丢弃指针。原表就地修改前也必须重置。
template <typename Row>
class PointPageIndex {
public:
  PointPageIndex() = default;
  PointPageIndex(const PointPageIndex &) {}
  PointPageIndex(PointPageIndex &&other) noexcept { other.Reset(); }
  PointPageIndex &operator=(const PointPageIndex &) {
    Reset();
    return *this;
  }
  PointPageIndex &operator=(PointPageIndex &&other) noexcept {
    Reset();
    other.Reset();
    return *this;
  }
  void Reset() {
    filter_.reset();
    rows_.clear();
  }

  // 候选标签窗口直接查现有映射，不扫描整表，也不驱逐浏览中的查询缓存。
  template <typename Query, typename Lookup, typename Before, typename Emit, typename Info>
  static grpc::Status ReadSelection(const Query &page, std::size_t available, Lookup lookup,
                                    Before before, Emit emit, Info *info) {
    if (auto status = Validate(page); !status.ok()) return status;
    const auto &selection = page.selection();
    if (selection.tags_size() > 512) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "点表标签筛选最多 512 项"};
    }
    std::vector<const Row *> selected;
    selected.reserve(selection.tags_size());
    for (const auto &tag : selection.tags()) {
      if (const auto *row = lookup(tag)) selected.push_back(row);
    }
    std::sort(selected.begin(), selected.end(),
        [&](const Row *left, const Row *right) { return before(*left, *right); });
    selected.erase(std::unique(selected.begin(), selected.end()), selected.end());
    return EmitPage(page, selected, available, emit, info);
  }

  template <typename Query, typename ByTag, typename Matches, typename Before, typename Emit, typename Info>
  grpc::Status ReadPoints(const Query &page, const ByTag &points, Matches matches, Before before,
                          Emit emit, Info *info, bool keepOrder = false) {
    if (page.has_selection()) {
      auto lookup = [&](const std::string &tag) -> const Row * {
        const auto it = points.find(tag);
        return it != points.end() && matches(it->second) ? &it->second : nullptr;
      };
      return ReadSelection(page, points.size(), lookup, before, emit, info);
    }
    return Read(page, points, [](const auto &entry) -> const Row & { return entry.second; },
                matches, before, emit, info, keepOrder);
  }

  template <typename Query, typename Rows, typename Project, typename Matches, typename Before,
            typename Emit, typename Info>
  grpc::Status Read(const Query &page, const Rows &rows, Project project, Matches matches, Before before,
                    Emit emit, Info *info, bool keepOrder = false) {
    if (auto status = Validate(page); !status.ok()) return status;
    // 页偏移与长度不参与缓存键。仅序列化少量查询参数，保留可选枚举的零值存在性。
    auto condition = page;
    condition.clear_offset();
    condition.clear_limit();
    condition.DiscardUnknownFields();
    auto key = condition.SerializeAsString();
    if (!filter_ || *filter_ != key) {
      Reset();
      rows_.reserve(rows.size());
      for (const auto &entry : rows) {
        const Row &row = project(entry);
        if (matches(row)) rows_.push_back(&row);
      }
      if (!keepOrder) {
        std::sort(rows_.begin(), rows_.end(),
            [&](const Row *left, const Row *right) { return before(*left, *right); });
      }
      filter_ = std::move(key);
    }
    return EmitPage(page, rows_, rows.size(), emit, info);
  }

private:
  template <typename Query>
  static grpc::Status Validate(const Query &page) {
    if (page.limit() == 0 || page.limit() > 1000) {
      return {grpc::StatusCode::INVALID_ARGUMENT, "点表分页大小必须为 1 至 1000"};
    }
    if (!page.sort().empty() && page.sort() != "ascend" && page.sort() != "descend") {
      return {grpc::StatusCode::INVALID_ARGUMENT, "点表排序方向无效"};
    }
    return grpc::Status::OK;
  }

  template <typename Query, typename Emit, typename Info>
  static grpc::Status EmitPage(const Query &page, const std::vector<const Row *> &rows,
                               std::size_t available, Emit emit, Info *info) {
    const auto start = std::min<std::size_t>(page.offset(), rows.size());
    const auto count = std::min<std::size_t>(page.limit(), rows.size() - start);
    for (std::size_t i = 0; i < count; ++i) emit(*rows[start + i]);
    info->set_offset(page.offset());
    info->set_unfiltered_total(available);
    info->set_total(rows.size());
    return grpc::Status::OK;
  }

  std::optional<std::string> filter_;
  std::vector<const Row *> rows_;
};
}  // namespace mskdsp::display
