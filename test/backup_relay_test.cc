#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <optional>
#include <memory>
#include <string>
#include <vector>

#include "BackupCipher.h"
#include "BackupRelay.h"
#include "ModbusRTU.pb.h"
#include "PlatformAccessStore.h"
#include "mskdsp/ConfigDatabase.h"

namespace {
using namespace std::chrono_literals;
namespace b = mskdsp::backup;
namespace rpc = mskdsp::platform::remote::v1;
namespace pa = mskdsp::platformagent;
using Frames = std::vector<rpc::BackupFrame>;

grpc::Status Open(const b::BackupIdentity &identity, const Frames &frames, std::string *plain) {
  rpc::BackupHeader header;
  std::size_t pos = 0;
  return b::ReadRestore(identity, [&](rpc::BackupFrame *frame) {
    if (pos >= frames.size()) return false;
    *frame = frames[pos++];
    return true;
  }, &header, plain);
}

// 恢复包即使使用相同明文也有独立随机数，不能截断、换设备、改头或把上传包当作恢复包。
TEST(BackupCipher, AuthenticatesHeaderAndEveryChunkBeforeReturningPlaintext) {
  b::BackupIdentity identity{"field-A", "fixture-secret", true};
  b::Snapshot source;
  source.payload.assign(2 * b::kFrameBytes + 13, 'a');
  ASSERT_TRUE(b::BackupDigest(source.payload, &source.sha256).ok());
  rpc::BackupHeader header;
  header.set_purpose("restore");
  header.mutable_restore()->set_target_device_id(identity.device_id);
  header.set_source_sn("001");
  header.set_target_sn("002");
  Frames frames;
  const auto collect = [&](const rpc::BackupFrame &frame) { frames.push_back(frame); return true; };
  ASSERT_TRUE(b::WriteEncrypted(identity, source, header, collect).ok());
  ASSERT_GE(frames.size(), 4U);
  const auto original = frames;
  std::string plain;
  ASSERT_TRUE(Open(identity, frames, &plain).ok());
  EXPECT_EQ(plain, source.payload);
  for (const auto &frame : frames) EXPECT_LE(frame.data().size(), b::kFrameBytes);
  frames.clear();
  ASSERT_TRUE(b::WriteEncrypted(identity, source, header, collect).ok());
  EXPECT_NE(original.front().header(), frames.front().header());
  frames = original;
  rpc::BackupHeader changed;
  ASSERT_TRUE(changed.ParseFromString(frames.front().header()));
  changed.set_source_sn("003");
  frames.front().set_header(changed.SerializeAsString());
  EXPECT_FALSE(Open(identity, frames, &plain).ok());
  EXPECT_TRUE(plain.empty());
  frames = original;
  frames[1].mutable_data()->at(0) ^= 1;
  EXPECT_FALSE(Open(identity, frames, &plain).ok());
  EXPECT_TRUE(plain.empty());
  frames = original;
  frames.pop_back();
  EXPECT_FALSE(Open(identity, frames, &plain).ok());
  frames = original;
  frames[1].mutable_data()->push_back('b');
  EXPECT_FALSE(Open(identity, frames, &plain).ok());
  EXPECT_FALSE(Open({"field-B", identity.token, false}, original, &plain).ok());
  EXPECT_FALSE(Open({identity.device_id, "rotated", true}, original, &plain).ok());
  frames.clear();
  header.Clear();
  header.set_purpose("upload");
  ASSERT_TRUE(b::WriteEncrypted(identity, source, header, collect).ok());
  EXPECT_FALSE(Open(identity, frames, &plain).ok());
}

// 确认许可按原始序列化字节核对，设备或用途改变不能产生相同许可。
TEST(BackupCipher, PermitIsBoundToTargetCredentialsAndOriginalBytes) {
  b::BackupIdentity id{"first", "fixture-secret", true};
  rpc::RestorePermit permit;
  rpc::RestoreConfirmation confirmation;
  confirmation.mutable_selection()->set_target_device_id("first");
  confirmation.set_confirmed(true);
  permit.set_confirmation(confirmation.SerializeAsString());
  ASSERT_TRUE(b::PermitMac(id, permit.confirmation(), permit.mutable_mac()).ok());
  rpc::RestoreConfirmation result;
  EXPECT_TRUE(b::VerifyPermit(id, permit, &result).ok());
  EXPECT_FALSE(b::VerifyPermit({"second", id.token, true}, permit, &result).ok());
  confirmation.set_include_network(true);
  permit.set_confirmation(confirmation.SerializeAsString());
  EXPECT_FALSE(b::VerifyPermit(id, permit, &result).ok());
  permit.clear_mac();
  EXPECT_FALSE(b::VerifyPermit(id, permit, &result).ok());
}

class TestPlatform final : public rpc::BackupService::Service {
public:
  grpc::Status GetBackupHead(grpc::ServerContext *ctx, const rpc::BackupTarget *request, rpc::BackupHead *head) override {
    if (!Authenticated(ctx) || request->device_id() != "test-dsp") return grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "认证失败");
    if (unavailable) return grpc::Status(grpc::StatusCode::UNAVAILABLE, "暂不可用");
    if (latest.has_value()) *head->mutable_latest() = *latest;
    if (invalidHead) head->mutable_latest()->set_schema_version(9);
    return grpc::Status::OK;
  }

  grpc::Status UploadBackup(grpc::ServerContext *ctx, grpc::ServerReader<rpc::BackupFrame> *reader, rpc::BackupRecord *record) override {
    if (!Authenticated(ctx)) return grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "认证失败");
    rpc::BackupFrame frame;
    rpc::BackupHeader header;
    if (!reader->Read(&frame) || !header.ParseFromString(frame.header()) || !frame.data().empty() ||
        header.purpose() != "upload" || header.device_id() != "test-dsp" || header.base_id() != (latest ? latest->snapshot_id() : ""))
      return grpc::Status(grpc::StatusCode::ABORTED, "基线不一致");
    size_t length = 0;
    while (reader->Read(&frame)) {
      if (!frame.header().empty() || frame.data().empty() || frame.data().size() > b::kFrameBytes)
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "无效帧");
      length += frame.data().size();
    }
    if (length != header.byte_count() + 16) return grpc::Status(grpc::StatusCode::DATA_LOSS, "截断");
    record->set_snapshot_id(std::string(32, uploads++ == 0 ? 'a' : 'b'));
    record->set_device_id(header.device_id());
    record->set_sha256(header.sha256());
    record->set_schema_version(1);
    record->set_section_count(header.section_count());
    record->set_byte_count(header.byte_count());
    latest = *record;
    if (invalidReceipt) record->set_section_count(record->section_count() + 1);
    return grpc::Status::OK;
  }
  std::atomic<unsigned> uploads{0};
  std::atomic_bool unavailable{false};
  std::atomic_bool invalidHead{false}, invalidReceipt{false};

private:
  std::optional<rpc::BackupRecord> latest;
  static bool Authenticated(const grpc::ServerContext *ctx) {
    auto metadata = [&](const char *key) {
      const auto &entries = ctx->client_metadata();
      auto found = entries.find(key);
      return found == entries.end() ? std::string() : std::string(found->second.data(), found->second.size());
    };
    return metadata("authorization") == "Bearer test-token" && metadata("x-mskdsp-backup-mode") == "direct";
  }
};

class BackupRelayTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto pattern = (std::filesystem::current_path() / "mskdsp-backup-XXXXXX").string();
    auto *root = ::mkdtemp(pattern.data());
    ASSERT_NE(root, nullptr);
    dir = root;
    pa::StoredPlatformAccess settings;
    settings.revision = 1;
    settings.config.deviceId = "test-dsp";
    settings.config.token = "test-token";
    settings.config.enabled = true;
    ASSERT_EQ(pa::PlatformAccessStore(dir / "platform_access.json").Save(settings), pa::PlatformAccessSave::Durable);
    relay = std::make_unique<b::BackupRelay>(b::SnapshotStore(dir),
        [&] { return b::BackupIdentity{"test-dsp", "test-token", online.load()}; },
        [&] { return std::unique_lock(access, std::try_to_lock); },
        [&] { return ready.load(); }, [&] { ++restarts; });
    grpc::ServerBuilder builder;
    int port = 0;
    builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
    builder.RegisterService(relay.get());
    builder.RegisterService(&platform);
    server = builder.BuildAndStart();
    ASSERT_NE(server, nullptr);
    auto channel = grpc::CreateChannel("127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials());
    ASSERT_TRUE(channel->WaitForConnected(std::chrono::system_clock::now() + 5s));
    client = rpc::BackupRelayService::NewStub(channel);
    remote = rpc::BackupService::NewStub(channel);
  }
  void TearDown() override {
    if (server) server->Shutdown();
    if (!dir.empty()) std::filesystem::remove_all(dir);
  }
  void ChangeConfig() {
    ModbusRTUProto::MqttConfig cfg;
    cfg.set_host("broker.local");
    cfg.set_port(1883);
    cfg.set_client_id("test-client");
    ASSERT_TRUE(mskdsp::ConfigDatabase(dir / "config.db").SaveBlob("ModbusRTU", "mqtt",
                cfg.GetTypeName(), cfg.SerializeAsString()).ok());
  }
  grpc::Status Probe(rpc::BackupStatus *response, bool prepare = false) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    rpc::BackupProbe request;
    request.set_prepare_restore(prepare);
    return client->GetBackupStatus(&ctx, request, response);
  }
  grpc::Status Apply(const rpc::RestoreConfirmation &confirmation, rpc::RestoreResult *result) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    rpc::RestorePermit permit;
    permit.set_confirmation(confirmation.SerializeAsString());
    auto status = b::PermitMac(identity, permit.confirmation(), permit.mutable_mac());
    if (!status.ok()) return status;
    return client->ApplyRestore(&ctx, permit, result);
  }
  void PreviewReplacement(rpc::RestoreConfirmation *confirmation) {
    b::Snapshot source;
    ASSERT_TRUE(b::SnapshotStore(dir).Capture(&source).ok());
    ChangeConfig();
    rpc::BackupStatus current;
    ASSERT_TRUE(Probe(&current, true).ok());
    ASSERT_EQ(current.request_id().size(), 32U);
    rpc::BackupHeader header;
    header.set_purpose("restore");
    header.set_source_sn("0001");
    header.set_target_sn("0002");
    auto *selection = header.mutable_restore();
    selection->set_snapshot_id(std::string(32, 'f'));
    selection->set_source_device_id("old-dsp");
    selection->set_target_device_id(identity.device_id);
    selection->set_current_sha256(current.sha256());
    selection->set_request_id(current.request_id());
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    rpc::RestorePreview preview;
    auto writer = client->PreviewRestore(&ctx, &preview);
    ASSERT_TRUE(b::WriteEncrypted(identity, source, header, [&](const rpc::BackupFrame &frame) {
      return writer->Write(frame);
    }).ok());
    ASSERT_TRUE(writer->WritesDone());
    const auto status = writer->Finish();
    ASSERT_TRUE(status.ok()) << status.error_message();
    EXPECT_EQ(preview.source_sn(), "0001");
    EXPECT_EQ(preview.target_sn(), "0002");
    EXPECT_GT(preview.changes_size(), 0);
    *confirmation->mutable_selection() = preview.selection();
    confirmation->set_source_sn(preview.source_sn());
    confirmation->set_target_sn(preview.target_sn());
    confirmation->set_confirmed(true);
  }
  const b::BackupIdentity identity{"test-dsp", "test-token", true};
  std::atomic_bool online{true}, ready{true};
  std::atomic<unsigned> restarts{0};
  std::filesystem::path dir;
  TestPlatform platform;
  std::unique_ptr<b::BackupRelay> relay;
  std::timed_mutex access;
  std::unique_ptr<grpc::Server> server;
  std::unique_ptr<rpc::BackupRelayService::Stub> client;
  std::unique_ptr<rpc::BackupService::Stub> remote;
};

// 启动和接入设置保存中拒绝部分配置，首次无需人工编辑，平台故障不冒充空历史。
TEST_F(BackupRelayTest, DirectFirstBackupAndDigestDeduplication) {
  ready = false;
  rpc::BackupStatus current;
  EXPECT_FALSE(Probe(&current).ok());
  ready = true;
  {
    std::unique_lock saving(access);
    EXPECT_FALSE(Probe(&current).ok());
  }
  EXPECT_TRUE(Probe(&current).ok());
  platform.unavailable = true;
  EXPECT_FALSE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 0U);
  platform.unavailable = false;
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 1U);
  ChangeConfig();
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 2U);
}

// 事务已提交但回执损坏时先报错，下一次按平台真实版本去重，不能制造空首备。
TEST_F(BackupRelayTest, RejectsInconsistentVersionHeadAndReceipt) {
  platform.invalidReceipt = true;
  EXPECT_FALSE(relay->SyncOnce(*remote, {}).ok());
  platform.invalidReceipt = false;
  platform.invalidHead = true;
  EXPECT_FALSE(relay->SyncOnce(*remote, {}).ok());
  platform.invalidHead = false;
  EXPECT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 1U);
}

// 设备远程离线仍可现场读密文，但更换设备和读后发生变更必须拒绝本次中转。
TEST_F(BackupRelayTest, OfflineRelayIsBoundToIdentityAndObservedDigest) {
  online = false;
  rpc::BackupStatus current;
  ASSERT_TRUE(Probe(&current).ok());
  EXPECT_EQ(current.platform_target(), pa::kPlatformTarget);
  rpc::BackupExport request;
  request.set_device_id("other");
  request.set_expected_sha256(current.sha256());
  auto transfer = [&] {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    auto reader = client->ExportBackup(&ctx, request);
    rpc::BackupFrame frame;
    while (reader->Read(&frame)) EXPECT_EQ(frame.SerializeAsString().find("test-token"), std::string::npos);
    return reader->Finish();
  };
  EXPECT_FALSE(transfer().ok());
  request.set_device_id(current.device_id());
  EXPECT_TRUE(transfer().ok());
  ChangeConfig();
  EXPECT_FALSE(transfer().ok());
}

// 预演不影响运行，换机须再次确认，回环远程通道不能覆盖网络，重复许可不会再次重启。
TEST_F(BackupRelayTest, RequiresReplacementConfirmationAndSingleUsePermit) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation));
  rpc::RestoreResult result;
  EXPECT_EQ(restarts.load(), 0U);
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  confirmation.set_confirm_replacement(true);
  confirmation.set_include_network(true);
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  confirmation.set_include_network(false);
  EXPECT_EQ(restarts.load(), 0U);
  const auto status = Apply(confirmation, &result);
  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_EQ(result.state(), "pending");
  EXPECT_EQ(restarts.load(), 1U);
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  EXPECT_EQ(restarts.load(), 1U);
  ASSERT_TRUE(b::SnapshotStore(dir).RecoverPending().ok());
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + 5s);
  rpc::RestoreLookup lookup;
  lookup.set_device_id(identity.device_id);
  lookup.set_request_id(confirmation.selection().request_id());
  ASSERT_TRUE(client->GetRestoreResult(&ctx, lookup, &result).ok());
  EXPECT_EQ(result.state(), "applied");
}

// 预演之后的新挑战淘汰旧许可，不能把旧来源或新摘要拼接进已有确认。
TEST_F(BackupRelayTest, FreshChallengeInvalidatesPreviousPreview) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation));
  confirmation.set_confirm_replacement(true);
  rpc::BackupStatus next;
  ASSERT_TRUE(Probe(&next, true).ok());
  EXPECT_NE(next.request_id(), confirmation.selection().request_id());
  rpc::RestoreResult result;
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  EXPECT_EQ(restarts.load(), 0U);
}
}  // namespace
