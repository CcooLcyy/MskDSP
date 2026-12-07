#include "CellularDialer.h"

#include <cstdint>
#include <format>
#include <utility>

#include <net/if.h>

#include "CellularIndicator.hpp"
#include "CellularTransport.hpp"
#include "Logger.h"

namespace CellularDialer {
namespace {
namespace Proto = CellularDialerProto;
using Clock = std::chrono::steady_clock;
using IndicatorState = CellularIndicator::State;
using namespace std::chrono_literals;

constexpr char kInterface[] = "ppp0";
constexpr auto kRegistrationTimeout = 45s;
constexpr auto kAddressTimeout = 45s;
constexpr auto kRadioInterval = 10s;
constexpr auto kProbeInterval = 10s;

std::string_view ModeArgument(Proto::NetworkMode mode) {
  switch (mode) {
    case Proto::MODE_SA: return "NR5G-SA";
    case Proto::MODE_NSA: return "NR5G-NSA";
    case Proto::MODE_LTE: return "LTE";
    default: return "AUTO";
  }
}

std::string_view RegistrationCommand(Proto::NetworkMode mode) {
  return mode == Proto::MODE_SA ? "AT+C5GREG?" : "AT+CEREG?";
}

std::string_view RegistrationPrefix(Proto::NetworkMode mode) {
  return mode == Proto::MODE_SA ? "+C5GREG:" : "+CEREG:";
}

std::string_view Trim(std::string_view text) {
  const auto first = text.find_first_not_of(" \t");
  if (first == std::string_view::npos) {
    return {};
  }
  return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

std::string CommandError(std::string_view stage, const AtResponse& response) {
  return response.error.empty() ? std::string(stage) : std::format("{}：{}", stage, response.error);
}

bool AtTransportFailed(const AtResponse& response) {
  return response.errorCode == "AT_PORT_CLOSED" || response.errorCode == "AT_IO_ERROR";
}

std::string PppErrorCode(std::string_view message) {
  constexpr std::string_view marker = "+CME ERROR:";
  const auto offset = message.find(marker);
  if (offset == std::string_view::npos) {
    return {};
  }
  auto code = Trim(message.substr(offset + marker.size()));
  const auto length = code.find_first_not_of("0123456789");
  return std::string(code.substr(0, length));
}

std::optional<bool> ContextActive(const AtResponse& response) {
  if (!response.ok) {
    return std::nullopt;
  }
  auto text = std::string_view(response.text);
  while (!text.empty()) {
    const auto end = text.find_first_of("\r\n");
    const auto line = Trim(text.substr(0, end));
    constexpr std::string_view prefix = "+CGACT:";
    if (line.starts_with(prefix)) {
      const auto fields = Trim(line.substr(prefix.size()));
      const auto comma = fields.find(',');
      if (comma != std::string_view::npos && AtInteger(fields.substr(0, comma)) == 1) {
        const auto state = AtInteger(fields.substr(comma + 1));
        if (state && (*state == 0 || *state == 1)) {
          return *state == 1;
        }
      }
    }
    if (end == std::string_view::npos) {
      break;
    }
    text.remove_prefix(end + 1);
  }
  return std::nullopt;
}

void ReadRadio(AtPort& at, Proto::DialerStatus& status, std::stop_token stopToken) {
  const auto serving = at.Command("AT+QENG=\"servingcell\"", stopToken);
  if (serving.ok) {
    status.set_serving_mode(ParseServingMode(serving.text));
  }
  const auto signal = at.Command("AT+CSQ", stopToken);
  const auto dbm = signal.ok ? ParseSignalDbm(signal.text) : std::nullopt;
  if (dbm) {
    status.set_rssi_dbm(*dbm);
  } else {
    status.clear_rssi_dbm();
  }
}

void ReadOperator(AtPort& at, Proto::DialerStatus& status, std::stop_token stopToken) {
  const auto response = at.Command("AT+COPS?", stopToken);
  const auto line = response.ok ? AtLine(response.text, "+COPS:") : std::nullopt;
  if (!line) {
    return;
  }
  const auto start = line->find('"');
  if (start == std::string_view::npos) {
    return;
  }
  const auto end = line->find('"', start + 1);
  if (end != std::string_view::npos) {
    status.set_operator_name(std::string(line->substr(start + 1, end - start - 1)));
  }
}

bool HasApn(const AtResponse& response, const std::string& apn) {
  if (!response.ok) {
    return false;
  }
  constexpr std::string_view prefix = "+CGDCONT:";
  auto lines = std::string_view(response.text);
  while (!lines.empty()) {
    const auto next = lines.find_first_of("\r\n");
    const auto line = Trim(lines.substr(0, next));
    if (line.starts_with(prefix)) {
      const auto fields = line.substr(prefix.size());
      const auto delimiter = fields.find(',');
      if (delimiter != std::string_view::npos && AtInteger(fields.substr(0, delimiter)) == 1) {
        const auto typeStart = fields.find('"', delimiter + 1);
        if (typeStart == std::string_view::npos) {
          return false;
        }
        const auto typeEnd = fields.find('"', typeStart + 1);
        if (typeEnd == std::string_view::npos) {
          return false;
        }
        const auto type = fields.substr(typeStart + 1, typeEnd - typeStart - 1);
        const auto apnStart = fields.find('"', typeEnd + 1);
        if (apnStart == std::string_view::npos) {
          return false;
        }
        const auto apnEnd = fields.find('"', apnStart + 1);
        return apnEnd != std::string_view::npos && (type == "IP" || type == "IPV4V6") &&
               fields.substr(apnStart + 1, apnEnd - apnStart - 1) == apn;
      }
    }
    if (next == std::string_view::npos) {
      break;
    }
    lines.remove_prefix(next + 1);
  }
  return false;
}
}  // namespace

void CellularDialer::SetPhase(Proto::DialerStatus& status, Proto::DialPhase phase, std::string detail) {
  status.set_phase(phase);
  status.set_detail(std::move(detail));
  Publish(status);
}

FailureKind CellularDialer::ReportFailure(Proto::DialerStatus& status, FailureKind kind,
                                           std::string error, std::string code) {
  status.set_last_error_phase(status.phase());
  status.set_last_error(error);
  status.set_last_error_code(code);
  status.set_last_error_unix_ms(std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::system_clock::now().time_since_epoch()).count());
  status.clear_ipv4();
  status.clear_interface_name();
  if (status.peer_status() != Proto::PEER_NOT_CONFIGURED) {
    status.set_peer_status(Proto::PEER_NOT_CHECKED);
  }
  LOG_WARNING("蜂窝拨号故障，模式={}，阶段={}，错误码={}，原因={}", ModeArgument(status.requested_mode()),
              static_cast<int>(status.phase()), code, error);
  SetPhase(status, Proto::PHASE_ERROR, std::move(error));
  return kind;
}

void CellularDialer::RunSession(const Proto::DialerConfig& config, std::stop_token stopToken) {
  DialPolicy policy;
  CellularIndicator indicator;
  Proto::DialerStatus status;
  status.set_config_revision(config.revision());
  while (!stopToken.stop_requested()) {
    if (if_nametoindex(kInterface) == 0) {
      indicator.Show(IndicatorState::WaitingForIpv4);
    }
    status.set_attempt(status.attempt() + 1);
    status.set_requested_mode(policy.mode());
    status.set_modem_present(false);
    status.set_sim_ready(false);
    status.set_registered(false);
    status.clear_serving_mode();
    status.clear_operator_name();
    status.clear_interface_name();
    status.clear_ipv4();
    status.clear_effective_apn();
    status.clear_rssi_dbm();
    status.set_peer_status(config.probe_address().empty() ? Proto::PEER_NOT_CONFIGURED : Proto::PEER_NOT_CHECKED);

    const auto lastMode = policy.mode();
    const auto failure = DialOnce(config, status, indicator, stopToken);
    if (stopToken.stop_requested()) {
      break;
    }
    if (failure == FailureKind::LinkLost) {
      policy.Connected();
      if (if_nametoindex(kInterface) == 0) {
        indicator.Show(IndicatorState::WaitingForIpv4);
      }
    }
    const auto delay = policy.Fail(failure);
    if (failure == FailureKind::Network && policy.mode() != lastMode) {
      if (lastMode != Proto::MODE_LTE) {
        status.set_fallback_reason(std::format("{} 未建立数据链路：{}", ModeArgument(lastMode),
                                               status.last_error()));
      } else {
        status.clear_fallback_reason();
      }
    }
    SetPhase(status, Proto::PHASE_RETRY_WAIT,
             std::format("{} 秒后尝试 {}", delay.count(), ModeArgument(policy.mode())));
    Wait(stopToken, delay);
  }
  if (if_nametoindex(kInterface) == 0) {
    indicator.Show(IndicatorState::Off);
  }
}

FailureKind CellularDialer::DialOnce(const Proto::DialerConfig& config, Proto::DialerStatus& status,
                                     CellularIndicator& indicator,
                                     std::stop_token stopToken) {
  const auto reportAtFailure = [&](std::string_view stage, const AtResponse& response, FailureKind kind) {
    if (stopToken.stop_requested()) {
      return FailureKind::Local;
    }
    return ReportFailure(status, AtTransportFailed(response) ? FailureKind::Local : kind,
                         CommandError(stage, response), response.errorCode);
  };
  SetPhase(status, Proto::PHASE_WAITING_DEVICE, "查找 RG200U-CN 的控制串口和拨号串口");
  std::string error;
  const auto ports = FindModem(error);
  if (!ports) {
    return ReportFailure(status, FailureKind::Local, std::move(error));
  }
  status.set_modem_present(true);

  // 与原有拨号程序交接时，先检查接口再发任何修改模组状态的 AT 命令。
  if (if_nametoindex(kInterface) != 0) {
    return ReportFailure(status, FailureKind::Local, "ppp0 已存在，蜂窝拨号模块等待接口释放");
  }
  AtPort at;
  if (!at.Open(ports->at, error)) {
    return ReportFailure(status, FailureKind::Local, std::move(error));
  }

  SetPhase(status, Proto::PHASE_CHECKING_SIM, "检查模组和 SIM 卡");
  const auto attention = at.Command("AT", stopToken);
  if (!attention.ok) {
    return reportAtFailure("模组未响应 AT", attention, FailureKind::Local);
  }
  at.Command("ATE0", stopToken);
  at.Command("AT+CMEE=1", stopToken);

  const auto sim = at.Command("AT+CPIN?", stopToken);
  const auto simLine = AtLine(sim.text, "+CPIN:");
  if (!sim.ok || !simLine || Trim(*simLine) != "READY") {
    return reportAtFailure("SIM 卡未就绪", sim, FailureKind::Local);
  }
  status.set_sim_ready(true);

  const auto mode = status.requested_mode();
  const auto modeArgument = ModeArgument(mode);
  SetPhase(status, Proto::PHASE_REGISTERING, std::format("等待 {} 注册", modeArgument));
  const auto preference = at.Command("AT+QNWPREFCFG=\"mode_pref\"", stopToken);
  const auto configuredMode = AtLine(preference.text, "+QNWPREFCFG: \"mode_pref\",");
  if (!preference.ok || !configuredMode || Trim(*configuredMode) != modeArgument) {
    const auto chosen = at.Command(std::format("AT+QNWPREFCFG=\"mode_pref\",{}", modeArgument), stopToken);
    if (!chosen.ok) {
      return reportAtFailure("设置选网模式失败", chosen, FailureKind::Network);
    }
  }

  const auto registrationDeadline = Clock::now() + kRegistrationTimeout;
  AtResponse registration;
  while (!stopToken.stop_requested() && Clock::now() < registrationDeadline) {
    registration = at.Command(RegistrationCommand(mode), stopToken);
    if (AtTransportFailed(registration)) {
      return reportAtFailure("读取注册状态失败", registration, FailureKind::Local);
    }
    if (registration.ok && ParseRegistration(registration.text, RegistrationPrefix(mode)).value_or(false)) {
      status.set_registered(true);
      break;
    }
    Wait(stopToken, 2s);
  }
  if (!status.registered()) {
    return reportAtFailure("蜂窝注册超时", registration, FailureKind::Network);
  }
  ReadOperator(at, status, stopToken);
  ReadRadio(at, status, stopToken);
  SetPhase(status, Proto::PHASE_DIALING, "配置专网 APN 并建立 PPP 数据会话");
  const auto existingApn = at.Command("AT+CGDCONT?", stopToken);
  if (!HasApn(existingApn, config.apn())) {
    const auto apn = at.Command(std::format("AT+CGDCONT=1,\"IP\",\"{}\"", config.apn()), stopToken);
    if (!apn.ok) {
      return reportAtFailure("设置数据上下文失败", apn, FailureKind::Network);
    }
  }
  status.set_effective_apn(config.apn());
  Publish(status);

  if (stopToken.stop_requested()) {
    return FailureKind::Local;
  }
  PppProcess ppp;
  if (!ppp.Start(ports->modem, error)) {
    return ReportFailure(status, FailureKind::Local, std::move(error));
  }
  const auto addressDeadline = Clock::now() + kAddressTimeout;
  while (!stopToken.stop_requested() && Clock::now() < addressDeadline) {
    if (!ppp.IsRunning()) {
      if (ppp.DataConnected() && status.phase() != Proto::PHASE_WAITING_IP) {
        SetPhase(status, Proto::PHASE_WAITING_IP, "PPP 协商已开始，等待 IPv4");
      }
      const auto failure = ppp.LinkFailure() ? FailureKind::Network : FailureKind::Local;
      auto reason = ppp.LastError();
      if (reason.empty()) {
        reason = "PPP 子进程已退出";
      }
      const auto code = PppErrorCode(reason);
      return ReportFailure(status, failure, std::move(reason), code);
    }
    if (ppp.DataConnected() && status.phase() != Proto::PHASE_WAITING_IP) {
      SetPhase(status, Proto::PHASE_WAITING_IP, "模组已进入数据模式，等待 PPP 协商 IPv4");
    }
    const auto ipv4 = ppp.Ipv4();
    if (ipv4) {
      if (stopToken.stop_requested()) {
        return FailureKind::Local;
      }
      status.set_interface_name(kInterface);
      status.set_ipv4(*ipv4);
      LOG_INFO("专网 PPP 已取得 IPv4，当前选网模式={}", modeArgument);
      indicator.Show(IndicatorState::Ipv4Ready);
      SetPhase(status, Proto::PHASE_ONLINE, "PPP 已取得 IPv4");
      return Monitor(config, status, at, ppp, stopToken);
    }
    Wait(stopToken, 250ms);
  }

  if (stopToken.stop_requested()) {
    return FailureKind::Local;
  }
  const auto code = PppErrorCode(ppp.LastError());
  return ReportFailure(status, FailureKind::Network,
                       ppp.DataConnected() ? "等待 PPP 协商 IPv4 超时" : "等待模组进入数传模式超时", code);
}

FailureKind CellularDialer::Monitor(const Proto::DialerConfig& config, Proto::DialerStatus& status, AtPort& at,
                                    PppProcess& ppp, std::stop_token stopToken) {
  PeerMonitor peer;
  int missingAddress = 0;
  int noDataService = 0;
  auto nextRadio = Clock::now();
  auto nextProbe = Clock::now();
  while (!stopToken.stop_requested()) {
    if (!ppp.IsRunning()) {
      const auto error = ppp.LastError();
      return ReportFailure(status, FailureKind::LinkLost, error.empty() ? "PPP 链路已断开" : error,
                           PppErrorCode(error));
    }
    const auto ipv4 = ppp.Ipv4();
    if (!ipv4) {
      if (++missingAddress >= 2) {
        return ReportFailure(status, FailureKind::LinkLost, "ppp0 的 IPv4 地址已丢失");
      }
      Wait(stopToken, 1s);
      continue;
    }
    missingAddress = 0;
    if (*ipv4 != status.ipv4()) {
      status.set_ipv4(*ipv4);
      if (status.peer_status() != Proto::PEER_NOT_CONFIGURED) {
        status.set_peer_status(Proto::PEER_NOT_CHECKED);
      }
      peer = {};
      nextProbe = Clock::now();
    }

    if (Clock::now() >= nextRadio) {
      ReadRadio(at, status, stopToken);
      const auto mode = status.serving_mode() == Proto::MODE_UNSPECIFIED
                            ? status.requested_mode() : status.serving_mode();
      const auto reg = at.Command(RegistrationCommand(mode), stopToken);
      const auto registered = reg.ok ? ParseRegistration(reg.text, RegistrationPrefix(mode)) : std::nullopt;
      if (registered) {
        status.set_registered(*registered);
      }
      const auto context = ContextActive(at.Command("AT+CGACT?", stopToken));
      if (stopToken.stop_requested()) {
        return FailureKind::Local;
      }
      if (registered == false || context == false) {
        if (++noDataService >= 2) {
          return ReportFailure(status, FailureKind::LinkLost, "模组已丢失注册或专网数据会话");
        }
      } else {
        noDataService = 0;
      }
      nextRadio = Clock::now() + kRadioInterval;
    }

    if (!config.probe_address().empty() && Clock::now() >= nextProbe && !stopToken.stop_requested()) {
      const bool reachable = ppp.ProbePeer(config.probe_address(), static_cast<uint16_t>(config.probe_port()), stopToken);
      const auto diagnostics = peer.Observe(reachable);
      if (diagnostics != status.peer_status()) {
        LOG_INFO("专网探测状态更新: {}", static_cast<int>(diagnostics));
        status.set_peer_status(diagnostics);
      }
      nextProbe = Clock::now() + kProbeInterval;
    }
    Publish(status);
    Wait(stopToken, 1s);
  }
  return FailureKind::Local;
}

}  // namespace CellularDialer
