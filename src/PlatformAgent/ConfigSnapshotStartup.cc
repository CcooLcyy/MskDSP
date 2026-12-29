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

Names StartupEntries(const Part &part, int slot) {
  if (slot == Boot) return ModulesOf(Startup(part));
  Names names;
  const auto modules = Parse<ModuleManagerProto::ModuleInfos>(part.value());
  for (const auto &module : modules.module_info()) names.push_back(module.module_name());
  return names;
}

std::vector<size_t> DialerPositions(const Image &image, int slot) {
  const auto entries = StartupEntries(image.parts(slot), slot);
  std::vector<size_t> positions;
  for (size_t i = 0; i < entries.size(); ++i) {
    if (entries[i] == "CellularDialer") positions.push_back(i);
  }
  return positions;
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

// 只比较已投影的两个列表，避免把蜂窝模块的增删或相对位置计为业务变化。
bool SameBusinessEntries(const Image &incoming, const Image &current, int slot) {
  const auto entries = [slot](const Part &part) {
    auto names = StartupEntries(part, slot);
    std::erase(names, "CellularDialer");
    return names;
  };
  const auto &a = incoming.parts(slot);
  const auto &b = current.parts(slot);
  if (slot == Modules && a.value().empty() && b.value().empty()) return a.has_value() == b.has_value();
  return entries(a) == entries(b);
}

void DescribeDispatch(const Image &incoming, const Image &current, RestorePlan *plan) {
  const auto &from = current.parts(Dialer);
  const auto &to = incoming.parts(Dialer);
  if (!Equal(from, to)) {
    const char *action = !to.has_value() ? "移除" : (!from.has_value() ? "新增" : "更新");
    plan->dispatch_changes.emplace_back(std::string(action) + "蜂窝拨号配置");
  }
  for (const auto slot : {Modules, Boot}) {
    const auto before = DialerPositions(current, slot);
    const auto after = DialerPositions(incoming, slot);
    const std::string label = slot == Modules ? "上位机记忆的模块列表" : "模块自启列表";
    if (before.empty() != after.empty()) {
      plan->dispatch_changes.emplace_back(label + (after.empty() ? "中移除蜂窝拨号" : "中新增蜂窝拨号"));
    } else if (plan->accepted_scope_mask <= RestoreScope::kDomains &&
               (plan->accepted_scope_mask & RestoreScope::kBusiness) && before != after) {
      plan->dispatch_changes.emplace_back(label + "中调整蜂窝拨号位置");
    }
  }
  plan->network_changed = !plan->dispatch_changes.empty();
}

// 未选业务时只增删蜂窝拨号项。目标业务顺序、模块附加字段、非受管条目和其他本地设置都保留。
void MergeDialerEntries(const Image &incoming, const Image &current, Image *next) {
  const bool remember = !DialerPositions(incoming, Modules).empty();
  const bool remembered = !DialerPositions(current, Modules).empty();
  if (remember != remembered) {
    auto *part = next->mutable_parts(Modules);
    const auto original = Parse<ModuleManagerProto::ModuleInfos>(part->value());
    ModuleManagerProto::ModuleInfos result;
    for (const auto &module : original.module_info()) {
      if (module.module_name() != "CellularDialer") *result.add_module_info() = module;
    }
    if (remember) result.add_module_info()->set_module_name("CellularDialer");
    part->set_value(Encode(result));
  }
  const bool start = !DialerPositions(incoming, Boot).empty();
  const bool started = !DialerPositions(current, Boot).empty();
  if (start == started) return;
  auto *part = next->mutable_parts(Boot);
  auto local = Startup(*part);
  json::array names;
  if (const auto *list = local.if_contains("auto_start_modules")) {
    for (const auto &item : list->as_array()) {
      if (!item.is_string() || item.as_string() != "CellularDialer") names.push_back(item);
    }
  }
  if (start) names.emplace_back("CellularDialer");
  if (!part->has_value()) local["boot_config_mode"] = "UPPER";
  local["auto_start_modules"] = std::move(names);
  part->set_value(json::serialize(local));
}

// 仅替换所选名称在两个列表中的位置。未选项从本机原始记录复制，保留顺序和附加字段。
// 业务明细不控制蜂窝拨号，后者只按专网选择独立增删。
void MergeSelectedStartup(const Image &incoming, const Image &current, Image *next, RestoreScope scope) {
  const auto selected = [scope](std::string_view name) {
    return name == "DataCenter" ? scope.routes() : scope.selects(name);
  };
  const auto names = [&](const Image &image, int slot) {
    auto entries = StartupEntries(image.parts(slot), slot);
    std::erase_if(entries, [&](const auto &name) { return !selected(name); });
    return entries;
  };
  if (scope.startup()) {
    for (int slot : {Modules, Boot}) {
      const auto desired = names(incoming, slot);
      if (desired == names(current, slot)) continue;
      auto *part = next->mutable_parts(slot);
      size_t index = 0;
      if (slot == Modules) {
        const auto original = Parse<ModuleManagerProto::ModuleInfos>(part->value());
        ModuleManagerProto::ModuleInfos result;
        for (const auto &entry : original.module_info()) {
          if (!selected(entry.module_name())) *result.add_module_info() = entry;
          else if (index < desired.size()) result.add_module_info()->set_module_name(desired[index++]);
        }
        while (index < desired.size()) result.add_module_info()->set_module_name(desired[index++]);
        if (result.module_info_size() == 0 && !incoming.parts(slot).has_value()) part->clear_value();
        else part->set_value(Encode(result));
      } else {
        auto local = Startup(*part);
        json::array result;
        if (const auto *list = local.if_contains("auto_start_modules")) {
          for (const auto &entry : list->as_array()) {
            if (!entry.is_string() || !selected(std::string_view(entry.as_string()))) result.push_back(entry);
            else if (index < desired.size()) result.emplace_back(desired[index++]);
          }
        }
        while (index < desired.size()) result.emplace_back(desired[index++]);
        local["boot_config_mode"] = "UPPER";
        local["auto_start_modules"] = std::move(result);
        part->set_value(json::serialize(local));
      }
    }
  }
  if (scope.dispatch()) MergeDialerEntries(incoming, current, next);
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
