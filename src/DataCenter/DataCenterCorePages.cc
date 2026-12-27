#include "DataCenterCore.h"

#include <algorithm>
#include <string_view>
#include <tuple>
#include <utility>

namespace DataCenter {
namespace {
using Request = DataCenterProto::QueryPageRequest;
using Response = DataCenterProto::QueryPageResponse;

bool internal(std::string_view module, std::string_view name) {
  return module == "ControlOrchestrator" && name == "control-orchestrator";
}

char foldAscii(char c) {
  return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
}

bool contains(std::string_view text, std::string_view search) {
  return search.empty() || std::search(text.begin(), text.end(), search.begin(), search.end(),
                                      [](char a, char b) { return foldAscii(a) == foldAscii(b); }) != text.end();
}

// 与上位机 String.trim 保持一致。只比较视图，返回标签仍保留原始身份。
std::string_view trimmed(std::string_view text) {
  constexpr std::string_view spaces[] = {
    "\u00a0", "\u1680", "\u2000", "\u2001", "\u2002", "\u2003", "\u2004", "\u2005",
    "\u2006", "\u2007", "\u2008", "\u2009", "\u200a", "\u2028", "\u2029", "\u202f",
    "\u205f", "\u3000", "\ufeff",
  };
  const auto asciiSpace = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
  while (!text.empty()) {
    if (asciiSpace(text.front())) {
      text.remove_prefix(1);
    } else if (asciiSpace(text.back())) {
      text.remove_suffix(1);
    } else {
      if (static_cast<unsigned char>(text.front()) < 128 && static_cast<unsigned char>(text.back()) < 128) break;
      const auto length = text.size();
      for (const auto space : spaces) {
        if (text.starts_with(space)) text.remove_prefix(space.size());
        if (text.ends_with(space)) text.remove_suffix(space.size());
      }
      if (length == text.size()) break;
    }
  }
  return text;
}

// 按有效位数、数字串、原始段长依次比较，无需将长编号转换为整数。
bool naturalTagLess(std::string_view a, std::string_view b) {
  const auto digit = [](char c) { return c >= '0' && c <= '9'; };
  const auto number = [digit](std::string_view &text) {
    size_t length = 0;
    while (length < text.size() && digit(text[length])) ++length;
    const auto raw = text.substr(0, length);
    text.remove_prefix(length);
    const auto value = raw.substr(std::min(length, raw.find_first_not_of('0')));
    return std::tuple{value.size(), value, length};
  };
  while (!a.empty() && !b.empty()) {
    if (digit(a.front()) && digit(b.front())) {
      const auto left = number(a);
      const auto right = number(b);
      if (left != right) return left < right;
    } else {
      if (a.front() != b.front()) return static_cast<unsigned char>(a.front()) < static_cast<unsigned char>(b.front());
      a.remove_prefix(1);
      b.remove_prefix(1);
    }
  }
  return a.empty() && !b.empty();
}

// 只记录与筛选有关的查询和版本。位置索引不保存点值，翻页或轮询时按当前行号取值。
std::string filterKey(const Request &request, const Response &response) {
  auto query = request;
  query.clear_offset();
  query.clear_limit();
  query.DiscardUnknownFields();
  return response.revision() + ":" + query.SerializeAsString();
}

// 已按业务主键排序。无搜索时可整段跳过窗口外的连接标签和监视快照。
class Window {
public:
  Window(const Request &request, Response &response)
      : start_(request.offset()), end_(start_ + request.limit()), response_(response) {}

  bool next() {
    const auto index = response_.total();
    response_.set_total(index + 1);
    return index >= start_ && index < end_;
  }

  template <typename Rows, typename Append>
  void appendSlice(const Rows &rows, Append append) {
    const size_t base = response_.total();
    const size_t end = base + rows.size();
    response_.set_total(static_cast<uint32_t>(end));
    for (auto i = std::max(base, start_); i < std::min(end, end_); ++i) append(rows[i - base]);
  }

private:
  size_t start_;
  size_t end_;
  Response &response_;
};
}  // namespace

grpc::Status DataCenterCore::QueryPage(const Request &request, Response *out) {
  if (!out || request.limit() > 512) return {grpc::StatusCode::INVALID_ARGUMENT, "分页响应为空或长度超过 512"};
  out->Clear();
  std::unordered_set<uint32_t> ids(request.conn_ids().begin(), request.conn_ids().end());
  std::unordered_set<std::string_view> endpointTags;
  for (const auto &tag : request.endpoint_tags()) {
    endpointTags.insert(request.kind() == Request::TAGS ? trimmed(tag) : std::string_view(tag));
  }
  if (ids.contains(0)) return {grpc::StatusCode::INVALID_ARGUMENT, "分页连接编号不能为 0"};
  Window window(request, *out);
  out->set_revision(std::to_string(processStartTimeMs_) + "/" + std::to_string(pages_.revision));
  const auto &search = request.search();

  if (request.kind() == Request::CONNECTIONS || request.kind() == Request::TAGS || request.kind() == Request::MODULES) {
    std::unordered_set<std::string_view> modules;
    std::unordered_set<std::string_view> names(request.conn_names().begin(), request.conn_names().end());
    if (pages_.connectionIds.empty()) {
      for (const auto &[id, _] : connections_) pages_.connectionIds.push_back(id);
      std::sort(pages_.connectionIds.begin(), pages_.connectionIds.end());
    }
    for (auto id : pages_.connectionIds) {
      const auto &conn = connections_.at(id);
      if (request.hide_internal() && internal(conn.module_name(), conn.conn_name())) continue;
      if (request.kind() == Request::MODULES) {
        if (!modules.emplace(conn.module_name()).second) continue;
        out->set_available(out->available() + 1);
        if (contains(conn.module_name(), search) && window.next()) *out->add_connections() = conn;
        continue;
      }
      if (request.kind() == Request::CONNECTIONS) out->set_available(out->available() + 1);
      if (!names.empty() && !names.contains(conn.conn_name())) continue;
      if ((!ids.empty() && !ids.contains(id)) ||
          (!request.module_name().empty() && conn.module_name() != request.module_name())) continue;
      const auto ownerMatches = [&] {
        return search.empty() || contains(conn.module_name() + " " + conn.conn_name() + " " + std::to_string(id), search);
      };
      const auto table = connTagsByKey_.find({conn.module_name(), conn.conn_name()});
      if (request.kind() == Request::CONNECTIONS) {
        if (ownerMatches() && window.next()) {
          auto *row = out->add_connections();
          *row = conn;
          row->set_tag_count(table == connTagsByKey_.end() ? 0u : static_cast<uint32_t>(table->second.size()));
        }
        continue;
      }
      if (table == connTagsByKey_.end()) continue;
      const auto &tags = table->second;
      out->set_available(out->available() + static_cast<uint32_t>(tags.size()));
      const bool ownerMatch = search.empty() || (request.search_owner() && ownerMatches());
      const bool all = endpointTags.empty() && ownerMatch;
      if (all && (request.limit() == 0 || out->total() + tags.size() <= request.offset() ||
                  out->total() >= static_cast<size_t>(request.offset()) + request.limit())) {
        out->set_total(out->total() + static_cast<uint32_t>(tags.size()));
        continue;
      }
      auto [it, inserted] = pages_.tags.try_emplace(id);
      auto &sorted = it->second;
      if (inserted) {
        sorted.assign(tags.begin(), tags.end());
        std::sort(sorted.begin(), sorted.end(), naturalTagLess);
      }
      const auto append = [&](const std::string &tag) {
        auto *point = out->add_points();
        point->set_conn_id(id);
        point->set_module_name(conn.module_name());
        point->set_conn_name(conn.conn_name());
        point->set_tag(tag);
      };
      if (all) {
        window.appendSlice(sorted, append);
      } else {
        for (const auto &tag : sorted) {
          if (!endpointTags.empty() && !endpointTags.contains(trimmed(tag))) continue;
          if ((ownerMatch || contains(tag, search)) && window.next()) append(tag);
        }
      }
    }
    return grpc::Status::OK;
  }

  if (request.kind() == Request::ROUTES) {
    const bool all = ids.empty() && endpointTags.empty() && !request.hide_internal() && !request.src_conn_id() && !request.dst_conn_id() &&
                     request.src_tag().empty() && request.dst_tag().empty() && search.empty();
    if (all && request.limit() == 0) {
      for (const auto &[_, destinations] : routes_) out->set_total(out->total() + static_cast<uint32_t>(destinations.size()));
      out->set_available(out->total());
      return grpc::Status::OK;
    }
    if (pages_.routes.empty()) {
      for (const auto &[src, destinations] : routes_) {
        for (const auto &dst : destinations) pages_.routes.emplace_back(&src, &dst);
      }
      const auto key = [](const auto &row) {
        const auto &[src, dst] = row;
        return std::tie(src->moduleName, src->connName, src->tag, dst->moduleName, dst->connName, dst->tag);
      };
      std::sort(pages_.routes.begin(), pages_.routes.end(), [&](const auto &a, const auto &b) { return key(a) < key(b); });
    }
    const auto append = [&](const auto &row) {
      auto *route = out->add_routes();
      *route->mutable_src() = dumpEndpoint(*row.first);
      *route->mutable_dst() = dumpEndpoint(*row.second);
    };
    if (all) {
      window.appendSlice(pages_.routes, append);
      out->set_available(out->total());
      return grpc::Status::OK;
    }
    auto &filter = pages_.routeFilter;
    const auto key = filterKey(request, *out);
    if (filter.key != key) {
      PageIndex::Filter next;
      next.key = key;
      for (size_t i = 0; i < pages_.routes.size(); ++i) {
        const auto &[src, dst] = pages_.routes[i];
        if (request.hide_internal() && (internal(src->moduleName, src->connName) || internal(dst->moduleName, dst->connName))) continue;
        ++next.available;
        if ((!request.src_tag().empty() && src->tag != request.src_tag()) ||
            (!request.dst_tag().empty() && dst->tag != request.dst_tag())) continue;
        uint32_t srcId = 0;
        uint32_t dstId = 0;
        if (request.src_conn_id() || !search.empty() || !ids.empty()) tryResolveConnId(*src, &srcId);
        if (request.dst_conn_id() || !search.empty() || !ids.empty()) tryResolveConnId(*dst, &dstId);
        const auto matchesEndpoint = [&](uint32_t id, const std::string &tag) {
          return (ids.empty() || ids.contains(id)) && (endpointTags.empty() || endpointTags.contains(tag));
        };
        if (!matchesEndpoint(srcId, src->tag) && !matchesEndpoint(dstId, dst->tag)) continue;
        if ((request.src_conn_id() && srcId != request.src_conn_id()) ||
            (request.dst_conn_id() && dstId != request.dst_conn_id())) continue;
        if (!search.empty() && !contains(src->moduleName + " " + src->connName + " " + src->tag + " " + std::to_string(srcId) +
                                         " " + dst->moduleName + " " + dst->connName + " " + dst->tag + " " + std::to_string(dstId), search)) continue;
        next.positions.push_back(i);
      }
      filter = std::move(next);
    }
    out->set_available(filter.available);
    window.appendSlice(filter.positions, [&](size_t i) { append(pages_.routes[i]); });
    return grpc::Status::OK;
  }

  if (request.kind() != Request::MONITOR) return {grpc::StatusCode::INVALID_ARGUMENT, "未知分页类别"};
  out->set_revision(out->revision() + "/" + std::to_string(pages_.monitorRevision));
  out->set_available(static_cast<uint32_t>(latestByDst_.size()));
  if (pages_.updates.empty()) {
    for (const auto &[_, value] : latestByDst_) pages_.updates.push_back(&value);
    std::sort(pages_.updates.begin(), pages_.updates.end(), [](const auto *a, const auto *b) {
      if (a->dst_conn_id() != b->dst_conn_id()) return a->dst_conn_id() < b->dst_conn_id();
      return a->dst_tag() < b->dst_tag();
    });
  }
  std::unordered_set<uint32_t> owners;
  const auto append = [&](const DataCenterProto::PointUpdate *value) {
    *out->add_updates() = *value;
    for (const auto id : {value->src_conn_id(), value->dst_conn_id()}) {
      if (owners.insert(id).second && connections_.contains(id)) *out->add_connections() = connections_.at(id);
    }
  };
  const auto id = request.either_conn_id();
  if (id == 0 && search.empty()) {
    window.appendSlice(pages_.updates, append);
  } else {
    auto &filter = pages_.monitorFilter;
    const auto key = filterKey(request, *out);
    if (filter.key != key) {
      PageIndex::Filter next;
      next.key = key;
      for (size_t i = 0; i < pages_.updates.size(); ++i) {
        const auto *value = pages_.updates[i];
        if (id && id != value->src_conn_id() && id != value->dst_conn_id()) continue;
        if (!search.empty() && !contains(value->src_tag() + " " + value->dst_tag() + " " + std::to_string(value->src_conn_id()) +
                                         " " + std::to_string(value->dst_conn_id()), search)) continue;
        next.positions.push_back(i);
      }
      filter = std::move(next);
    }
    window.appendSlice(filter.positions, [&](size_t i) { append(pages_.updates[i]); });
  }
  return grpc::Status::OK;
}
}  // namespace DataCenter
