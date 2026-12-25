#include "FieldRelay.h"

#include <arpa/inet.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "FieldRelayCipher.h"
#include "Logger.h"
#include "PlatformAgentInternal.h"
#include "ThreadUtil.hpp"

namespace mskdsp::platformagent {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Stream = FieldRelayService::Stream;
using Packet = FieldRelayService::Packet;
constexpr std::size_t kMaxTunnels = 64;
constexpr std::size_t kMaxControlQueue = 128;
// 每个会话记住已发出的隧道 ID，达到上限时重新握手，不能回收旧 ID 复用序号。
constexpr std::size_t kMaxTunnelIds = 65536;

struct Slot {
  explicit Slot(std::counting_semaphore<> &slots) : pool(slots), acquired(slots.try_acquire()) {}
  ~Slot() {
    if (acquired) pool.release();
  }
  std::counting_semaphore<> &pool;
  bool acquired;
};

bool OnlySealed(const Packet &packet) {
  return packet.ByteSizeLong() <= kRelayPacketBytes && !packet.sealed().empty() &&
      packet.device_id().empty() && packet.tunnel_id().empty() && packet.nonce().empty();
}

bool Identifier(std::string_view value) {
  return !value.empty() && value.size() <= 128 &&
      std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= 33 && c <= 126; });
}

std::string PeerHost(grpc::ServerContext *context) {
  const auto peer = context->peer();
  return peer.substr(0, peer.rfind(':'));
}

// 同步服务端 Read/Write 可能阻塞，取消时由独立线程唤醒，不能依赖下一次收包。
class StreamDeadline {
public:
  explicit StreamDeadline(grpc::ServerContext *context, std::function<bool()> valid = {})
      : until_(SteadyMilliseconds() + 10000),
        worker_(ModuleManager::StartModuleThread("PlatformAgent", [this, context, valid = std::move(valid)](std::stop_token stop) {
          while (!stop.stop_requested()) {
            if (context->IsCancelled()) return;
            if (SteadyMilliseconds() >= until_.load() || (valid && !valid())) {
              context->TryCancel();
              return;
            }
            std::this_thread::sleep_for(50ms);
          }
        })) {}
  void Reset(int64_t milliseconds) { until_ = SteadyMilliseconds() + milliseconds; }

private:
  std::atomic<int64_t> until_;
  std::jthread worker_;
};

struct Pending {
  remote::TunnelRequest request;
  Clock::time_point expires;
};

struct Notice {
  std::string tunnelId;
  remote::DeviceMessage message;
};
}  // namespace

struct FieldRelaySession {
  StoredPlatformAccess access;
  std::string verifier, peer, dspNonce, platformNonce;
  FieldRelayCipher incoming, outgoing;
  std::shared_ptr<ControlConnection> control = std::make_shared<ControlConnection>();
  std::mutex mutex;
  std::condition_variable_any changed;
  std::deque<Notice> queue;
  std::unordered_set<std::string> used;
  std::unordered_map<std::string, Pending> pending;
  std::size_t attached{};

  ~FieldRelaySession() { OPENSSL_cleanse(verifier.data(), verifier.size()); }

  bool Keys(FieldRelayCipher &rx, FieldRelayCipher &tx, std::string_view tunnel) const {
    return rx.Init(verifier, access.config.deviceId, "platform", tunnel, dspNonce, platformNonce) &&
        tx.Init(verifier, access.config.deviceId, "dsp", tunnel, dspNonce, platformNonce);
  }

  bool Send(Stream *stream, const remote::DeviceMessage &message) {
    Packet packet;
    return outgoing.Seal(message, packet.mutable_sealed()) && packet.ByteSizeLong() <= kRelayPacketBytes &&
        stream->Write(packet);
  }

  grpc::Status Handshake(Stream *stream, StreamDeadline &deadline) {
    Packet packet;
    if (!stream->Read(&packet) || packet.ByteSizeLong() > kRelayPacketBytes ||
        !packet.nonce().empty() || !packet.tunnel_id().empty() || !packet.sealed().empty())
      return {grpc::StatusCode::INVALID_ARGUMENT, "现场中继首包格式错误"};
    if (packet.device_id() != access.config.deviceId)
      return {grpc::StatusCode::PERMISSION_DENIED, "直连设备与中继目标不一致"};
    dspNonce.resize(kRelayNonceBytes);
    if (RAND_bytes(reinterpret_cast<unsigned char *>(dspNonce.data()), static_cast<int>(dspNonce.size())) != 1)
      return {grpc::StatusCode::INTERNAL, "无法准备现场中继握手"};
    packet.Clear();
    packet.set_device_id(access.config.deviceId);
    packet.set_nonce(dspNonce);
    deadline.Reset(10000);
    LOG_INFO("现场中继发送设备握手随机数，设备={}", access.config.deviceId);
    if (!stream->Write(packet) || !stream->Read(&packet) || packet.ByteSizeLong() > kRelayPacketBytes ||
        packet.device_id() != access.config.deviceId || packet.nonce().size() != kRelayNonceBytes ||
        !packet.tunnel_id().empty() || packet.sealed().empty())
      return {grpc::StatusCode::UNAUTHENTICATED, "未收到有效的平台中继欢迎消息"};
    platformNonce = packet.nonce();
    remote::PlatformMessage platformMessage;
    if (!Keys(incoming, outgoing, {}) || !incoming.Open(packet.sealed(), &platformMessage) ||
        !platformMessage.has_welcome() || !Identifier(platformMessage.welcome().connection_id()) ||
        platformMessage.welcome().heartbeat_interval_seconds() != 5)
      return {grpc::StatusCode::UNAUTHENTICATED, "平台中继欢迎消息校验失败"};
    deadline.Reset(10000);
    remote::DeviceMessage hello;
    hello.mutable_hello()->set_device_id(access.config.deviceId);
    hello.mutable_hello()->set_agent_version("platform-agent.v1");
    for (const auto &name : AvailableServices(access.config, DiscoverModules(access.config)))
      hello.mutable_hello()->add_services(name);
    LOG_INFO("现场中继发送已认证设备握手，设备={}，服务数={}", access.config.deviceId, hello.hello().services_size());
    if (!Send(stream, hello) || !stream->Read(&packet) || !OnlySealed(packet) ||
        !incoming.Open(packet.sealed(), &platformMessage) || !platformMessage.has_heartbeat_ack())
      return {grpc::StatusCode::UNAUTHENTICATED, "平台未确认中继设备身份"};
    deadline.Reset(20000);
    return grpc::Status::OK;
  }

  void Expire() {
    const auto now = Clock::now();
    std::erase_if(pending, [now](const auto &entry) { return entry.second.expires <= now; });
  }

  // 调用时持有会话锁。失败通知不借用隧道线程同步写控制流。
  bool Enqueue(Notice notice) {
    if (!control->active.load() || queue.size() >= kMaxControlQueue) {
      control->active = false;
      return false;
    }
    queue.push_back(std::move(notice));
    changed.notify_one();
    return true;
  }

  bool Reserve(const remote::TunnelRequest &request) {
    if (!Identifier(request.tunnel_id()) || !Identifier(request.service()) ||
        request.attach_token().empty() || request.attach_token().size() > 4096) return false;
    std::lock_guard lock(mutex);
    Expire();
    if (used.size() >= kMaxTunnelIds || !used.insert(request.tunnel_id()).second) return false;
    if (attached + pending.size() >= kMaxTunnels) {
      remote::DeviceMessage failure;
      failure.mutable_tunnel_failure()->set_tunnel_id(request.tunnel_id());
      failure.mutable_tunnel_failure()->set_message("现场中继隧道数量已达上限");
      return Enqueue({{}, std::move(failure)});
    }
    pending.emplace(request.tunnel_id(), Pending{request, Clock::now() + 15s});
    LOG_INFO("现场中继收到平台隧道请求，隧道={}，服务={}", request.tunnel_id(), request.service());
    return Enqueue({request.tunnel_id(), {}});
  }

  bool Take(const Packet &packet, remote::TunnelRequest &request) {
    std::lock_guard lock(mutex);
    Expire();
    if (!control->active.load() || packet.device_id() != access.config.deviceId ||
        packet.nonce() != platformNonce || !packet.sealed().empty()) return false;
    auto item = pending.extract(packet.tunnel_id());
    if (item.empty()) return false;
    request = std::move(item.mapped().request);
    ++attached;
    return true;
  }

  // 只有此线程写握手后的控制流。独立数据流的套接字、半关闭和背压不占用本锁。
  void Writer(Stream *stream, std::stop_token stop) {
    auto next = Clock::now() + 5s;
    while (!stop.stop_requested() && control->active.load()) {
      Notice notice;
      bool heartbeat = false;
      {
        std::unique_lock lock(mutex);
        changed.wait_until(lock, stop, next, [&] { return !queue.empty() || !control->active.load(); });
        if (stop.stop_requested() || !control->active.load()) break;
        Expire();
        heartbeat = Clock::now() >= next;
        if (!heartbeat) {
          if (queue.empty()) continue;
          notice = std::move(queue.front());
          queue.pop_front();
          if (!notice.tunnelId.empty() && !pending.contains(notice.tunnelId)) continue;
        }
      }
      if (heartbeat) {
        next = Clock::now() + 5s;
        for (const auto &name : AvailableServices(access.config, DiscoverModules(access.config)))
          notice.message.mutable_heartbeat()->add_services(name);
        LOG_DEBUG("现场中继发送设备心跳，服务数={}", notice.message.heartbeat().services_size());
      }
      if (!control->active.load() || stop.stop_requested()) break;
      control->writeDeadline = SteadyMilliseconds() + 30000;
      bool sent = false;
      if (!notice.tunnelId.empty()) {
        Packet hint;
        hint.set_tunnel_id(notice.tunnelId);
        sent = stream->Write(hint);
      } else {
        sent = Send(stream, notice.message);
      }
      control->writeDeadline = 0;
      if (!sent) break;
    }
    control->active = false;
  }
};

FieldRelayService::FieldRelayService(ReadAccess readAccess, Current current, CheckPeer checkPeer)
    : readAccess_(std::move(readAccess)), current_(std::move(current)), checkPeer_(checkPeer) {}

bool FieldRelayService::IsFieldPeer(std::string_view peer) {
  // 只信任 gRPC 提供的网络对端。管理器对外监听 IPv4，普通平台隧道从环回进入。
  if (!peer.starts_with("ipv4:")) return false;
  peer.remove_prefix(5);
  const auto end = peer.rfind(':');
  if (end == std::string_view::npos || end + 1 == peer.size()) return false;
  in_addr addr{};
  if (inet_pton(AF_INET, std::string(peer.substr(0, end)).c_str(), &addr) != 1) return false;
  const auto first = ntohl(addr.s_addr) >> 24;
  return first != 0 && first != 127 && first < 224;
}

bool FieldRelayService::Allowed(grpc::ServerContext *context) const {
  const auto &metadata = context->client_metadata();
  return checkPeer_(context->peer()) && metadata.find("authorization") == metadata.end();
}

grpc::Status FieldRelayService::ConnectRelay(grpc::ServerContext *context, Stream *stream) try {
  if (!Allowed(context)) return {grpc::StatusCode::PERMISSION_DENIED, "仅允许现场直连发起中继"};
  Slot slot(controls_);
  if (!slot.acquired) return {grpc::StatusCode::RESOURCE_EXHAUSTED, "现场中继连接繁忙"};
  auto session = std::make_shared<FieldRelaySession>();
  session->peer = PeerHost(context);
  if (!readAccess_(session->access, session->verifier) || !session->access.config.enabled ||
      session->access.revision == 0 || !Identifier(session->access.config.deviceId) ||
      session->verifier.size() != 64 || !session->access.config.token.empty())
    return {grpc::StatusCode::FAILED_PRECONDITION, "请先备案并保存有效设备身份，启用平台接入"};
  auto valid = [&] {
    const auto write = session->control->writeDeadline.load();
    return session->control->active.load() && (!write || SteadyMilliseconds() < write) &&
        current_(session->access.revision);
  };
  StreamDeadline deadline(context, valid);
  auto status = session->Handshake(stream, deadline);
  if (!status.ok()) {
    LOG_WARNING("现场中继握手未完成，状态码={}", static_cast<int>(status.error_code()));
    return status;
  }
  session->control->relayFailure = [weak = std::weak_ptr<FieldRelaySession>(session)](const remote::DeviceMessage &message) {
    if (auto selected = weak.lock()) {
      std::lock_guard lock(selected->mutex);
      selected->Enqueue({{}, message});
    }
  };
  {
    std::lock_guard lock(mutex_);
    if (!valid() || context->IsCancelled()) return {grpc::StatusCode::CANCELLED, "现场中继身份已失效"};
    if (const auto old = active_.lock(); old && old->control->active.load())
      return {grpc::StatusCode::ALREADY_EXISTS, "已有现场中继连接"};
    active_ = session;
  }
  LOG_INFO("现场中继已通过平台确认，设备={}，修订={}", session->access.config.deviceId, session->access.revision);
  auto writer = ModuleManager::StartModuleThread("PlatformAgent", [&](std::stop_token stop) {
    try {
      session->Writer(stream, stop);
    } catch (...) {
      session->control->active = false;
      LOG_ERROR("现场中继控制发送异常，取消会话");
    }
  });
  // 在控制读取抛出异常的情况下也先切断隧道，再回收可能阻塞写入的工作线程。
  struct CloseControl {
    ControlConnection &control;
    ~CloseControl() { control.active = false; }
  } closeControl{*session->control};
  Packet packet;
  while (valid() && stream->Read(&packet)) {
    remote::PlatformMessage message;
    if (!valid() || !OnlySealed(packet) || !session->incoming.Open(packet.sealed(), &message) ||
        (!message.has_heartbeat_ack() && (!message.has_open_tunnel() || !session->Reserve(message.open_tunnel())))) {
      status = {grpc::StatusCode::PERMISSION_DENIED, "现场中继控制消息校验失败"};
      break;
    }
    deadline.Reset(20000);
  }
  if (status.ok() && !valid())
    status = {grpc::StatusCode::CANCELLED, "现场中继连接或设备身份失效"};
  session->control->active = false;
  writer.request_stop();
  writer.join();
  LOG_INFO("现场中继控制连接已结束，设备={}", session->access.config.deviceId);
  return status;
} catch (...) {
  LOG_ERROR("现场中继控制处理异常");
  return {grpc::StatusCode::INTERNAL, "现场中继控制处理异常"};
}

grpc::Status FieldRelayService::AttachRelay(grpc::ServerContext *context, Stream *stream) try {
  if (!Allowed(context)) return {grpc::StatusCode::PERMISSION_DENIED, "仅允许现场直连附着中继"};
  Slot slot(tunnels_);
  if (!slot.acquired) return {grpc::StatusCode::RESOURCE_EXHAUSTED, "现场中继隧道繁忙"};
  Packet first;
  {
    StreamDeadline deadline(context);
    if (!stream->Read(&first) || first.ByteSizeLong() > kRelayPacketBytes || !Identifier(first.tunnel_id()))
      return {grpc::StatusCode::INVALID_ARGUMENT, "中继附着首包格式错误"};
  }
  std::shared_ptr<FieldRelaySession> session;
  {
    std::lock_guard lock(mutex_);
    session = active_.lock();
  }
  remote::TunnelRequest request;
  if (!session || session->peer != PeerHost(context) || !current_(session->access.revision) ||
      context->IsCancelled() || !session->Take(first, request))
    return {grpc::StatusCode::PERMISSION_DENIED, "中继隧道请求无效、已使用或已过期"};
  struct Release {
    FieldRelaySession &owner;
    ~Release() {
      std::lock_guard lock(owner.mutex);
      --owner.attached;
    }
  } release{*session};
  FieldRelayCipher incoming, outgoing;
  if (!session->Keys(incoming, outgoing, request.tunnel_id()))
    return {grpc::StatusCode::INTERNAL, "现场隧道认证准备失败"};
  bool attached = false;
  auto live = [&] {
    return session->control->active.load() && current_(session->access.revision) && !context->IsCancelled();
  };
  auto write = [&](const remote::TunnelFrame &frame) {
    if (!live()) return false;
    Packet packet;
    if (!attached) {
      if (!frame.has_attach()) return false;
      packet.set_device_id(session->access.config.deviceId);
      packet.set_nonce(session->platformNonce);
      packet.set_tunnel_id(request.tunnel_id());
    }
    if (!outgoing.Seal(frame, packet.mutable_sealed()) || packet.ByteSizeLong() > kRelayPacketBytes ||
        !stream->Write(packet)) return false;
    attached = true;
    return true;
  };
  auto read = [&](remote::TunnelFrame *frame) {
    Packet packet;
    return live() && stream->Read(&packet) && live() && OnlySealed(packet) && incoming.Open(packet.sealed(), frame);
  };
  auto state = std::make_shared<TunnelConnection>();
  state->relay.emplace(RelayTransport{context, write, read});
  // 同一目标解析、维护保护与半关闭状态机。现场电脑只能转发，此路径不发送设备 Bearer。
  RunTunnel(session->access.config, nullptr, request, session->control, state);
  if (!attached) return {grpc::StatusCode::UNAVAILABLE, "现场隧道未能连接受控目标"};
  if (state->cancelled.load()) return {grpc::StatusCode::CANCELLED, "现场隧道已取消"};
  return grpc::Status::OK;
} catch (...) {
  LOG_ERROR("现场中继数据流处理异常");
  return {grpc::StatusCode::INTERNAL, "现场中继数据流处理异常"};
}
}  // namespace mskdsp::platformagent
