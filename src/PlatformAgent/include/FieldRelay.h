#pragma once

#include <grpcpp/grpcpp.h>

#include <functional>
#include <memory>
#include <mutex>
#include <semaphore>
#include <string>
#include <string_view>

#include "PlatformAccessStore.h"
#include "platform/v1/remote.grpc.pb.h"

namespace mskdsp::platformagent {
struct FieldRelaySession;

// 现场电脑同时发起两端 RPC。设备只接受经平台确认的控制消息，业务数据始终独立分流。
class FieldRelayService final : public platform::remote::v1::FieldRelayService::Service {
public:
  using Packet = platform::remote::v1::RelayPacket;
  using Stream = grpc::ServerReaderWriter<Packet, Packet>;
  using ReadAccess = std::function<bool(StoredPlatformAccess &, std::string &)>;
  using Current = std::function<bool(uint64_t)>;
  using CheckPeer = bool (*)(std::string_view);
  static bool IsFieldPeer(std::string_view peer);
  FieldRelayService(ReadAccess readAccess, Current current, CheckPeer checkPeer = IsFieldPeer);
  grpc::Status ConnectRelay(grpc::ServerContext *context, Stream *stream) override;
  grpc::Status AttachRelay(grpc::ServerContext *context, Stream *stream) override;

private:
  bool Allowed(grpc::ServerContext *context) const;
  ReadAccess readAccess_;
  Current current_;
  CheckPeer checkPeer_;
  std::mutex mutex_;
  std::weak_ptr<FieldRelaySession> active_;
  std::counting_semaphore<> controls_{4};
  std::counting_semaphore<> tunnels_{64};
};
}  // namespace mskdsp::platformagent
