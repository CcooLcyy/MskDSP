#include "IEC104TcpLink.h"

#include <chrono>
#include <format>
#include <optional>
#include <utility>

#include <boost/asio/connect.hpp>
#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/address_v6.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>

#include "IEC104CommunicationMode.hpp"
#include "IEC104TcpSession.h"
#include "Logger.h"
#include "IEC104LibInfo.h"
#include "ThreadUtil.hpp"

namespace IEC104 {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

namespace {
constexpr std::chrono::milliseconds kDefaultReconnectDelay{1000};

bool isSameClientAddress(const asio::ip::address& client, const asio::ip::address& allowed) {
  if (client == allowed) {
    return true;
  }
  if (client.is_v6() && client.to_v6().is_v4_mapped() && allowed.is_v4()) {
    return asio::ip::make_address_v4(asio::ip::v4_mapped, client.to_v6()) == allowed.to_v4();
  }
  if (allowed.is_v6() && allowed.to_v6().is_v4_mapped() && client.is_v4()) {
    return asio::ip::make_address_v4(asio::ip::v4_mapped, allowed.to_v6()) == client.to_v4();
  }
  return false;
}

grpc::Status validateLinkConfig(const IEC104Proto::LinkConfig& config) {
  if (config.conn_name().empty()) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "conn_name 不能为空");
  }
  if (config.role() == IEC104Proto::ROLE_SERVER) {
    if (config.local().port() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "role=ROLE_SERVER 时 local.port 不能为空");
    }
    if (!config.remote().ip().empty()) {
      boost::system::error_code ec;
      (void)asio::ip::make_address(config.remote().ip(), ec);
      if (ec) {
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                            std::format("role=ROLE_SERVER 时 remote.ip 必须是合法 IP: {}", config.remote().ip()));
      }
    }
  } else if (config.role() == IEC104Proto::ROLE_CLIENT) {
    if (config.remote().ip().empty() || config.remote().port() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "role=ROLE_CLIENT 时 remote.ip/port 不能为空");
    }
  } else {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "role 不能为空");
  }
  return grpc::Status::OK;
}

grpc::Status parseEndpoint(const IEC104Proto::Endpoint& ep, bool allowAny, tcp::endpoint* out) {
  if (out == nullptr) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "out 为空");
  }
  if (ep.port() == 0) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "port 不能为空");
  }

  if (ep.ip().empty() || ep.ip() == "0.0.0.0") {
    if (allowAny) {
      *out = tcp::endpoint(asio::ip::address_v4::any(), ep.port());
      return grpc::Status::OK;
    }
    *out = tcp::endpoint(asio::ip::address_v4::loopback(), ep.port());
    return grpc::Status::OK;
  }

  boost::system::error_code ec;
  auto addr = asio::ip::make_address(ep.ip(), ec);
  if (ec) {
    return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, std::format("ip 非法: {}", ep.ip()));
  }
  *out = tcp::endpoint(addr, ep.port());
  return grpc::Status::OK;
}
}  // namespace

TcpLink::TcpLink(IEC104Proto::LinkConfig config, LinkAlarmTiming alarmTiming,
                 std::shared_ptr<FrameCapture> frameCapture, IEC104Proto::CommunicationModeStatus modeHistory) :
  config_(normalizeConfig(config)), alarmTiming_(alarmTiming), frameCapture_(std::move(frameCapture)),
  modes_(std::make_shared<CommunicationModeState>(config_.communication_mode(), std::move(modeHistory))) {}

TcpLink::~TcpLink() {
  Stop();
}

grpc::Status TcpLink::Start(boost::system::error_code* bindError, bool retryingServerBind) {
  if (bindError != nullptr) {
    bindError->clear();
  }
  auto status = validateLinkConfig(config_);
  if (!status.ok()) {
    return status;
  }

  std::lock_guard<std::mutex> lock(mu_);
  if (thread_.joinable()) {
    return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "链路已在运行");
  }

  if (!retryingServerBind) {
    LOG_INFO("IEC104 链路启动: conn_name={}, 角色={}",
             config_.conn_name(),
             config_.role() == IEC104Proto::ROLE_CLIENT ? "客户端" : "服务端");
  }

  io_.restart();
  acceptor_.reset();
  resolver_.reset();
  reconnectTimer_.reset();

  if (config_.role() == IEC104Proto::ROLE_SERVER) {
    tcp::endpoint endpoint;
    status = parseEndpoint(config_.local(), true, &endpoint);
    if (!status.ok()) {
      return status;
    }

    acceptor_.emplace(io_);
    boost::system::error_code ec;
    acceptor_->open(endpoint.protocol(), ec);
    if (ec) {
      LOG_ERROR("IEC104 监听器打开失败: conn_name={}, 错误={}", config_.conn_name(), ec.message());
      acceptor_.reset();
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 打开失败: {}", ec.message()));
    }
    acceptor_->set_option(tcp::acceptor::reuse_address(true), ec);
    if (ec) {
      LOG_ERROR("IEC104 监听器设置参数失败: conn_name={}, 错误={}", config_.conn_name(), ec.message());
      acceptor_.reset();
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 设置参数失败: {}", ec.message()));
    }
    acceptor_->bind(endpoint, ec);
    if (ec) {
      if (bindError != nullptr) {
        *bindError = ec;
      }
      if (!retryingServerBind ||
          ec != boost::system::errc::make_error_condition(boost::system::errc::address_not_available)) {
        LOG_ERROR("IEC104 监听器绑定失败: conn_name={}, 本地={}:{}, 错误码={}, 错误={}",
                  config_.conn_name(), endpoint.address().to_string(), endpoint.port(), ec.value(), ec.message());
      }
      acceptor_.reset();
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 绑定失败: {}", ec.message()));
    }
    acceptor_->listen(tcp::acceptor::max_listen_connections, ec);
    if (ec) {
      LOG_ERROR("IEC104 监听器监听失败: conn_name={}, 错误={}", config_.conn_name(), ec.message());
      acceptor_.reset();
      return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, std::format("acceptor 监听失败: {}", ec.message()));
    }
    LOG_INFO("IEC104 开始监听: conn_name={}, 本地={}:{}", config_.conn_name(), endpoint.address().to_string(), endpoint.port());
  }

  thread_ = ModuleManager::StartModuleThread(
      IEC104LibInfo.LIB_NAME,
      [this](std::stop_token st) { run(st); });
  return grpc::Status::OK;
}

void TcpLink::Stop() {
  if (!thread_.joinable()) {
    setConnectionState(IEC104Proto::CONNECTION_STATE_DISCONNECTED);
    return;
  }
  LOG_INFO("IEC104 链路停止: conn_name={}", config_.conn_name());
  thread_.request_stop();
  thread_.join();

  {
    std::lock_guard<std::mutex> lock(mu_);
    if (session_) {
      // io_ 已停止，未完成的会话不会再回调断开状态。
      session_->recordFrameDisconnect();
      session_.reset();
    }
    currentSessionTransferring_ = false;
    alarmTimer_.cancel();
    acceptor_.reset();
    resolver_.reset();
    reconnectTimer_.reset();
  }
  setConnectionState(IEC104Proto::CONNECTION_STATE_DISCONNECTED);
}

bool TcpLink::IsRunning() const {
  std::lock_guard<std::mutex> lock(mu_);
  return thread_.joinable();
}

IEC104Proto::ConnectionState TcpLink::ConnectionState() const {
  std::lock_guard<std::mutex> lock(mu_);
  return connectionState_;
}

IEC104Proto::CommunicationModeStatus TcpLink::ApplyConfiguredMode(IEC104Proto::CommunicationMode mode) {
  // 不在运行中改写传输配置副本。模式由当前和未来的会话共享，不需要等待 io_ 回调。
  return modes_->ApplyConfiguredMode(mode);
}

IEC104Proto::CommunicationModeStatus TcpLink::ModeStatus() const {
  return modes_->Snapshot();
}

IEC104Proto::CommunicationModeStatus TcpLink::RetireModeStatus() {
  return modes_->Retire();
}

void TcpLink::SendPointValue(const PointValue& value, uint8_t cause) {
  auto s = session();
  if (!s) {
    return;
  }
  s->SendPointValue(value, cause);
}

bool TcpLink::IsDataTransferActive() const {
  auto s = session();
  return s && s->IsDataTransferActive();
}

bool TcpLink::SendPointValuesWithoutTime(std::vector<PointValue> values, uint8_t cause, bool activeOnly) {
  auto s = session();
  if (!s) {
    LOG_WARNING("IEC104 不带时标快照未提交发送，当前无 TCP 会话: conn_name={}, 点数={}", config_.conn_name(), values.size());
    return false;
  }
  return s->SendPointValuesWithoutTime(std::move(values), cause, activeOnly);
}

void TcpLink::SendSoe(const SoeEvent& event) {
  auto s = session();
  if (!s) {
    return;
  }
  s->SendSoe(event);
}

void TcpLink::SendTimeSync(int64_t tsMs) {
  auto s = session();
  if (!s) {
    return;
  }
  s->SendTimeSync(tsMs);
}

void TcpLink::SendSingleCommand(uint32_t ioa, bool value, bool useSelect) {
  auto s = session();
  if (!s) {
    return;
  }
  s->SendSingleCommand(ioa, value, useSelect);
}

void TcpLink::SendRemoteControl(uint32_t ioa,
                                IEC104Proto::RemoteControlType type,
                                uint8_t value,
                                IEC104Proto::CommandExecutionMode mode) {
  auto s = session();
  if (!s) {
    return;
  }
  s->SendRemoteControl(ioa, type, value, mode);
}

void TcpLink::SendSetpointCommand(uint32_t ioa, double value) {
  auto s = session();
  if (!s) {
    return;
  }
  s->SendSetpointCommand(ioa, value);
}

void TcpLink::SetPointValueCallback(PointValueCallback cb) {
  std::lock_guard<std::mutex> lock(mu_);
  onPointValue_ = std::move(cb);
  if (session_) {
    session_->SetPointValueCallback(onPointValue_);
  }
}

void TcpLink::SetInterrogationSnapshotProvider(SnapshotProvider provider) {
  std::lock_guard<std::mutex> lock(mu_);
  interrogationSnapshotProvider_ = std::move(provider);
  if (session_) {
    session_->SetInterrogationSnapshotProvider(interrogationSnapshotProvider_);
  }
}

void TcpLink::SetSoeReplayProvider(SoeReplayProvider provider) {
  std::lock_guard<std::mutex> lock(mu_);
  soeReplayProvider_ = std::move(provider);
  if (session_) {
    session_->SetSoeReplayProvider(soeReplayProvider_);
  }
}

void TcpLink::SetActivationSnapshotProvider(SnapshotProvider provider) {
  std::lock_guard<std::mutex> lock(mu_);
  activationSnapshotProvider_ = std::move(provider);
  if (session_) {
    session_->SetActivationSnapshotProvider(activationSnapshotProvider_);
  }
}

void TcpLink::SetSoeAcknowledgedCallback(SoeAcknowledgedCallback cb) {
  std::lock_guard<std::mutex> lock(mu_);
  onSoeAcknowledged_ = std::move(cb);
  if (session_) {
    session_->SetSoeAcknowledgedCallback(onSoeAcknowledged_);
  }
}

void TcpLink::SetTimeSyncCallback(TimeSyncCallback cb) {
  std::lock_guard<std::mutex> lock(mu_);
  onTimeSync_ = std::move(cb);
  if (session_) {
    session_->SetTimeSyncCallback(onTimeSync_);
  }
}

void TcpLink::SetCommandCallback(CommandCallback cb) {
  std::lock_guard<std::mutex> lock(mu_);
  onCommand_ = std::move(cb);
  if (session_) {
    session_->SetCommandCallback(onCommand_);
  }
}

void TcpLink::SetCommandExecutionModeCallback(CommandExecutionModeCallback cb) {
  std::lock_guard<std::mutex> lock(mu_);
  onCommandExecutionMode_ = std::move(cb);
  if (session_) {
    session_->SetCommandExecutionModeCallback(onCommandExecutionMode_);
  }
}

void TcpLink::SetConnectionStateCallback(ConnectionStateCallback cb) {
  std::lock_guard<std::mutex> lock(mu_);
  onConnectionState_ = std::move(cb);
}

void TcpLink::SetAlarmCallbacks(AlarmRaisedCallback onRaised, StartDtCallback onStartDt) {
  std::lock_guard<std::mutex> lock(mu_);
  onAlarmRaised_ = std::move(onRaised);
  onStartDt_ = std::move(onStartDt);
}

void TcpLink::run(std::stop_token st) {
  ioStopToken_ = st;
  boost::asio::executor_work_guard<boost::asio::io_context::executor_type> guard(io_.get_executor());
  std::stop_callback cb(st, [this]() {
    boost::system::error_code ec;
    if (acceptor_) {
      acceptor_->close(ec);
    }
    if (reconnectTimer_) {
      reconnectTimer_->cancel();
    }
    io_.stop();
  });
  if (st.stop_requested()) {
    return;
  }

  LOG_DEBUG("IEC104 开始等待首次 STARTDT: conn_name={}", config_.conn_name());
  armAlarm(mskdsp::alarm::Kind::Iec104ConnectTimeout, alarmTiming_.firstStartDt);

  if (config_.role() == IEC104Proto::ROLE_SERVER) {
    if (!acceptor_) {
      return;
    }
    startAccept();
  } else if (config_.role() == IEC104Proto::ROLE_CLIENT) {
    resolver_.emplace(io_);
    startConnect();
  }

  io_.run();
}

void TcpLink::startAccept() {
  if (!acceptor_ || ioStopToken_.stop_requested()) {
    return;
  }
  acceptor_->async_accept([this, stop = ioStopToken_](const boost::system::error_code& ec, tcp::socket socket) {
    if (stop.stop_requested()) {
      return;
    }
    if (ec) {
      if (ec != boost::asio::error::operation_aborted) {
        LOG_WARNING("IEC104 接收连接失败: conn_name={}, 错误={}", config_.conn_name(), ec.message());
        startAccept();
      }
      return;
    }

    boost::system::error_code remoteEc;
    auto remote = socket.remote_endpoint(remoteEc);
    // ROLE_SERVER 下 remote.ip 作为主站来源 IP 白名单；空值或未指定地址兼容为允许任意来源。
    if (!config_.remote().ip().empty()) {
      boost::system::error_code allowEc;
      const auto allowedAddress = asio::ip::make_address(config_.remote().ip(), allowEc);
      const bool whitelistDisabled = !allowEc && allowedAddress.is_unspecified();
      const bool allowed = whitelistDisabled ||
                           (!remoteEc && !allowEc && isSameClientAddress(remote.address(), allowedAddress));
      if (!allowed) {
        LOG_WARNING("IEC104 拒绝未授权主站连接: conn_name={}, client_ip={}, 允许IP={}",
                    config_.conn_name(),
                    remoteEc ? std::string("未知") : remote.address().to_string(),
                    config_.remote().ip());
        boost::system::error_code closeEc;
        socket.shutdown(tcp::socket::shutdown_both, closeEc);
        socket.close(closeEc);
        startAccept();
        return;
      }
    }

    if (remoteEc) {
      LOG_INFO("IEC104 已接受连接: conn_name={}, 远端未知, 错误={}",
               config_.conn_name(),
               remoteEc.message());
    } else {
      LOG_INFO("IEC104 已接受连接: conn_name={}, 远端={}:{}",
               config_.conn_name(),
               remote.address().to_string(),
               remote.port());
    }

    auto newSession = std::make_shared<TcpSession>(io_, config_, false, frameCapture_, modes_);
    setSession(newSession);
    newSession->Start(std::move(socket));

    startAccept();
  });
}

void TcpLink::startConnect() {
  if (!resolver_) {
    return;
  }
  if (ioStopToken_.stop_requested()) {
    return;
  }
  setConnectionState(IEC104Proto::CONNECTION_STATE_CONNECTING);

  auto host = config_.remote().ip();
  auto port = std::to_string(config_.remote().port());

  resolver_->async_resolve(host, port, [this, stop = ioStopToken_](const boost::system::error_code& ec, tcp::resolver::results_type results) {
    if (stop.stop_requested()) {
      return;
    }
    if (ec) {
      LOG_WARNING("IEC104 解析远端地址失败: conn_name={}, 远端={}:{}, 错误={}",
                  config_.conn_name(),
                  config_.remote().ip(),
                  config_.remote().port(),
                  ec.message());
      scheduleReconnect(kDefaultReconnectDelay);
      return;
    }
    auto sock = std::make_shared<tcp::socket>(io_);
    asio::async_connect(*sock, results, [this, sock, stop](const boost::system::error_code& ec, const tcp::endpoint&) {
      if (stop.stop_requested()) {
        return;
      }
      if (ec) {
        LOG_WARNING("IEC104 连接远端失败: conn_name={}, 远端={}:{}, 错误={}",
                    config_.conn_name(),
                    config_.remote().ip(),
                    config_.remote().port(),
                    ec.message());
        scheduleReconnect(kDefaultReconnectDelay);
        return;
      }

      boost::system::error_code localEc;
      boost::system::error_code remoteEc;
      auto local = sock->local_endpoint(localEc);
      auto remote = sock->remote_endpoint(remoteEc);
      if (localEc || remoteEc) {
        LOG_INFO("IEC104 连接已建立: conn_name={}, 本地未知, 远端未知, 本地错误={}, 远端错误={}",
                 config_.conn_name(),
                 localEc.message(),
                 remoteEc.message());
      } else {
        LOG_INFO("IEC104 连接已建立: conn_name={}, 本地={}:{}, 远端={}:{}",
                 config_.conn_name(),
                 local.address().to_string(),
                 local.port(),
                 remote.address().to_string(),
                 remote.port());
      }
      auto newSession = std::make_shared<TcpSession>(io_, config_, true, frameCapture_, modes_);
      setSession(newSession);
      newSession->Start(std::move(*sock));
    });
  });
}

void TcpLink::scheduleReconnect(std::chrono::milliseconds delay) {
  if (config_.role() != IEC104Proto::ROLE_CLIENT) {
    return;
  }
  if (ioStopToken_.stop_requested()) {
    return;
  }
  setConnectionState(IEC104Proto::CONNECTION_STATE_CONNECTING);
  if (!reconnectTimer_) {
    reconnectTimer_.emplace(io_);
  }
  reconnectTimer_->expires_after(delay);
  LOG_DEBUG("IEC104 计划重连: conn_name={}, delay_ms={}", config_.conn_name(), delay.count());
  reconnectTimer_->async_wait([this, stop = ioStopToken_](const boost::system::error_code& ec) {
    if (ec || stop.stop_requested()) {
      return;
    }
    startConnect();
  });
}

void TcpLink::setSession(std::shared_ptr<TcpSession> session) {
  const std::weak_ptr<TcpSession> weakSession(session);
  session->SetConnectionStateCallback([this, weakSession](IEC104Proto::ConnectionState state) {
    if (auto current = weakSession.lock()) {
      handleSessionConnectionState(current, state);
    }
  });
  session->SetDataTransferCallback([this, weakSession](bool active) {
    if (auto current = weakSession.lock()) {
      handleSessionDataTransfer(current, active);
    }
  });
  if (config_.role() == IEC104Proto::ROLE_CLIENT) {
    session->SetClosedCallback([this, weakSession, stop = ioStopToken_]() {
      if (auto closed = weakSession.lock(); !stop.stop_requested() && closed && closed == this->session()) {
        scheduleReconnect(kDefaultReconnectDelay);
      }
    });
  }

  std::lock_guard<std::mutex> lock(mu_);
  if (session_) {
    markSessionInterrupted();
    session_->Stop();
  }
  session_ = std::move(session);
  session_->SetPointValueCallback(onPointValue_);
  session_->SetInterrogationSnapshotProvider(interrogationSnapshotProvider_);
  session_->SetActivationSnapshotProvider(activationSnapshotProvider_);
  session_->SetSoeReplayProvider(soeReplayProvider_);
  session_->SetSoeAcknowledgedCallback(onSoeAcknowledged_);
  session_->SetTimeSyncCallback(onTimeSync_);
  session_->SetCommandCallback(onCommand_);
  session_->SetCommandExecutionModeCallback(onCommandExecutionMode_);
}

void TcpLink::handleSessionDataTransfer(const std::shared_ptr<TcpSession>& session, bool active) {
  std::lock_guard<std::mutex> lock(mu_);
  if (session_ != session || ioStopToken_.stop_requested()) {
    return;
  }
  currentSessionTransferring_ = active;
  if (!active) {
    return;
  }
  // 已进入就绪队列的旧定时器即使取消也可能返回成功，版本号使其失效。
  ++alarmGeneration_;
  alarmTimer_.cancel();
  if (onStartDt_) {
    onStartDt_();
  }
}

void TcpLink::markSessionInterrupted() {
  if (!currentSessionTransferring_ || ioStopToken_.stop_requested()) {
    return;
  }
  currentSessionTransferring_ = false;
  armAlarm(mskdsp::alarm::Kind::Iec104Interrupted, alarmTiming_.interruption);
}

void TcpLink::armAlarm(mskdsp::alarm::Kind kind, std::chrono::steady_clock::duration timeout) {
  const auto generation = ++alarmGeneration_;
  alarmTimer_.expires_after(timeout);
  alarmTimer_.async_wait([this, stop = ioStopToken_, generation, kind](const boost::system::error_code& ec) {
    if (ec || stop.stop_requested() || generation != alarmGeneration_) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (!stop.stop_requested() && !currentSessionTransferring_ && onAlarmRaised_) {
      LOG_WARNING("IEC104 链路告警触发: conn_name={}, 告警={}", config_.conn_name(),
                  kind == mskdsp::alarm::Kind::Iec104Interrupted ? "链路中断" : "建链超时");
      onAlarmRaised_(kind);
    }
  });
}

void TcpLink::handleSessionConnectionState(const std::shared_ptr<TcpSession>& session,
                                           IEC104Proto::ConnectionState state) {
  ConnectionStateCallback callback;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (session_ != session || ioStopToken_.stop_requested()) {
      LOG_DEBUG("IEC104 忽略非当前会话的连接状态回调: conn_name={}, 状态={}",
                config_.conn_name(),
                state == IEC104Proto::CONNECTION_STATE_CONNECTED ? "已连接" :
                    state == IEC104Proto::CONNECTION_STATE_CONNECTING ? "连接中" : "已断开");
      return;
    }
    if (state == IEC104Proto::CONNECTION_STATE_DISCONNECTED) {
      markSessionInterrupted();
    }
    if (connectionState_ == state) {
      return;
    }
    connectionState_ = state;
    callback = onConnectionState_;
  }
  LOG_INFO("IEC104 TCP 链路连接状态变化: conn_name={}, 状态={}",
           config_.conn_name(),
           state == IEC104Proto::CONNECTION_STATE_CONNECTED ? "已连接" :
               state == IEC104Proto::CONNECTION_STATE_CONNECTING ? "连接中" : "已断开");
  if (callback) {
    callback(state);
  }
}

void TcpLink::setConnectionState(IEC104Proto::ConnectionState state) {
  ConnectionStateCallback callback;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (connectionState_ == state) {
      return;
    }
    connectionState_ = state;
    callback = onConnectionState_;
  }
  LOG_INFO("IEC104 TCP 链路连接状态变化: conn_name={}, 状态={}",
           config_.conn_name(),
           state == IEC104Proto::CONNECTION_STATE_CONNECTED ? "已连接" :
               state == IEC104Proto::CONNECTION_STATE_CONNECTING ? "连接中" : "已断开");
  if (callback) {
    callback(state);
  }
}

std::shared_ptr<TcpSession> TcpLink::session() const {
  std::lock_guard<std::mutex> lock(mu_);
  return session_;
}

IEC104Proto::LinkConfig TcpLink::normalizeConfig(const IEC104Proto::LinkConfig& in) {
  IEC104Proto::LinkConfig out(in);
  if (out.apci().k() == 0) {
    out.mutable_apci()->set_k(12);
  }
  if (out.apci().w() == 0) {
    out.mutable_apci()->set_w(8);
  }
  if (out.apci().t0() == 0) {
    out.mutable_apci()->set_t0(30);
  }
  if (out.apci().t1() == 0) {
    out.mutable_apci()->set_t1(15);
  }
  if (out.apci().t2() == 0) {
    out.mutable_apci()->set_t2(10);
  }
  if (out.apci().t3() == 0) {
    out.mutable_apci()->set_t3(20);
  }
  return out;
}

}  // namespace IEC104
