#include "ConfigSnapshotInternal.hpp"

#include <arpa/inet.h>

#include <boost/json.hpp>
#include <chrono>
#include <map>
#include <set>

#include "Logger.h"

namespace mskdsp::backup::detail {
namespace {
namespace json = boost::json;

std::string Text(const json::value &value) {
  const auto &s = value.as_string();
  return {s.data(), s.size()};
}

void CheckFile(const json::value &value, bool allowEmpty) {
  const auto &s = value.as_string();
  Require(allowEmpty || !s.empty(), "纵密证书为空");
  if (s.empty()) return;
  const std::string_view text(s.data(), s.size());
  const auto padding = text.ends_with("==") ? 2u : text.ends_with("=") ? 1u : 0u;
  Require(s.size() % 4 == 0 && s.size() / 4 * 3 - padding <= 4u * 1024u * 1024u, "纵密文件长度无效");
  constexpr std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  const std::string_view data(s.data(), s.size() - padding);
  Require(data.find_first_not_of(alphabet) == std::string_view::npos, "纵密文件编码不完整");
  if (padding) {
    const auto mask = padding == 2 ? 15u : 3u;
    Require((alphabet.find(data.back()) & mask) == 0, "纵密文件编码不规范");
  }
}

Vertical EncodeVertical(const json::object &input, bool stale) {
  Require(input.at("version").as_int64() == 1, "采集版本不受支持");
  Vertical info;
  info.addresses = Text(input.at("address_state"));
  info.device = Text(input.at("device_state"));
  Require(info.addresses == "ready" || info.addresses == "missing" || info.addresses == "error", "专网地址状态无效");
  Require(info.device == "ready" || info.device == "unconfigured" || info.device == "unauthorized" ||
              info.device == "unavailable" || info.device == "busy" || info.device == "error" || info.device == "stale",
          "纵密采集状态无效");
  json::array ips;
  const auto &addresses = input.at("addresses").as_array();
  Require(addresses.size() == (info.addresses == "ready" ? 6u : 0u), "纵密地址数量无效");
  for (const auto &item : addresses) {
    const auto address = Text(item);
    in_addr ip{};
    Require(address.find('\0') == std::string::npos && inet_pton(AF_INET, address.c_str(), &ip) == 1,
            "纵密地址不是有效 IPv4");
    ips.emplace_back(address);
  }
  const auto &tables = input.at("tables").as_object();
  const auto &certs = input.at("certificates").as_array();
  json::object files;
  json::array entries;
  if (stale) {
    // 采集器长期未发布的旧快照不能被下一次无人值守上传标成当前值。
    info.addresses = "error";
    info.device = "stale";
    ips.clear();
  } else if (info.device == "ready") {
    Require(tables.size() == 4 && certs.size() <= 1024, "纵密四张表不完整或证书过多");
    for (const char *name : {"network", "routes", "tunnels", "policies"}) {
      CheckFile(tables.at(name), true);
      files.emplace(name, tables.at(name));
    }
    // 目录可能按设备枚举顺序返回。按基本名固定顺序，拒绝重名及额外字段。
    std::map<std::string, const json::value *> ordered;
    std::set<std::string> names;
    for (const auto &cert : certs) {
      const auto &entry = cert.as_object();
      const auto name = Text(entry.at("name"));
      auto lower = name;
      for (char &c : lower) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
      }
      Require(entry.size() == 2 && name.size() <= 122 && name.find("..") == std::string::npos &&
                  lower.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._- ") == std::string::npos &&
                  (lower.ends_with(".cer") || lower.ends_with(".crt") || lower.ends_with(".pem")) &&
                  names.insert(lower).second &&
                  ordered.emplace(name, &entry.at("data")).second, "纵密证书名称不安全或重复");
      CheckFile(entry.at("data"), false);
    }
    for (const auto &[name, data] : ordered) entries.emplace_back(json::object{{"name", name}, {"data", *data}});
    info.sections = static_cast<uint32_t>(4 + entries.size());
  } else {
    Require(tables.empty() && certs.empty(), "未就绪的纵密分区不得包含旧内容");
  }
  if (info.addresses == "ready") ++info.sections;
  json::object output;
  output["version"] = 1;
  output["address_state"] = info.addresses;
  output["addresses"] = std::move(ips);
  output["device_state"] = info.device;
  output["tables"] = std::move(files);
  output["certificates"] = std::move(entries);
  info.encoded = json::serialize(output);
  Require(info.encoded.size() <= kMaximumVertical, "纵密采集内容过大");
  return info;
}

Vertical Incomplete(const char *state) {
  json::object empty{{"version", 1}, {"address_state", "error"}, {"addresses", json::array{}},
                     {"device_state", state}, {"tables", json::object{}}, {"certificates", json::array{}}};
  return EncodeVertical(empty, false);
}

Vertical ReadLatest(const fs::path &dir) {
  try {
    std::string reason;
    const auto bytes = ReadVerticalFile(dir, &reason);
    if (!bytes) return Incomplete("unconfigured");
    const auto parsed = json::parse(*bytes);
    const auto &object = parsed.as_object();
    Require(object.size() == 7, "纵密采集文件字段不完整");
    const auto at = object.at("captured_at").as_int64();
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                         std::chrono::system_clock::now().time_since_epoch()).count();
    auto result = EncodeVertical(object, at < now - 900 || at > now + 60);
    if (result.device == "unauthorized") result.reason = std::move(reason);
    return result;
  } catch (const grpc::Status &) {
    LOG_WARNING("纵密采集文件权限或内容校验失败，仅备份其余业务配置");
  } catch (const std::exception &) {
    LOG_WARNING("无法解析纵密采集文件，仅备份其余业务配置");
  }
  return Incomplete("error");
}
}  // namespace

Vertical DecodeVertical(std::string_view bytes) {
  try {
    auto result = EncodeVertical(json::parse(bytes).as_object(), false);
    Require(result.encoded == bytes, "纵密快照不是标准编码");
    return result;
  } catch (const std::exception &) {
    throw grpc::Status(Code::INVALID_ARGUMENT, "纵密快照格式错误");
  }
}

Image CaptureImage(const fs::path &dir, const Image &raw, Snapshot *metadata) {
  auto result = Project(raw);
  auto extra = ReadLatest(dir);
  if (metadata) {
    metadata->schema_version = result.version();
    metadata->address_state = extra.addresses;
    metadata->device_state = extra.device;
    metadata->device_reason = std::move(extra.reason);
    metadata->section_count = extra.sections;
  }
  result.set_vertical_json(std::move(extra.encoded));
  Require(result.ByteSizeLong() <= kMaximumPayload, "业务与纵密快照合计超过 64 MiB 限制", Code::RESOURCE_EXHAUSTED);
  return result;
}
}  // namespace mskdsp::backup::detail
