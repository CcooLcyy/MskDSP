#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "mskdsp/Decimal20.hpp"

namespace mskdsp::agc {

struct WritePointQuery {
  std::string setTag;
  std::string measurementTag;
};

struct WritePointSpec {
  numeric::Decimal20 stepKw;
  numeric::Decimal20 offsetKw;
  int64_t minCode{};
  int64_t maxCode{};
  bool operator==(const WritePointSpec &) const = default;
};

struct WritePointSnapshot {
  uint64_t revision{};
  std::vector<WritePointSpec> points;
};

// 按查询顺序返回整组快照，无法唯一配对任一成员时不返回部分结果。
std::optional<WritePointSnapshot> ResolveWritePoints(uint32_t groupId, const std::vector<WritePointQuery> &queries);
bool WritePointsCurrent(uint64_t revision);

struct WriteRoute {
  uint32_t groupId{};
  std::string groupTag;
  uint32_t deviceId{};
  std::string deviceName;
  std::string deviceTag;
  uint64_t routeRevision{};
  bool operator==(const WriteRoute &) const = default;
};

struct WriteTable {
  uint32_t deviceId{};
  std::string deviceName;
  std::unordered_map<std::string, WritePointSpec> writes;
  std::unordered_set<std::string> reads;
  // 地址、字节序或物理链路变化时，即使工程倍率相同也不能续用旧轮次。
  uint64_t tableRevision{};
  std::string physicalDevice{};
  uint32_t addressBase{};
  bool operator==(const WriteTable &) const = default;
};

// 两端随模块实例持有，析构时只撤回自己的快照。注册表不保存插件回调。
class WriteRouteSource {
public:
  WriteRouteSource() = default;
  WriteRouteSource(const WriteRouteSource &) = delete;
  WriteRouteSource &operator=(const WriteRouteSource &) = delete;
  ~WriteRouteSource();
  void Replace(std::vector<WriteRoute> writes, std::vector<WriteRoute> reads);
};

class WriteTableSource {
public:
  WriteTableSource() = default;
  WriteTableSource(const WriteTableSource &) = delete;
  WriteTableSource &operator=(const WriteTableSource &) = delete;
  ~WriteTableSource();
  void Replace(std::vector<WriteTable> tables);
  void Upsert(WriteTable table);
  void Erase(uint32_t deviceId);
};

}  // namespace mskdsp::agc
