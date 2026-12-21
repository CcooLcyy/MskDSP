#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include <arpa/inet.h>

#include "CellularDialer.pb.h"

namespace CellularDialer {

inline constexpr auto kStatusPoll = std::chrono::seconds(1);
inline constexpr auto kAddressPoll = std::chrono::milliseconds(250);
inline constexpr auto kOnlinePoll = std::chrono::milliseconds(500);

inline std::chrono::milliseconds RemainingWait(std::chrono::steady_clock::time_point deadline,
                                               std::chrono::steady_clock::time_point now) {
  using namespace std::chrono;
  return std::max(milliseconds::zero(), ceil<milliseconds>(deadline - now));
}

// 一次注册查询超时不能重启本制式的总时限。
class RegistrationWindow {
  using Clock = std::chrono::steady_clock;

public:
  static constexpr auto kTimeout = std::chrono::seconds(45);
  explicit RegistrationWindow(Clock::time_point start) : start_(start) {}

  Clock::time_point deadline() const { return start_ + kTimeout; }
  std::chrono::milliseconds QueryTimeout(Clock::time_point now) const {
    return std::min(std::chrono::milliseconds(3000), RemainingWait(deadline(), now));
  }
  std::chrono::milliseconds Elapsed() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start_);
  }

private:
  Clock::time_point start_;
};

enum class FailureKind { Local, PppStartup, Network, LinkLost };

class DialPolicy {
public:
  CellularDialerProto::NetworkMode mode() const { return kModes[modeIndex_]; }

  std::chrono::seconds Fail(FailureKind kind) {
    using namespace std::chrono_literals;
    if (kind == FailureKind::LinkLost) {
      return 0s;
    }
    if (kind == FailureKind::Local) {
      return kStatusPoll;
    }
    if (kind == FailureKind::Network) {
      modeIndex_ = (modeIndex_ + 1) % kModes.size();
      if (modeIndex_ == 0) {
        return 5s;
      }
    }
    // 仅切换制式和组件启动失败需要额外间隔，避免连续创建 PPP 子进程。
    return 2s;
  }

private:
  static constexpr std::array kModes{
      CellularDialerProto::MODE_SA, CellularDialerProto::MODE_NSA, CellularDialerProto::MODE_LTE};
  std::size_t modeIndex_{0};
};

inline bool IsApnAlnum(char ch) {
  return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9');
}

inline std::string ValidateConfig(const CellularDialerProto::DialerConfig& config) {
  const std::string& apn = config.apn();
  if (config.enabled() && apn.empty()) {
    return "启用拨号前请填写专网 APN";
  }
  if (!apn.empty() &&
      (apn.size() > 99 || !IsApnAlnum(apn.front()) || !IsApnAlnum(apn.back()) ||
       !std::all_of(apn.begin(), apn.end(), [](char ch) {
         return IsApnAlnum(ch) || ch == '.' || ch == '-' || ch == '_';
       }))) {
    return "APN 须以字母或数字起止，最长 99 字符，可使用点、连字符和下划线";
  }

  if (config.probe_address().empty() && config.probe_port() == 0) {
    return {};
  }
  if (config.probe_address().empty() || config.probe_port() == 0 || config.probe_port() > 65535) {
    return "专网探测需要同时配置 IPv4 地址与 1 至 65535 的端口";
  }
  in_addr address{};
  if (inet_pton(AF_INET, config.probe_address().c_str(), &address) != 1) {
    return "专网探测地址须为 IPv4";
  }
  const uint32_t first = ntohl(address.s_addr) >> 24;
  if (first == 0 || first == 127 || first >= 224) {
    return "专网探测地址须为可用于现场端点的单播 IPv4";
  }
  return {};
}

inline std::optional<std::string_view> AtLine(std::string_view text, std::string_view prefix) {
  while (!text.empty()) {
    const auto lineEnd = text.find_first_of("\r\n");
    auto line = text.substr(0, lineEnd);
    const auto first = line.find_first_not_of(" \t");
    if (first != std::string_view::npos) {
      line.remove_prefix(first);
      if (line.starts_with(prefix)) {
        return line.substr(prefix.size());
      }
    }
    if (lineEnd == std::string_view::npos) {
      break;
    }
    text.remove_prefix(lineEnd + 1);
  }
  return std::nullopt;
}

inline std::optional<int> AtFieldInteger(std::string_view part) {
  const auto start = part.find_first_not_of(" \t");
  if (start == std::string_view::npos) {
    return std::nullopt;
  }
  part = part.substr(start, part.find_last_not_of(" \t") - start + 1);
  int value = 0;
  const auto result = std::from_chars(part.data(), part.data() + part.size(), value);
  if (result.ec != std::errc{} || result.ptr != part.data() + part.size()) {
    return std::nullopt;
  }
  return value;
}

inline std::optional<int> AtInteger(std::string_view part) {
  const auto start = part.find_first_not_of(" \t");
  if (start == std::string_view::npos) {
    return std::nullopt;
  }
  part.remove_prefix(start);
  return AtFieldInteger(part.substr(0, part.find_first_of(", \t")));
}

inline std::optional<bool> ParseCid1Active(std::string_view text) {
  while (!text.empty()) {
    const auto end = text.find_first_of("\r\n");
    const auto fields = AtLine(text.substr(0, end), "+CGACT:");
    if (fields) {
      const auto comma = fields->find(',');
      if (comma != std::string_view::npos && AtInteger(fields->substr(0, comma)) == 1) {
        const auto state = AtInteger(fields->substr(comma + 1));
        if (state == 0 || state == 1) {
          return *state == 1;
        }
        return std::nullopt;
      }
    }
    if (end == std::string_view::npos) {
      break;
    }
    text.remove_prefix(end + 1);
  }
  return std::nullopt;
}

struct RegistrationRejection {
  int type;
  int code;

  bool operator==(const RegistrationRejection&) const = default;
};

struct RegistrationReply {
  int state;
  std::optional<RegistrationRejection> rejection;

  bool IsRegistered() const { return state == 1 || state == 5; }
  bool operator==(const RegistrationReply&) const = default;
};

// 保留逗号之间的空字段，跳过引号内的逗号。
inline std::optional<std::string_view> TakeAtField(std::string_view& fields) {
  bool quoted = false;
  for (std::size_t i = 0; i < fields.size(); ++i) {
    if (fields[i] == '"') {
      quoted = !quoted;
    }
    if (fields[i] == ',' && !quoted) {
      const auto field = fields.substr(0, i);
      fields.remove_prefix(i + 1);
      return field;
    }
  }
  if (quoted) {
    return std::nullopt;
  }
  const auto field = fields;
  fields = {};
  return field;
}

inline std::optional<RegistrationReply> ParseRegistration(std::string_view text, std::string_view prefix) {
  const auto line = AtLine(text, prefix);
  if (!line) {
    return std::nullopt;
  }
  const auto comma = line->find(',');
  if (comma == std::string_view::npos) {
    return std::nullopt;
  }
  const auto state = AtInteger(line->substr(comma + 1));
  if (!state) {
    return std::nullopt;
  }
  RegistrationReply reply{*state, std::nullopt};
  if (reply.IsRegistered()) {
    return reply;
  }

  // 5GS 在拒绝原因之前比 EPS 多两个 Allowed NSSAI 字段。
  // 部分固件会省略可选组，仅在明确的字段位置读取原因码。
  constexpr std::size_t kEpsCauseTypeIndex = 5;
  constexpr std::size_t kFiveGsCauseTypeIndex = 7;
  const auto causeTypeIndex = prefix == "+C5GREG:" ? kFiveGsCauseTypeIndex : kEpsCauseTypeIndex;
  auto fields = *line;
  for (std::size_t i = 0; i < causeTypeIndex; ++i) {
    if (fields.empty() || !TakeAtField(fields)) {
      return reply;
    }
  }
  const auto type = TakeAtField(fields).and_then(AtFieldInteger);
  const auto code = TakeAtField(fields).and_then(AtFieldInteger);
  if ((type == 0 || type == 1) && code && *code >= 0) {
    reply.rejection = RegistrationRejection{*type, *code};
  }
  return reply;
}

inline CellularDialerProto::NetworkMode ParseServingMode(std::string_view text) {
  namespace Proto = CellularDialerProto;
  // NSA 的一行全是空占位字段时，目前仅能确认 LTE 锚点。
  const auto nsa = AtLine(text, "+QENG: \"NR5G-NSA\",");
  if (nsa && AtInteger(*nsa).value_or(0) > 0) {
    return Proto::MODE_NSA;
  }
  const auto serving = AtLine(text, "+QENG: \"servingcell\",");
  if (serving && serving->find("\"NR5G-SA\"") != std::string_view::npos) {
    return Proto::MODE_SA;
  }
  if ((serving && serving->find("\"LTE\"") != std::string_view::npos) ||
      AtLine(text, "+QENG: \"LTE\",")) {
    return Proto::MODE_LTE;
  }
  if (serving && (serving->find("\"WCDMA\"") != std::string_view::npos ||
                  serving->find("\"GSM\"") != std::string_view::npos)) {
    return Proto::MODE_OTHER;
  }
  return Proto::MODE_UNSPECIFIED;
}

inline std::optional<int> ParseSignalDbm(std::string_view text) {
  const auto line = AtLine(text, "+CSQ:");
  const auto value = line ? AtInteger(*line) : std::nullopt;
  if (!value || *value < 0 || *value > 31) {
    return std::nullopt;
  }
  return -113 + 2 * *value;
}

class PeerMonitor {
public:
  CellularDialerProto::PeerStatus Observe(bool reachable) {
    if (reachable) {
      failures_ = 0;
      state_ = CellularDialerProto::PEER_REACHABLE;
    } else if (failures_ < 2 && ++failures_ == 2) {
      state_ = CellularDialerProto::PEER_UNREACHABLE;
    }
    return state_;
  }

private:
  int failures_{0};
  CellularDialerProto::PeerStatus state_{CellularDialerProto::PEER_NOT_CHECKED};
};

}  // namespace CellularDialer
