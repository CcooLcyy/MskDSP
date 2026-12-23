#include "ConfigSnapshotInternal.hpp"

#include <algorithm>
#include <boost/json.hpp>
#include <set>
#include <vector>

#include "ModuleManager.pb.h"

namespace mskdsp::backup::detail {
namespace {
namespace json = boost::json;
using Names = std::vector<std::string>;

json::object Startup(const Part &part) {
  if (!part.has_value()) return {};
  json::parse_options options;
  options.allow_comments = true;
  boost::system::error_code error;
  auto value = json::parse(part.value(), error, {}, options);
  Require(!error && value.is_object(), "模块自启配置不是有效的 JSONC 对象");
  return std::move(value.as_object());
}

Names ModulesOf(const json::object &startup) {
  Names modules;
  const auto *list = startup.if_contains("auto_start_modules");
  if (!list) return modules;
  Require(list->is_array(), "模块自启列表格式不正确");
  std::set<std::string> seen;
  for (const auto &entry : list->as_array()) {
    // 模块管理器跳过空项、类型错误项和已下线插件，同名模块只启动一次。
    if (!entry.is_string() || entry.as_string().empty()) continue;
    std::string name(entry.as_string());
    if (name != "ConfigPusher" && seen.insert(name).second) modules.push_back(std::move(name));
  }
  return modules;
}

void SaveStartup(Part *part, const Names &modules, json::object object = {}) {
  json::array names;
  for (const auto &name : modules) names.emplace_back(name);
  object["boot_config_mode"] = "UPPER";
  object["auto_start_modules"] = std::move(names);
  part->set_value(json::serialize(object));
}

bool HasDialer(const Image &image) {
  const auto list = ModulesOf(Startup(image.parts(Boot)));
  return std::find(list.begin(), list.end(), "CellularDialer") != list.end();
}

bool RemembersDialer(const Part &part) {
  const auto modules = Parse<ModuleManagerProto::ModuleInfos>(part.value());
  for (const auto &module : modules.module_info())
    if (module.module_name() == "CellularDialer") return true;
  return false;
}
}  // namespace

bool Included(std::string_view name) {
  constexpr std::array<std::string_view, 13> names{
      "DataCenter", "MQTTManager", "IEC104", "ModbusRTU", "ModbusTCP", "DLT645", "AGC",
      "AVC", "Calc", "ControlOrchestrator", "BoardIO", "DeviceInfo", "CellularDialer"};
  return std::find(names.begin(), names.end(), name) != names.end();
}

bool KeepLocalModule(std::string_view name, bool includeNetwork) {
  return name != "ConfigPusher" && (!Included(name) || (!includeNetwork && name == "CellularDialer"));
}

bool BootNetworkChanged(const Image &incoming, const Image &current) {
  return HasDialer(incoming) != HasDialer(current) ||
         RemembersDialer(incoming.parts(Modules)) != RemembersDialer(current.parts(Modules));
}

void ProjectStartup(Part *startup) {
  // 文件缺失、无显式列表与空列表均由管理器按数据库中已有的配置补充启动业务模块。
  auto names = ModulesOf(Startup(*startup));
  std::erase_if(names, [](const auto &name) { return !Included(name); });
  SaveStartup(startup, names);
}

void MergeStartup(const Image &incoming, const Image &current, bool includeNetwork, Image *next) {
  if (Equal(incoming.parts(Boot), current.parts(Boot))) return;
  auto names = ModulesOf(Startup(incoming.parts(Boot)));
  auto previous = ModulesOf(Startup(current.parts(Boot)));
  const auto skip = [includeNetwork](const auto &name) {
    return !Included(name) || (!includeNetwork && name == "CellularDialer");
  };
  std::erase_if(names, skip);
  std::erase_if(previous, skip);
  if (names == previous) return;

  // 只有本机旧文件能提供排除项和额外字段。不可导入来源机的任意模块或参数。
  auto *part = next->mutable_parts(Boot);
  auto local = Startup(*part);
  const auto original = ModulesOf(local);
  for (size_t i = 0; i < original.size(); ++i) {
    if (KeepLocalModule(original[i], includeNetwork))
      names.insert(names.begin() + std::min(i, names.size()), original[i]);
  }
  SaveStartup(part, names, std::move(local));
}
}  // namespace mskdsp::backup::detail
