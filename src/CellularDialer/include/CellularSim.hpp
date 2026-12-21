#pragma once

#include <optional>
#include <string_view>

#include "CellularTransport.hpp"
#include "DialPolicy.hpp"

namespace CellularDialer {

struct SimProblem {
  std::string_view code;
  std::string_view reason;
};

inline std::optional<SimProblem> SimCmeProblem(std::string_view code) {
  static constexpr SimProblem problems[] = {
      {"10", "模组未检测到 SIM 卡"}, {"11", "SIM 卡需要 PIN 码"}, {"12", "SIM 卡需要 PUK 码"},
      {"13", "SIM 卡故障"}, {"14", "SIM 卡忙"}, {"15", "SIM 卡错误"}, {"16", "SIM 卡密码错误"},
      {"17", "SIM 卡需要 PIN2 码"}, {"18", "SIM 卡需要 PUK2 码"}};
  for (const auto& problem : problems) {
    if (code == problem.code) {
      return problem;
    }
  }
  return std::nullopt;
}

// 注册等命令也可能夹带 SIM 通知。只有主动查询 CPIN 时才要求回包包含 READY。
inline std::optional<SimProblem> SimProblemIn(const AtResponse& response, bool requireReady = false) {
  if (response.errorCode.starts_with("AT_")) {
    return std::nullopt;
  }
  if (const auto problem = SimCmeProblem(response.errorCode)) {
    return problem;
  }
  std::optional<std::string_view> state;
  auto text = std::string_view(response.text);
  while (!text.empty()) {
    const auto end = text.find_first_of("\r\n");
    if (const auto line = AtLine(text.substr(0, end), "+CPIN:")) {
      const auto first = line->find_first_not_of(" \t");
      const auto value = first == std::string_view::npos ? std::string_view{}
          : line->substr(first, line->find_last_not_of(" \t") - first + 1);
      if (state && *state != value) {
        return SimProblem{"SIM_STATE_CONFLICT", "收到相互矛盾的 SIM 卡状态，等待复查"};
      }
      state = value;
    }
    if (end == std::string_view::npos) {
      break;
    }
    text.remove_prefix(end + 1);
  }
  if ((!state && (!requireReady || !response.ok)) || state == "READY") {
    return std::nullopt;
  }
  if (state == "NOT READY") {
    return SimProblem{"SIM_NOT_READY", "SIM 卡未就绪"};
  }
  if (state == "SIM PIN") {
    return SimProblem{"SIM_PIN", "SIM 卡需要 PIN 码"};
  }
  if (state == "SIM PUK") {
    return SimProblem{"SIM_PUK", "SIM 卡需要 PUK 码"};
  }
  if (state == "SIM PIN2") {
    return SimProblem{"SIM_PIN2", "SIM 卡需要 PIN2 码"};
  }
  if (state == "SIM PUK2") {
    return SimProblem{"SIM_PUK2", "SIM 卡需要 PUK2 码"};
  }
  return SimProblem{"SIM_STATUS_UNKNOWN", "未取得明确的 SIM 卡状态"};
}

inline bool AtChannelLost(const AtResponse& response) {
  return response.errorCode.starts_with("AT_") && response.errorCode != "AT_TIMEOUT";
}

// 诊断查询和激活命令超时仍可尝试下一次查询。设备失联或卡异常时中止当前步骤。
inline bool MustStopAtSequence(const AtResponse& response) {
  return AtChannelLost(response) || SimProblemIn(response).has_value();
}

}  // namespace CellularDialer
