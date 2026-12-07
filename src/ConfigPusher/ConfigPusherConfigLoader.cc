#include "ConfigPusherConfigLoader.h"

#include <google/protobuf/util/json_util.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>

#include "Logger.h"
#include "ModbusRTU.pb.h"

namespace ConfigPusher {
namespace {
std::string stripJsonComments(std::string_view input) {
  std::string out;
  out.reserve(input.size());

  bool inString = false;
  bool escape = false;
  bool inLineComment = false;
  bool inBlockComment = false;

  for (size_t i = 0; i < input.size(); ++i) {
    const char c = input[i];

    if (inLineComment) {
      if (c == '\n') {
        inLineComment = false;
        out.push_back(c);
      }
      continue;
    }

    if (inBlockComment) {
      if (c == '*' && i + 1 < input.size() && input[i + 1] == '/') {
        inBlockComment = false;
        ++i;
        continue;
      }
      if (c == '\n') {
        out.push_back(c);
      }
      continue;
    }

    if (inString) {
      out.push_back(c);
      if (escape) {
        escape = false;
        continue;
      }
      if (c == '\\') {
        escape = true;
        continue;
      }
      if (c == '"') {
        inString = false;
      }
      continue;
    }

    if (c == '"') {
      inString = true;
      out.push_back(c);
      continue;
    }

    if (c == '/' && i + 1 < input.size()) {
      const char next = input[i + 1];
      if (next == '/') {
        inLineComment = true;
        ++i;
        continue;
      }
      if (next == '*') {
        inBlockComment = true;
        ++i;
        continue;
      }
    }

    out.push_back(c);
  }

  return out;
}

bool parseHexFunctionCode(std::string_view text, uint32_t *out) {
  if (out == nullptr) {
    return false;
  }
  if (text.size() < 3) {
    return false;
  }
  if (!(text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))) {
    return false;
  }
  uint32_t value = 0;
  for (size_t i = 2; i < text.size(); ++i) {
    const char c = text[i];
    uint32_t digit = 0;
    if (c >= '0' && c <= '9') {
      digit = static_cast<uint32_t>(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = static_cast<uint32_t>(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      digit = static_cast<uint32_t>(c - 'A' + 10);
    } else {
      return false;
    }
    value = (value << 4) | digit;
  }
  *out = value;
  return true;
}

std::optional<int> mapModbusFunctionCode(uint32_t code) {
  if (code == 0x01) {
    return static_cast<int>(ModbusRTUProto::FUNCTION_READ_COILS);
  }
  if (code == 0x03) {
    return static_cast<int>(ModbusRTUProto::FUNCTION_READ_HOLDING_REGISTERS);
  }
  if (code == 0x04) {
    return static_cast<int>(ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS);
  }
  if (code == 0x05) {
    return static_cast<int>(ModbusRTUProto::FUNCTION_WRITE_SINGLE_COIL);
  }
  if (code == 0x06) {
    return static_cast<int>(ModbusRTUProto::FUNCTION_WRITE_SINGLE_REGISTER);
  }
  if (code == 0x10) {
    return static_cast<int>(ModbusRTUProto::FUNCTION_WRITE_MULTIPLE_REGISTERS);
  }
  return std::nullopt;
}

std::string normalizeModbusFunctionCodes(std::string_view input, size_t *outConverted) {
  if (outConverted != nullptr) {
    *outConverted = 0;
  }
  static const std::regex kHexFunctionRegex(R"rx("function"\s*:\s*"((0[xX])[0-9a-fA-F]+)")rx");
  std::string out;
  out.reserve(input.size());

  auto begin = input.begin();
  auto end = input.end();
  std::match_results<std::string_view::const_iterator> match;
  while (std::regex_search(begin, end, match, kHexFunctionRegex)) {
    out.append(begin, match.prefix().second);
    std::string hexText(match[1].first, match[1].second);
    uint32_t code = 0;
    if (!parseHexFunctionCode(hexText, &code)) {
      out.append(match[0].first, match[0].second);
      begin = match.suffix().first;
      continue;
    }
    const auto mapped = mapModbusFunctionCode(code);
    if (mapped.has_value()) {
      out.append("\"function\": ");
      out.append(std::to_string(mapped.value()));
      if (outConverted != nullptr) {
        *outConverted += 1;
      }
    } else {
      LOG_WARNING("ConfigPusher 发现不支持的 ModbusRTU 功能码十六进制写法: {}", hexText);
      out.append(match[0].first, match[0].second);
    }
    begin = match.suffix().first;
  }
  out.append(begin, end);
  return out;
}

bool readFile(const std::filesystem::path &path, std::string *out) {
  if (out == nullptr) {
    return false;
  }
  std::ifstream ifs(path, std::ios::in | std::ios::binary);
  if (!ifs.is_open()) {
    return false;
  }
  std::ostringstream oss;
  oss << ifs.rdbuf();
  *out = oss.str();
  return true;
}

std::optional<std::string> readJsonc(const std::filesystem::path &path, std::string_view configName) {
  std::error_code error;
  const bool exists = std::filesystem::exists(path, error);
  if (error) {
    LOG_ERROR("检查 {} 配置文件失败: {}，原因={}", configName, path.string(), error.message());
    return std::nullopt;
  }
  if (!exists) {
    LOG_INFO("未找到 {} 配置文件: {}", configName, path.string());
    return std::nullopt;
  }

  LOG_INFO("开始读取 {} 配置文件: {}", configName, path.string());
  std::string raw;
  if (!readFile(path, &raw)) {
    LOG_ERROR("读取 {} 配置文件失败: {}", configName, path.string());
    return std::nullopt;
  }
  return stripJsonComments(raw);
}

template <typename Config>
std::optional<Config> parseConfig(const std::string &json, const std::filesystem::path &path,
                                  std::string_view configName) {
  Config config;
  google::protobuf::util::JsonParseOptions options;
  options.ignore_unknown_fields = false;
  auto parseStatus = google::protobuf::util::JsonStringToMessage(json, &config, options);
  if (!parseStatus.ok()) {
    LOG_ERROR("解析 {} 配置失败: {}", configName, parseStatus.ToString());
    return std::nullopt;
  }
  LOG_INFO("{} 配置解析成功: {}", configName, path.string());
  return config;
}
}  // 命名空间结束

std::optional<ConfigPusherProto::Config> LoadConfigFile(const std::filesystem::path &path) {
  auto json = readJsonc(path, "ConfigPusher");
  if (!json) {
    return std::nullopt;
  }
  if (path.filename() == "modbus_rtu.jsonc") {
    size_t converted = 0;
    *json = normalizeModbusFunctionCodes(*json, &converted);
    if (converted > 0) {
      LOG_INFO("ConfigPusher 已将 ModbusRTU 功能码十六进制写法转换为枚举值: 数量={}", converted);
    }
  }
  return parseConfig<ConfigPusherProto::Config>(*json, path, "ConfigPusher");
}

std::optional<ConfigPusherProto::DataCenterConfig> LoadDataCenterConfigFile(const std::filesystem::path &path) {
  auto json = readJsonc(path, "DataCenter");
  if (!json) {
    return std::nullopt;
  }
  return parseConfig<ConfigPusherProto::DataCenterConfig>(*json, path, "DataCenter");
}

std::optional<CellularDialerProto::SetConfigRequest> LoadCellularDialerConfigFile(const std::filesystem::path &path) {
  auto json = readJsonc(path, "蜂窝拨号");
  if (!json) {
    return std::nullopt;
  }

  auto request = parseConfig<CellularDialerProto::SetConfigRequest>(*json, path, "蜂窝拨号");
  if (request && !request->has_config()) {
    LOG_WARNING("蜂窝拨号配置文件缺少 config 对象: {}", path.string());
    return std::nullopt;
  }
  return request;
}
}  // namespace ConfigPusher
