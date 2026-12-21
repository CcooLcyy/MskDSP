#include "CellularDialer.h"

#include <algorithm>
#include <cstdint>
#include <format>
#include <optional>
#include <utility>

#include <net/if.h>

#include "CellularIndicator.hpp"
#include "CellularSim.hpp"
#include "CellularTransport.hpp"
#include "Logger.h"
#include "PppMonitor.hpp"

namespace CellularDialer {
namespace {
namespace Proto = CellularDialerProto;
using Clock = std::chrono::steady_clock;
using IndicatorState = CellularIndicator::State;
using namespace std::chrono_literals;

constexpr char kInterface[] = "ppp0";
constexpr auto kActivationTimeout = 45s;
constexpr auto kAddressTimeout = 45s;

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

std::string_view RegistrationStateName(int state) {
  switch (state) {
    case 0: return "未注册";
    case 1: return "本地网络已注册";
    case 2: return "正在搜网或尝试注册";
    case 3: return "注册被拒";
    case 4: return "注册状态未知";
    case 5: return "漫游网络已注册";
    case 8: return "仅限紧急服务";
    default: return "未识别注册状态";
  }
}

std::string DescribeRegistration(const std::optional<RegistrationReply>& reply) {
  if (!reply) {
    return "未取得有效注册状态";
  }
  auto description = std::format("状态码={}，状态={}", reply->state, RegistrationStateName(reply->state));
  if (reply->rejection) {
    description += std::format("，拒绝类型={}，拒绝原因码={}", reply->rejection->type, reply->rejection->code);
  }
  return description;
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

void ClearRadioSnapshot(Proto::DialerStatus& status) {
  status.set_sim_ready(false);
  status.set_registered(false);
  status.clear_serving_mode();
  status.clear_operator_name();
  status.clear_effective_apn();
  status.clear_rssi_dbm();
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

std::optional<AtResponse> ReadRadio(AtPort& at, Proto::DialerStatus& status, std::stop_token stopToken) {
  const auto serving = at.Command("AT+QENG=\"servingcell\"", stopToken);
  if (MustStopAtSequence(serving)) {
    return serving;
  }
  if (serving.ok) {
    status.set_serving_mode(ParseServingMode(serving.text));
  }
  const auto signal = at.Command("AT+CSQ", stopToken);
  if (MustStopAtSequence(signal)) {
    return signal;
  }
  const auto dbm = signal.ok ? ParseSignalDbm(signal.text) : std::nullopt;
  if (dbm) {
    status.set_rssi_dbm(*dbm);
  } else {
    status.clear_rssi_dbm();
  }
  return std::nullopt;
}

std::optional<AtResponse> ReadOperator(AtPort& at, Proto::DialerStatus& status, std::stop_token stopToken) {
  const auto response = at.Command("AT+COPS?", stopToken);
  if (MustStopAtSequence(response)) {
    return response;
  }
  const auto line = response.ok ? AtLine(response.text, "+COPS:") : std::nullopt;
  if (!line) {
    return std::nullopt;
  }
  const auto start = line->find('"');
  if (start == std::string_view::npos) {
    return std::nullopt;
  }
  const auto end = line->find('"', start + 1);
  if (end != std::string_view::npos) {
    status.set_operator_name(std::string(line->substr(start + 1, end - start - 1)));
  }
  return std::nullopt;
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

void RecoverSharedPort(const ModemPort& port) {
  std::string error;
  const auto current = FindModem(error);
  if (!current || *current != port || if_nametoindex(kInterface) != 0) {
    LOG_WARNING("跳过拨号串口恢复，设备实例已变化或 ppp0 仍被占用，串口={}", port.node);
    return;
  }
  const auto recovered = AtPort::RecoverCommandMode(port);
  if (recovered.ok) {
    LOG_INFO("拨号串口已恢复 AT 命令模式，串口={}", port.node);
  } else {
    LOG_WARNING("拨号串口未能恢复 AT 命令模式，串口={}，原因={}", port.node, recovered.error);
  }
}
}  // namespace

void CellularDialer::SetPhase(Proto::DialerStatus& status, Proto::DialPhase phase, std::string detail) {
  status.set_phase(phase);
  status.set_detail(std::move(detail));
  Publish(status);
}

FailureKind CellularDialer::ReportFailure(Proto::DialerStatus& status, FailureKind kind,
                                           std::string error, std::string code) {
  const auto now = Clock::now();
  if (kind != FailureKind::Local || status.phase() != status.last_error_phase() ||
      error != status.last_error() || code != status.last_error_code() || now >= nextFailureLog_) {
    LOG_WARNING("蜂窝拨号故障，模式={}，阶段={}，错误码={}，原因={}", ModeArgument(status.requested_mode()),
                static_cast<int>(status.phase()), code, error);
    nextFailureLog_ = now + 60s;
  }
  if (kind == FailureKind::LinkLost) {
    ClearRadioSnapshot(status);
  }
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
  SetPhase(status, Proto::PHASE_ERROR, std::move(error));
  return kind;
}

FailureKind CellularDialer::ReportSimFailure(Proto::DialerStatus& status, std::string_view error,
                                              std::string_view code) {
  ClearRadioSnapshot(status);
  status.set_phase(Proto::PHASE_CHECKING_SIM);
  return ReportFailure(status, FailureKind::Local, std::string(error), std::string(code));
}

void CellularDialer::RunSession(const Proto::DialerConfig& config, AtRecoveryCooldown& recoveryCooldown,
                                std::stop_token stopToken) {
  DialPolicy policy;
  CellularIndicator indicator;
  Proto::DialerStatus status;
  status.set_config_revision(config.revision());
  while (!stopToken.stop_requested()) {
    const auto started = Clock::now();
    if (if_nametoindex(kInterface) == 0) {
      indicator.Show(IndicatorState::WaitingForIpv4);
    }
    status.set_attempt(status.attempt() + 1);
    status.set_requested_mode(policy.mode());
    status.set_modem_present(false);
    ClearRadioSnapshot(status);
    status.clear_interface_name();
    status.clear_ipv4();
    status.set_peer_status(config.probe_address().empty() ? Proto::PEER_NOT_CONFIGURED : Proto::PEER_NOT_CHECKED);

    const auto lastMode = policy.mode();
    const auto failure = DialOnce(config, status, indicator, recoveryCooldown, stopToken);
    if (stopToken.stop_requested()) {
      break;
    }
    const auto delay = policy.Fail(failure);
    if (failure == FailureKind::Network && policy.mode() != lastMode) {
      LOG_INFO("蜂窝拨号准备切换制式，轮次={}，当前制式={}，下一制式={}，等待秒={}，原因={}",
               status.attempt(), ModeArgument(lastMode), ModeArgument(policy.mode()), delay.count(), status.last_error());
      if (lastMode != Proto::MODE_LTE) {
        status.set_fallback_reason(std::format("{} 未建立数据链路：{}", ModeArgument(lastMode),
                                               status.last_error()));
      } else {
        status.clear_fallback_reason();
      }
    }
    const auto now = Clock::now();
    const auto retryAt = (failure == FailureKind::Local ? started : now) + delay;
    if (retryAt > now) {
      auto detail = failure == FailureKind::Local
                        ? "等待下一次本地检查"
                        : std::format("{} 秒后尝试 {}", delay.count(), ModeArgument(policy.mode()));
      SetPhase(status, Proto::PHASE_RETRY_WAIT, std::move(detail));
      Wait(stopToken, RemainingWait(retryAt, Clock::now()));
    }
  }
  if (if_nametoindex(kInterface) == 0) {
    indicator.Show(IndicatorState::Off);
  }
}

FailureKind CellularDialer::DialOnce(const Proto::DialerConfig& config, Proto::DialerStatus& status,
                                     CellularIndicator& indicator, AtRecoveryCooldown& recoveryCooldown,
                                     std::stop_token stopToken) {
  const auto reportAtFailure = [&](std::string_view stage, const AtResponse& response, FailureKind kind) {
    if (stopToken.stop_requested()) {
      return FailureKind::Local;
    }
    if (const auto problem = SimProblemIn(response)) {
      return ReportSimFailure(status, problem->reason, problem->code);
    }
    if (AtChannelLost(response)) {
      ClearRadioSnapshot(status);
      kind = FailureKind::Local;
    }
    return ReportFailure(status, kind, CommandError(stage, response), response.errorCode);
  };
  SetPhase(status, Proto::PHASE_WAITING_DEVICE, "查找 RG200U-CN 的控制和拨号串口");
  std::string error;
  const auto port = FindModem(error);
  if (!port) {
    return ReportFailure(status, FailureKind::Local, std::move(error));
  }
  status.set_modem_present(true);

  // 与原有拨号程序交接时，先检查接口再发任何修改模组状态的 AT 命令。
  if (if_nametoindex(kInterface) != 0) {
    return ReportFailure(status, FailureKind::Local, "ppp0 已存在，蜂窝拨号模块等待接口释放");
  }
  AtPort at;
  if (!at.Open(port->node, error)) {
    return ReportFailure(status, FailureKind::Local, std::move(error));
  }

  SetPhase(status, Proto::PHASE_CHECKING_SIM, "检查模组和 SIM 卡");
  const auto attention = at.PrepareDialing(*port, recoveryCooldown, stopToken);
  if (!attention.ok) {
    return reportAtFailure("模组未响应 AT", attention, FailureKind::Local);
  }
  for (const auto command : {"ATE0", "AT+CMEE=1"}) {
    const auto setup = at.Command(command, stopToken);
    if (!setup.ok) {
      return reportAtFailure("初始化 AT 通道失败", setup, FailureKind::Local);
    }
  }

  const auto checkSim = [&] {
    if (!status.sim_ready()) {
      SetPhase(status, Proto::PHASE_CHECKING_SIM, "检查 SIM 卡就绪状态");
    }
    const auto sim = at.WaitForSim(stopToken, [&] { return at.CanControl(*port); }, [&](const AtResponse& issue) {
      ReportSimFailure(status, issue.error, issue.errorCode);
      SetPhase(status, Proto::PHASE_RETRY_WAIT, "等待 SIM 卡就绪，每秒复查");
    });
    if (!sim.ok) {
      status.set_phase(Proto::PHASE_CHECKING_SIM);
      reportAtFailure("检查 SIM 卡失败", sim, FailureKind::Local);
      return false;
    }
    if (!status.sim_ready()) {
      status.set_sim_ready(true);
      LOG_INFO("SIM 卡已就绪，轮次={}，继续当前制式 {}", status.attempt(), ModeArgument(status.requested_mode()));
    }
    return true;
  };
  if (!checkSim()) {
    return FailureKind::Local;
  }

  const auto mode = status.requested_mode();
  const auto modeArgument = ModeArgument(mode);
  SetPhase(status, Proto::PHASE_REGISTERING, std::format("等待 {} 注册", modeArgument));
  const auto preference = at.Command("AT+QNWPREFCFG=\"mode_pref\"", stopToken);
  if (preference.errorCode == "AT_TIMEOUT" || MustStopAtSequence(preference)) {
    return reportAtFailure("读取选网模式失败", preference, FailureKind::Local);
  }
  const auto configuredMode = AtLine(preference.text, "+QNWPREFCFG: \"mode_pref\",");
  const bool reuseMode = preference.ok && configuredMode && Trim(*configuredMode) == modeArgument;
  if (!reuseMode) {
    const auto chosen = at.Command(std::format("AT+QNWPREFCFG=\"mode_pref\",{}", modeArgument), stopToken);
    if (!chosen.ok || SimProblemIn(chosen)) {
      return reportAtFailure("设置选网模式失败", chosen, FailureKind::Network);
    }
  }

  const auto registrationCommand = RegistrationCommand(mode);
  const auto registrationPrefix = RegistrationPrefix(mode);
  LOG_INFO("开始蜂窝注册，轮次={}，选网制式={}，查询命令={}，选网设置={}，等待上限秒={}",
           status.attempt(), modeArgument, registrationCommand, reuseMode ? "沿用模组设置" : "已下发选网设置",
           RegistrationWindow::kTimeout.count());
  RegistrationWindow window(Clock::now());
  AtResponse registration;
  std::optional<RegistrationReply> latestReply;
  std::optional<RegistrationReply> lastValidReply;
  const auto resumeRegistration = [&] {
    window = RegistrationWindow(Clock::now());
    latestReply.reset();
    lastValidReply.reset();
    SetPhase(status, Proto::PHASE_REGISTERING, std::format("SIM 卡已就绪，继续等待 {} 注册", modeArgument));
  };
  const auto reportRegistrationFailure = [&](std::string_view stage, FailureKind kind) {
    if (!stopToken.stop_requested()) {
      std::string_view lastQuery = "命令失败";
      if (registration.ok) {
        lastQuery = latestReply ? "已读到状态" : "回包缺少有效状态";
      }
      LOG_WARNING("蜂窝注册未完成，轮次={}，选网制式={}，查询命令={}，耗时毫秒={}，原因={}，"
                  "最近有效状态=[{}]，最后查询={}，AT错误码={}",
                  status.attempt(), modeArgument, registrationCommand, window.Elapsed().count(), stage,
                  DescribeRegistration(lastValidReply), lastQuery,
                  registration.errorCode.empty() ? "无" : registration.errorCode);
    }
    return reportAtFailure(stage, registration, kind);
  };
  bool recheckSim = false;
  while (!stopToken.stop_requested() && Clock::now() < window.deadline()) {
    auto started = Clock::now();
    // 搜网时也复查卡，避免漏掉两条 AT 之间上报的插拔通知。正常复查不改变阶段和注册时限。
    if (recheckSim && !checkSim()) {
      return FailureKind::Local;
    }
    if (status.phase() != Proto::PHASE_REGISTERING) {
      resumeRegistration();
      started = Clock::now();
    }
    const auto timeout = window.QueryTimeout(Clock::now());
    if (timeout == 0ms) {
      break;
    }
    registration = at.Command(registrationCommand, stopToken, timeout);
    latestReply = registration.ok ? ParseRegistration(registration.text, registrationPrefix) : std::nullopt;
    if (AtChannelLost(registration)) {
      return reportRegistrationFailure("读取注册状态失败", FailureKind::Local);
    }
    if (const auto problem = SimProblemIn(registration)) {
      // 插拔卡时可能先收到注册查询的 CME 错误，立即复查，不耗尽注册窗口或切换制式。
      ReportSimFailure(status, problem->reason, problem->code);
      if (!checkSim()) {
        return FailureKind::Local;
      }
      resumeRegistration();
      recheckSim = false;
      Wait(stopToken, RemainingWait(started + kStatusPoll, Clock::now()));
      continue;
    }
    if (latestReply && latestReply->IsRegistered()) {
      status.set_registered(true);
      break;
    }
    if (latestReply && latestReply != lastValidReply) {
      lastValidReply = latestReply;
      LOG_INFO("蜂窝注册状态变化，轮次={}，选网制式={}，查询命令={}，耗时毫秒={}，{}",
               status.attempt(), modeArgument, registrationCommand, window.Elapsed().count(), DescribeRegistration(latestReply));
    }
    recheckSim = true;
    Wait(stopToken, RemainingWait(std::min(started + kStatusPoll, window.deadline()), Clock::now()));
  }
  if (!status.registered()) {
    if (stopToken.stop_requested()) {
      LOG_INFO("蜂窝注册已取消，轮次={}，选网制式={}，耗时毫秒={}，最近有效状态=[{}]",
               status.attempt(), modeArgument, window.Elapsed().count(), DescribeRegistration(lastValidReply));
    }
    return reportRegistrationFailure("蜂窝注册超时", FailureKind::Network);
  }
  LOG_INFO("蜂窝网络已注册，轮次={}，选网模式={}，查询命令={}，耗时毫秒={}，{}",
           status.attempt(), modeArgument, registrationCommand, window.Elapsed().count(), DescribeRegistration(latestReply));
  if (const auto issue = ReadOperator(at, status, stopToken)) {
    return reportAtFailure("读取运营商时模组状态变化", *issue, FailureKind::Local);
  }
  if (const auto issue = ReadRadio(at, status, stopToken)) {
    return reportAtFailure("读取驻网信息时模组状态变化", *issue, FailureKind::Local);
  }
  SetPhase(status, Proto::PHASE_DIALING, "检查专网 APN 和 CID 1 激活状态");
  const auto existingApn = at.Command("AT+CGDCONT?", stopToken);
  if (existingApn.errorCode == "AT_TIMEOUT" || MustStopAtSequence(existingApn)) {
    return reportAtFailure("读取数据上下文失败", existingApn, FailureKind::Local);
  }
  if (!HasApn(existingApn, config.apn())) {
    const auto apn = at.Command(std::format("AT+CGDCONT=1,\"IP\",\"{}\"", config.apn()), stopToken);
    if (!apn.ok || SimProblemIn(apn)) {
      return reportAtFailure("设置数据上下文失败", apn, FailureKind::Network);
    }
  }
  status.set_effective_apn(config.apn());
  Publish(status);

  const auto context = at.Command("AT+CGACT?", stopToken);
  if (!context.ok || SimProblemIn(context)) {
    return reportAtFailure("读取 CID 1 激活状态失败", context, FailureKind::Local);
  }
  const auto active = ParseCid1Active(context.text);
  if (!active) {
    return ReportFailure(status, FailureKind::Local, "模组未报告有效的 CID 1 激活状态");
  }
  if (*active) {
    LOG_INFO("专网 CID 1 已激活，开始拨号，选网模式={}", modeArgument);
  } else {
    SetPhase(status, Proto::PHASE_DIALING, "等待模组激活专网 CID 1");
    const auto activation = at.Command("AT+CGACT=1,1", stopToken, kActivationTimeout);
    if (stopToken.stop_requested() || MustStopAtSequence(activation)) {
      return reportAtFailure("激活专网 CID 1 失败", activation, FailureKind::Local);
    }
    const auto verified = at.Command("AT+CGACT?", stopToken);
    if (!verified.ok || SimProblemIn(verified)) {
      return reportAtFailure("无法回读 CID 1 激活状态", verified, FailureKind::Local);
    }
    const auto confirmed = ParseCid1Active(verified.text);
    if (!confirmed) {
      return ReportFailure(status, FailureKind::Local, "模组未报告有效的 CID 1 激活结果");
    }
    if (!*confirmed) {
      return reportAtFailure("专网 CID 1 激活后仍未建立数据会话", activation, FailureKind::Network);
    }
    LOG_INFO("专网 CID 1 已完成激活，选网模式={}", modeArgument);
  }

  if (stopToken.stop_requested()) {
    return FailureKind::Local;
  }
  // 接口 04 在 AT 控制和 PPP 阶段之间顺序交接。
  at.Close();
  const auto current = FindModem(error);
  if (!current || *current != *port) {
    return ReportFailure(status, FailureKind::Local, "蜂窝模组在交接拨号串口时已变化");
  }
  SetPhase(status, Proto::PHASE_DIALING, "使用 ATD*99# 建立 PPP 数据连接");
  PppProcess ppp;
  if (!ppp.Start(port->node, error)) {
    return ReportFailure(status, FailureKind::PppStartup, std::move(error));
  }
  const auto failure = WaitForPpp(config, status, indicator, ppp, stopToken);
  ppp.Stop();
  if (failure == FailureKind::LinkLost && if_nametoindex(kInterface) == 0) {
    indicator.Show(IndicatorState::WaitingForIpv4);
  }
  if (!ppp.IsRunning() && ppp.DataConnected()) {
    RecoverSharedPort(*port);
  }
  return failure;
}

FailureKind CellularDialer::WaitForPpp(const Proto::DialerConfig& config, Proto::DialerStatus& status,
                                       CellularIndicator& indicator, PppProcess& ppp, std::stop_token stopToken) {
  const auto addressDeadline = Clock::now() + kAddressTimeout;
  while (!stopToken.stop_requested() && Clock::now() < addressDeadline) {
    const auto next = Clock::now() + kAddressPoll;
    if (!ppp.IsRunning()) {
      if (ppp.DataConnected() && status.phase() != Proto::PHASE_WAITING_IP) {
        SetPhase(status, Proto::PHASE_WAITING_IP, "PPP 协商已开始，等待 IPv4");
      }
      const auto failure = ppp.LinkFailure() ? FailureKind::Network : FailureKind::PppStartup;
      auto reason = ppp.LastError();
      if (reason.empty()) {
        reason = "PPP 子进程已退出";
      }
      const auto code = PppErrorCode(reason);
      if (const auto problem = SimCmeProblem(code)) {
        return ReportSimFailure(status, problem->reason, problem->code);
      }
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
      LOG_INFO("专网 PPP 已取得 IPv4，选网模式={}，拨号前实测制式={}",
               ModeArgument(status.requested_mode()), static_cast<int>(status.serving_mode()));
      indicator.Show(IndicatorState::Ipv4Ready);
      SetPhase(status, Proto::PHASE_ONLINE, "PPP 已取得 IPv4，无线信息为拨号前状态");
      return Monitor(config, status, ppp, stopToken);
    }
    Wait(stopToken, RemainingWait(std::min(next, addressDeadline), Clock::now()));
  }

  if (stopToken.stop_requested()) {
    return FailureKind::Local;
  }
  const auto code = PppErrorCode(ppp.LastError());
  if (const auto problem = SimCmeProblem(code)) {
    return ReportSimFailure(status, problem->reason, problem->code);
  }
  return ReportFailure(status, FailureKind::Network,
                       ppp.DataConnected() ? "等待 PPP 协商 IPv4 超时" : "等待模组进入数传模式超时", code);
}

FailureKind CellularDialer::Monitor(const Proto::DialerConfig& config, Proto::DialerStatus& status,
                                    PppProcess& ppp, std::stop_token stopToken) {
  PppMonitor monitor;
  while (!stopToken.stop_requested()) {
    const auto started = Clock::now();
    const auto previousPeer = status.peer_status();
    const auto previousAddress = status.ipv4();
    const auto result = monitor.Check(ppp, config, status, stopToken, started);
    if (result == PppMonitor::Result::Exited) {
      const auto error = ppp.LastError();
      return ReportFailure(status, FailureKind::LinkLost, error.empty() ? "PPP 链路已断开" : error,
                           PppErrorCode(error));
    }
    if (result == PppMonitor::Result::AddressLost) {
      return ReportFailure(status, FailureKind::LinkLost, "连续两次未检测到自管 ppp0 的有效 IPv4");
    }
    if (previousPeer != status.peer_status()) {
      LOG_INFO("专网探测状态更新，状态={}", static_cast<int>(status.peer_status()));
    }
    if (previousAddress != status.ipv4() || previousPeer != status.peer_status()) {
      Publish(status);
    }
    Wait(stopToken, RemainingWait(started + kOnlinePoll, Clock::now()));
  }
  return FailureKind::Local;
}

}  // namespace CellularDialer
