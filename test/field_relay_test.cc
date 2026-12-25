#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "BackupCipher.h"
#include "FieldRelay.h"
#include "Logger.h"
#include "ModuleManager.grpc.pb.h"
#include "support/HalfCloseBackend.hpp"
#include "../src/PlatformAgent/FieldRelayCipher.h"

namespace {
using namespace std::chrono_literals;
namespace pa = mskdsp::platformagent;
namespace rpc = mskdsp::platform::remote::v1;
using Stream = grpc::ClientReaderWriter<rpc::RelayPacket, rpc::RelayPacket>;

// 独立按三端约定拼接原始字节。明文为 TunnelFrame.data = 00 01 02 的线格式。
std::string ExpectedFrame(std::string_view verifier, unsigned char sequence) {
  const auto label = std::string("mskdsp.field-relay.v1\ndevice-a\ndsp\ntest-tunnel\n") +
      std::string(32, '\x11') + std::string(32, '\x22');
  std::array<unsigned char, 32> key{};
  unsigned int size = 0;
  if (!HMAC(EVP_sha256(), verifier.data(), static_cast<int>(verifier.size()),
            reinterpret_cast<const unsigned char *>(label.data()), label.size(), key.data(), &size) ||
      size != key.size()) return {};
  const unsigned char iv[12]{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, sequence};
  const unsigned char payload[5]{0x22, 3, 0, 1, 2};
  unsigned char out[5 + 16]{};
  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  int n = 0;
  if (!ctx || EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(), iv) != 1 ||
      EVP_EncryptUpdate(ctx.get(), out, &n, payload, 5) != 1 || n != 5 ||
      EVP_EncryptFinal_ex(ctx.get(), out + 5, &n) != 1 || n != 0 ||
      EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, 16, out + 5) != 1) return {};
  return {reinterpret_cast<const char *>(out), sizeof(out)};
}

// 与平台端同一组输入，核对两个序号、重放、方向隔离、错误标签和会话随机数隔离。
TEST(FieldRelayCipher, MatchesWireContractAndRejectsInvalidFrames) {
  std::string verifier;
  ASSERT_TRUE(mskdsp::backup::BackupDigest("test-token", &verifier).ok());
  const std::string d(32, '\x11'), p(32, '\x22');
  pa::FieldRelayCipher seal, open, opposite, other, tamper;
  ASSERT_TRUE(seal.Init(verifier, "device-a", "dsp", "test-tunnel", d, p));
  ASSERT_TRUE(open.Init(verifier, "device-a", "dsp", "test-tunnel", d, p));
  ASSERT_TRUE(opposite.Init(verifier, "device-a", "platform", "test-tunnel", d, p));
  ASSERT_TRUE(other.Init(verifier, "device-a", "dsp", "test-tunnel", p, d));
  ASSERT_TRUE(tamper.Init(verifier, "device-a", "dsp", "test-tunnel", d, p));
  rpc::TunnelFrame frame, output;
  frame.set_data(std::string("\0\1\2", 3));
  std::string first, next;
  ASSERT_TRUE(seal.Seal(frame, &first));
  ASSERT_TRUE(seal.Seal(frame, &next));
  ASSERT_EQ(first, ExpectedFrame(verifier, 0));
  ASSERT_EQ(next, ExpectedFrame(verifier, 1));
  EXPECT_FALSE(opposite.Open(first, &output));
  EXPECT_FALSE(other.Open(first, &output));
  ASSERT_TRUE(open.Open(first, &output));
  EXPECT_EQ(output.data(), frame.data());
  EXPECT_FALSE(open.Open(first, &output));
  first.back() ^= 1;
  EXPECT_FALSE(tamper.Open(first, &output));
}

// 平台普通管理隧道来自本机环回，不得借此嵌套中继。
TEST(FieldRelayAccess, RejectsLoopbackAndLocalSockets) {
  EXPECT_TRUE(pa::FieldRelayService::IsFieldPeer("ipv4:192.168.1.8:23000"));
  EXPECT_FALSE(pa::FieldRelayService::IsFieldPeer("ipv4:127.0.0.1:23000"));
  EXPECT_FALSE(pa::FieldRelayService::IsFieldPeer("ipv4:127.1.2.3:23000"));
  EXPECT_FALSE(pa::FieldRelayService::IsFieldPeer("ipv6:[::1]:23000"));
  EXPECT_FALSE(pa::FieldRelayService::IsFieldPeer("unix:/tmp/test"));
}

class TestManager final : public ModuleManagerProto::ModuleManage::Service {
public:
  grpc::Status GetRunningModuleInfo(grpc::ServerContext *, const ModuleManagerProto::Empty *,
                                    ModuleManagerProto::ModuleRunningInfos *out) override {
    ++queries;
    auto *item = out->add_module_running_info();
    item->set_module_name("DataCenter");
    item->set_outer_grpc_server("0.0.0.0:" + std::to_string(port.load()));
    return grpc::Status::OK;
  }
  std::atomic<uint16_t> port{};
  std::atomic<unsigned> queries{};
};

class FieldRelayTest : public ::testing::Test {
protected:
  static void SetUpTestSuite() { ModuleManager::Logger::ensureModuleSink("PlatformAgent"); }
  void SetUp() override {
    ASSERT_TRUE(mskdsp::backup::BackupDigest("test-token", &verifier).ok());
    service = std::make_unique<pa::FieldRelayService>(
        [&](pa::StoredPlatformAccess &saved, std::string &hash) {
          saved.config.enabled = true;
          saved.config.deviceId = "device-a";
          saved.config.sshEnabled = false;
          saved.config.managerPort = static_cast<uint16_t>(port);
          saved.revision = revision.load();
          hash = verifier;
          return true;
        },
        [&](uint64_t value) { return value == revision.load(); },
        [](std::string_view peer) { return peer.starts_with("ipv4:127.0.0.1:"); });
    grpc::ServerBuilder builder;
    builder.RegisterService(service.get());
    builder.RegisterService(&manager);
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);
    auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
    ASSERT_TRUE(channel->WaitForConnected(std::chrono::system_clock::now() + 5s));
    client = rpc::FieldRelayService::NewStub(channel);
    controlContext.set_deadline(std::chrono::system_clock::now() + 10s);
  }
  void TearDown() override {
    if (control) {
      controlContext.TryCancel();
      control->Finish();
    }
    if (server) server->Shutdown(std::chrono::system_clock::now() + 2s);
  }
  void Begin() {
    control = client->ConnectRelay(&controlContext);
    rpc::RelayPacket packet;
    packet.set_device_id("device-a");
    ASSERT_TRUE(control->Write(packet));
    ASSERT_TRUE(control->Read(&packet));
    ASSERT_EQ(packet.device_id(), "device-a");
    ASSERT_EQ(packet.nonce().size(), 32u);
    ASSERT_TRUE(packet.sealed().empty());
    ASSERT_TRUE(packet.tunnel_id().empty());
    d = packet.nonce();
    ASSERT_TRUE(send.Init(verifier, "device-a", "platform", "", d, p));
    ASSERT_TRUE(receive.Init(verifier, "device-a", "dsp", "", d, p));
    rpc::PlatformMessage welcome;
    welcome.mutable_welcome()->set_connection_id("test-connection");
    welcome.mutable_welcome()->set_heartbeat_interval_seconds(5);
    packet.set_nonce(p);
    ASSERT_TRUE(send.Seal(welcome, packet.mutable_sealed()));
    ASSERT_TRUE(control->Write(packet));
    ASSERT_TRUE(control->Read(&packet));
    rpc::DeviceMessage hello;
    ASSERT_TRUE(receive.Open(packet.sealed(), &hello));
    ASSERT_TRUE(hello.has_hello());
    EXPECT_EQ(hello.hello().device_id(), "device-a");
    EXPECT_TRUE(packet.device_id().empty());
    EXPECT_TRUE(packet.nonce().empty());
    EXPECT_TRUE(packet.tunnel_id().empty());
  }
  void Request(std::string serviceName) {
    rpc::PlatformMessage command;
    command.mutable_heartbeat_ack();
    rpc::RelayPacket packet;
    ASSERT_TRUE(send.Seal(command, packet.mutable_sealed()));
    ASSERT_TRUE(control->Write(packet));
    auto *tunnel = command.mutable_open_tunnel();
    tunnel->set_service(std::move(serviceName));
    tunnel->set_tunnel_id("test-tunnel");
    tunnel->set_attach_token("test-ticket");
    ASSERT_TRUE(send.Seal(command, packet.mutable_sealed()));
    ASSERT_TRUE(control->Write(packet));
    while (control->Read(&packet)) {
      if (!packet.tunnel_id().empty()) {
        EXPECT_EQ(packet.tunnel_id(), "test-tunnel");
        EXPECT_TRUE(packet.device_id().empty());
        EXPECT_TRUE(packet.nonce().empty());
        EXPECT_TRUE(packet.sealed().empty());
        return;
      }
      rpc::DeviceMessage message;
      ASSERT_TRUE(receive.Open(packet.sealed(), &message));
      ASSERT_TRUE(message.has_heartbeat());
    }
    FAIL() << "未收到本地附着提示";
  }
  std::unique_ptr<Stream> Attach(grpc::ClientContext &context, const std::string &nonce) {
    context.set_deadline(std::chrono::system_clock::now() + 5s);
    auto stream = client->AttachRelay(&context);
    rpc::RelayPacket packet;
    packet.set_device_id("device-a");
    packet.set_nonce(nonce);
    packet.set_tunnel_id("test-tunnel");
    EXPECT_TRUE(stream->Write(packet));
    return stream;
  }
  void Denied(const std::string &nonce) {
    grpc::ClientContext context;
    auto stream = Attach(context, nonce);
    rpc::RelayPacket packet;
    EXPECT_FALSE(stream->Read(&packet));
    const auto status = stream->Finish();
    EXPECT_FALSE(status.ok());
    EXPECT_NE(status.error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  }
  std::atomic<uint64_t> revision{1};
  std::string verifier, d;
  const std::string p = std::string(32, '\x22');
  pa::FieldRelayCipher send, receive;
  int port{};
  TestManager manager;
  std::unique_ptr<pa::FieldRelayService> service;
  std::unique_ptr<grpc::Server> server;
  std::unique_ptr<rpc::FieldRelayService::Stub> client;
  grpc::ClientContext controlContext;
  std::unique_ptr<Stream> control;
};

// 上位机不得向管理端口转发用户令牌，实际直连 ID 与请求不同时不得返回握手材料。
TEST_F(FieldRelayTest, RejectsUserMetadataAndMismatchedIdentity) {
  for (const bool userHeader : {false, true}) {
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() + 3s);
    if (userHeader) context.AddMetadata("authorization", "Bearer test-only");
    auto stream = client->ConnectRelay(&context);
    rpc::RelayPacket packet;
    packet.set_device_id(userHeader ? "device-a" : "different-device");
    stream->Write(packet);
    EXPECT_FALSE(stream->Read(&packet));
    EXPECT_EQ(stream->Finish().error_code(), grpc::StatusCode::PERMISSION_DENIED);
  }
}

// 被现场电脑篡改的确认即使结构合法也不能进入在线阶段，更不能发起受控拨号。
TEST_F(FieldRelayTest, InvalidPlatformConfirmationNeverRegisters) {
  ASSERT_NO_FATAL_FAILURE(Begin());
  rpc::PlatformMessage ack;
  ack.mutable_heartbeat_ack();
  rpc::RelayPacket packet;
  ASSERT_TRUE(send.Seal(ack, packet.mutable_sealed()));
  packet.mutable_sealed()->back() ^= 1;
  ASSERT_TRUE(control->Write(packet));
  EXPECT_FALSE(control->Read(&packet));
  const auto status = control->Finish();
  control.reset();
  EXPECT_EQ(status.error_code(), grpc::StatusCode::UNAUTHENTICATED);
  ASSERT_NO_FATAL_FAILURE(Denied(p));
}

// 未收到平台确认、随机数不匹配及重复附着均不能消费合法请求或重放已建立的流。
TEST_F(FieldRelayTest, AuthenticatesOnceAndPreservesHalfClose) {
  HalfCloseBackend backend;
  manager.port = backend.port;
  ASSERT_NO_FATAL_FAILURE(Begin());
  ASSERT_NO_FATAL_FAILURE(Denied(p));
  ASSERT_NO_FATAL_FAILURE(Request("DataCenter"));
  ASSERT_NO_FATAL_FAILURE(Denied(std::string(32, '\x23')));
  const auto before = manager.queries.load();
  grpc::ClientContext context;
  auto stream = Attach(context, p);
  rpc::RelayPacket packet;
  ASSERT_TRUE(stream->Read(&packet));
  EXPECT_GT(manager.queries.load(), before);
  EXPECT_EQ(packet.device_id(), "device-a");
  EXPECT_EQ(packet.nonce(), p);
  EXPECT_EQ(packet.tunnel_id(), "test-tunnel");
  pa::FieldRelayCipher tx, rx;
  ASSERT_TRUE(tx.Init(verifier, "device-a", "platform", "test-tunnel", d, p));
  ASSERT_TRUE(rx.Init(verifier, "device-a", "dsp", "test-tunnel", d, p));
  rpc::TunnelFrame frame;
  ASSERT_TRUE(rx.Open(packet.sealed(), &frame));
  ASSERT_TRUE(frame.has_attach());
  EXPECT_EQ(frame.attach().attach_token(), "test-ticket");
  ASSERT_NO_FATAL_FAILURE(Denied(p));
  packet.Clear();
  frame.mutable_ready();
  ASSERT_TRUE(tx.Seal(frame, packet.mutable_sealed()));
  ASSERT_TRUE(stream->Write(packet));
  std::string payload(65536, '\0');
  payload.back() = '\x7f';
  frame.set_data(payload);
  ASSERT_TRUE(tx.Seal(frame, packet.mutable_sealed()));
  ASSERT_TRUE(stream->Write(packet));
  frame.mutable_half_close();
  ASSERT_TRUE(tx.Seal(frame, packet.mutable_sealed()));
  ASSERT_TRUE(stream->Write(packet));
  std::string result;
  bool halfClosed = false, closed = false;
  while (stream->Read(&packet)) {
    ASSERT_TRUE(rx.Open(packet.sealed(), &frame));
    if (frame.has_data()) {
      ASSERT_FALSE(halfClosed);
      result += frame.data();
    } else if (frame.has_half_close()) {
      halfClosed = true;
    } else {
      ASSERT_TRUE(frame.has_close());
      ASSERT_TRUE(halfClosed);
      closed = true;
      ASSERT_TRUE(tx.Seal(frame, packet.mutable_sealed()));
      ASSERT_TRUE(stream->Write(packet));
      stream->WritesDone();
    }
  }
  EXPECT_TRUE(closed);
  EXPECT_TRUE(stream->Finish().ok());
  EXPECT_TRUE(result == payload + "尾部");
}

// 已打开的控制流收到同一份密封开通消息两次时，第二次必须拒绝且所有未领取票据失效。
TEST_F(FieldRelayTest, ReplayedControlPacketRevokesPendingTicket) {
  ASSERT_NO_FATAL_FAILURE(Begin());
  rpc::PlatformMessage message;
  message.mutable_heartbeat_ack();
  rpc::RelayPacket packet;
  ASSERT_TRUE(send.Seal(message, packet.mutable_sealed()));
  ASSERT_TRUE(control->Write(packet));
  auto *open = message.mutable_open_tunnel();
  open->set_service("ModuleManager");
  open->set_tunnel_id("test-tunnel");
  open->set_attach_token("test-ticket");
  ASSERT_TRUE(send.Seal(message, packet.mutable_sealed()));
  ASSERT_TRUE(control->Write(packet));
  rpc::RelayPacket hint;
  ASSERT_TRUE(control->Read(&hint));
  ASSERT_EQ(hint.tunnel_id(), "test-tunnel");
  ASSERT_TRUE(control->Write(packet));
  EXPECT_FALSE(control->Read(&hint));
  const auto status = control->Finish();
  control.reset();
  EXPECT_FALSE(status.ok());
  EXPECT_NE(status.error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  ASSERT_NO_FATAL_FAILURE(Denied(p));
}

// 与原有拨号逻辑相同，SSH 关闭时无法取得附着票据且平台收到明确失败。
TEST_F(FieldRelayTest, DisabledMaintenanceDoesNotAttach) {
  ASSERT_NO_FATAL_FAILURE(Begin());
  ASSERT_NO_FATAL_FAILURE(Request("ssh"));
  ASSERT_NO_FATAL_FAILURE(Denied(p));
  rpc::RelayPacket packet;
  while (control->Read(&packet)) {
    rpc::DeviceMessage message;
    ASSERT_TRUE(receive.Open(packet.sealed(), &message));
    if (message.has_heartbeat()) continue;
    ASSERT_TRUE(message.has_tunnel_failure());
    EXPECT_EQ(message.tunnel_failure().tunnel_id(), "test-tunnel");
    return;
  }
  FAIL() << "缺少受控目标失败通知";
}

// 会话中修改设备配置后，正在等待配对的流也应立即结束，不能继续持有后端。
TEST_F(FieldRelayTest, RevisionChangeCancelsControlAndActiveTunnel) {
  HalfCloseBackend backend;
  manager.port = backend.port;
  ASSERT_NO_FATAL_FAILURE(Begin());
  ASSERT_NO_FATAL_FAILURE(Request("DataCenter"));
  grpc::ClientContext context;
  auto stream = Attach(context, p);
  rpc::RelayPacket packet;
  ASSERT_TRUE(stream->Read(&packet));
  ++revision;
  EXPECT_FALSE(stream->Read(&packet));
  const auto status = stream->Finish();
  EXPECT_FALSE(status.ok());
  EXPECT_NE(status.error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
  while (control->Read(&packet)) EXPECT_TRUE(packet.tunnel_id().empty());
  const auto ended = control->Finish();
  control.reset();
  EXPECT_FALSE(ended.ok());
  EXPECT_NE(ended.error_code(), grpc::StatusCode::DEADLINE_EXCEEDED);
}
}  // namespace
