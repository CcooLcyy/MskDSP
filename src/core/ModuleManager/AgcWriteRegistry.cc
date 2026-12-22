#include "AgcWriteRegistry.h"

#include <algorithm>
#include <mutex>
#include <string_view>
#include <utility>

namespace mskdsp::agc {
namespace {
using Routes = std::unordered_map<std::string, WriteRoute>;
using Tables = std::unordered_map<uint32_t, WriteTable>;

struct Group {
  Routes writes;
  Routes reads;
  uint64_t revision{};
};
using Groups = std::unordered_map<uint32_t, Group>;

// 所有插件共用 moduleManager 动态库中的这一份状态。锁内只查改值，不回调模块或调用 RPC。
struct Registry {
  std::mutex mutex;
  std::unordered_map<const WriteRouteSource *, Groups> routes;
  std::unordered_map<const WriteTableSource *, Tables> tables;
  uint64_t nextRevision{};

  // 同类模块重叠期间不猜测归属，原实例恢复为唯一来源后也必须重新取版本。
  void invalidateAll() {
    for (auto &[_, groups] : routes) {
      for (auto &[id, group] : groups) group.revision = 0;
    }
  }

  void invalidateDevice(uint32_t deviceId) {
    if (routes.size() != 1) return;
    for (auto &[_, group] : routes.begin()->second) {
      if (group.revision != 0 && std::ranges::any_of(group.writes, [deviceId](const auto &entry) {
            return entry.second.deviceId == deviceId;
          })) {
        group.revision = 0;
      }
    }
  }
};
Registry state;

void indexRoutes(Groups &groups, std::vector<WriteRoute> &routes, Routes Group::*direction) {
  for (auto &route : routes) {
    auto &index = groups[route.groupId].*direction;
    auto [it, inserted] = index.try_emplace(route.groupTag, std::move(route));
    if (!inserted) it->second.deviceId = 0;
  }
}
}  // namespace

WriteRouteSource::~WriteRouteSource() {
  std::lock_guard lock(state.mutex);
  state.routes.erase(this);
}

void WriteRouteSource::Replace(std::vector<WriteRoute> writes, std::vector<WriteRoute> reads) {
  Groups next;
  indexRoutes(next, writes, &Group::writes);
  indexRoutes(next, reads, &Group::reads);
  std::lock_guard lock(state.mutex);
  if (next.empty()) {
    state.routes.erase(this);
    return;
  }
  auto &current = state.routes[this];
  if (state.routes.size() > 1) state.invalidateAll();
  for (auto &[id, group] : next) {
    auto previous = current.find(id);
    if (previous != current.end() && previous->second.writes == group.writes && previous->second.reads == group.reads) {
      group.revision = previous->second.revision;
    }
  }
  current.swap(next);
}

WriteTableSource::~WriteTableSource() {
  std::lock_guard lock(state.mutex);
  if (state.tables.erase(this)) state.invalidateAll();
}

void WriteTableSource::Replace(std::vector<WriteTable> tables) {
  Tables next;
  for (auto &table : tables) {
    auto [it, inserted] = next.try_emplace(table.deviceId, std::move(table));
    if (!inserted) it->second = {};
  }
  std::lock_guard lock(state.mutex);
  if (next.empty()) {
    if (state.tables.erase(this)) state.invalidateAll();
    return;
  }
  auto &current = state.tables[this];
  if (state.tables.size() > 1) state.invalidateAll();
  for (const auto &[id, table] : current) {
    const auto it = next.find(id);
    if (it == next.end() || it->second != table) state.invalidateDevice(id);
  }
  current.swap(next);
}

void WriteTableSource::Upsert(WriteTable table) {
  std::lock_guard lock(state.mutex);
  auto &current = state.tables[this];
  if (state.tables.size() > 1) state.invalidateAll();
  const auto it = current.find(table.deviceId);
  if (it != current.end() && it->second == table) return;
  state.invalidateDevice(table.deviceId);
  current.insert_or_assign(table.deviceId, std::move(table));
}

void WriteTableSource::Erase(uint32_t deviceId) {
  std::lock_guard lock(state.mutex);
  auto it = state.tables.find(this);
  if (it == state.tables.end() || !it->second.erase(deviceId)) return;
  state.invalidateDevice(deviceId);
  if (it->second.empty()) state.tables.erase(it);
}

std::optional<WritePointSnapshot> ResolveWritePoints(uint32_t groupId, const std::vector<WritePointQuery> &queries) {
  if (groupId == 0 || queries.empty()) return std::nullopt;
  std::lock_guard lock(state.mutex);
  if (state.routes.size() != 1 || state.tables.size() != 1) return std::nullopt;
  auto &groups = state.routes.begin()->second;
  const auto found = groups.find(groupId);
  if (found == groups.end()) return std::nullopt;
  auto &group = found->second;
  const auto &tables = state.tables.begin()->second;
  WritePointSnapshot snapshot;
  snapshot.points.reserve(queries.size());
  std::unordered_set<uint32_t> used;
  std::unordered_set<std::string_view> physicalDevices;
  for (const auto &query : queries) {
    if (query.setTag.empty() || query.measurementTag.empty()) return std::nullopt;
    const auto command = group.writes.find(query.setTag);
    const auto measurement = group.reads.find(query.measurementTag);
    if (command == group.writes.end() || measurement == group.reads.end()) return std::nullopt;
    const auto &write = command->second;
    const auto &read = measurement->second;
    if (write.deviceId == 0 || write.deviceId != read.deviceId || !used.insert(write.deviceId).second ||
        write.deviceName.empty() || write.deviceName != read.deviceName || write.deviceTag.empty() ||
        read.deviceTag.empty() || write.deviceTag == read.deviceTag) return std::nullopt;
    const auto table = tables.find(write.deviceId);
    if (table == tables.end() || table->second.deviceName != write.deviceName ||
        !table->second.reads.contains(read.deviceTag)) return std::nullopt;
    const auto &physical = table->second.physicalDevice;
    if (!physical.empty() && !physicalDevices.insert(physical).second) return std::nullopt;
    const auto point = table->second.writes.find(write.deviceTag);
    if (point == table->second.writes.end() || point->second.stepKw <= numeric::Decimal20{} ||
        point->second.minCode >= point->second.maxCode) return std::nullopt;
    snapshot.points.push_back(point->second);
  }
  if (!group.revision) {
    if (++state.nextRevision == 0) ++state.nextRevision;
    group.revision = state.nextRevision;
  }
  snapshot.revision = group.revision;
  return snapshot;
}

bool WritePointsCurrent(uint64_t revision) {
  if (revision == 0) return false;
  std::lock_guard lock(state.mutex);
  return state.routes.size() == 1 && state.tables.size() == 1 &&
      std::ranges::any_of(state.routes.begin()->second, [revision](const auto &entry) {
        return entry.second.revision == revision;
      });
}

}  // namespace mskdsp::agc
