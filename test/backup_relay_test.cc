#include <grpcpp/grpcpp.h>
#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <sys/xattr.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "BackupCipher.h"
#include "BackupRelay.h"
#include "ModbusRTU.pb.h"
#include "PlatformAccessStore.h"
#include "PlatformAccessSupervisor.h"
#include "VerticalMaintenance.h"
#include "mskdsp/ConfigDatabase.h"

namespace {
using namespace std::chrono_literals;
namespace b = mskdsp::backup;
namespace rpc = mskdsp::platform::remote::v1;
namespace pa = mskdsp::platformagent;
using Frames = std::vector<rpc::BackupFrame>;

// 使用测试令牌模拟接收端，独立核对用途对应的密钥及明文，不比较随机数和密文本身。
void OpenUpload(const Frames &frames, rpc::BackupHeader *header, std::string *plain,
                const std::string &purpose = "upload") {
  ASSERT_GE(frames.size(), 2u);
  const auto &aad = frames.front().header();
  ASSERT_TRUE(header->ParseFromString(aad));
  ASSERT_EQ(header->purpose(), purpose);
  ASSERT_EQ(header->nonce().size(), 12u);
  std::string body;
  for (size_t i = 1; i < frames.size(); ++i) body += frames[i].data();
  ASSERT_EQ(body.size(), header->byte_count() + 16);
  std::string verifier;
  ASSERT_TRUE(b::BackupDigest("test-token", &verifier).ok());
  const auto label = "mskdsp/config-backup/v1/" + purpose + "/" + header->device_id();
  std::array<unsigned char, 32> key{};
  unsigned count = 0;
  const auto data = [](const std::string &s) { return reinterpret_cast<const unsigned char *>(s.data()); };
  ASSERT_NE(HMAC(EVP_sha256(), verifier.data(), static_cast<int>(verifier.size()), data(label), label.size(),
                 key.data(), &count), nullptr);
  ASSERT_EQ(count, key.size());
  std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
  ASSERT_TRUE(ctx);
  ASSERT_EQ(EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, key.data(), data(header->nonce())), 1);
  int size = 0;
  ASSERT_EQ(EVP_DecryptUpdate(ctx.get(), nullptr, &size, data(aad), static_cast<int>(aad.size())), 1);
  plain->resize(body.size());
  auto *out = reinterpret_cast<unsigned char *>(plain->data());
  ASSERT_EQ(EVP_DecryptUpdate(ctx.get(), out, &size, data(body), static_cast<int>(body.size() - 16)), 1);
  ASSERT_EQ(EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, 16, body.data() + body.size() - 16), 1);
  int tail = 0;
  ASSERT_EQ(EVP_DecryptFinal_ex(ctx.get(), out + size, &tail), 1);
  plain->resize(static_cast<size_t>(size + tail));
  std::string digest;
  ASSERT_TRUE(b::BackupDigest(*plain, &digest).ok());
  ASSERT_EQ(header->sha256(), digest);
}

bool ReportsBusy(const grpc::ClientContext &context) {
  const auto &metadata = context.GetServerTrailingMetadata();
  const auto found = metadata.find("x-mskdsp-backup-reason");
  if (found == metadata.end()) return false;
  EXPECT_EQ(metadata.count("x-mskdsp-backup-reason"), 1u);
  EXPECT_EQ(std::string(found->second.data(), found->second.size()), "busy");
  return true;
}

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

// 显式范围必须单独派生传输密钥，不接受旧用途、空选、未知位或省略范围的新版包。
TEST(BackupCipher, ScopedPurposeRequiresAValidExplicitSelection) {
  const b::BackupIdentity identity{"test-dsp", "test-token", true};
  b::Snapshot source;
  source.schema_version = 2;
  source.payload = "snapshot";
  ASSERT_TRUE(b::BackupDigest(source.payload, &source.sha256).ok());
  rpc::BackupHeader header;
  header.set_source_sn("001");
  header.set_target_sn("002");
  header.set_purpose("restore-scoped");
  auto *selection = header.mutable_restore();
  selection->set_target_device_id(identity.device_id);
  Frames frames;
  const auto collect = [&](const rpc::BackupFrame &frame) { frames.push_back(frame); return true; };
  EXPECT_FALSE(b::WriteEncrypted(identity, source, header, collect).ok());
  for (const auto invalid : {0u, 8u, 18u, 4097u, 8209u, 10241u, 16385u, 0xffffffffu}) {
    selection->set_scope_mask(invalid);
    EXPECT_FALSE(b::WriteEncrypted(identity, source, header, collect).ok());
  }
  selection->set_scope_mask(2);
  header.set_purpose("restore");
  EXPECT_FALSE(b::WriteEncrypted(identity, source, header, collect).ok());
  EXPECT_TRUE(frames.empty());
  header.set_purpose("restore-scoped");
  ASSERT_TRUE(b::WriteEncrypted(identity, source, header, collect).ok());
  std::string plain;
  rpc::BackupHeader actual;
  ASSERT_NO_FATAL_FAILURE(OpenUpload(frames, &actual, &plain, "restore-scoped"));
  EXPECT_EQ(plain, source.payload);
  ASSERT_TRUE(Open(identity, frames, &plain).ok());
  EXPECT_EQ(plain, source.payload);
  actual.mutable_restore()->clear_scope_mask();
  frames.front().set_header(actual.SerializeAsString());
  EXPECT_FALSE(Open(identity, frames, &plain).ok());
  EXPECT_TRUE(plain.empty());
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
    received = {frame};
    while (reader->Read(&frame)) {
      received.push_back(frame);
      if (!frame.header().empty() || frame.data().empty() || frame.data().size() > b::kFrameBytes)
        return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "无效帧");
      length += frame.data().size();
    }
    if (length != header.byte_count() + 16) return grpc::Status(grpc::StatusCode::DATA_LOSS, "截断");
    record->set_snapshot_id(std::string(32, uploads++ == 0 ? 'a' : 'b'));
    record->set_device_id(header.device_id());
    record->set_sha256(header.sha256());
    record->set_schema_version(header.schema_version());
    record->set_address_state(header.address_state());
    record->set_device_state(header.device_state());
    record->set_section_count(header.section_count());
    record->set_byte_count(header.byte_count());
    latest = *record;
    if (invalidReceipt) record->set_section_count(record->section_count() + 1);
    return grpc::Status::OK;
  }
  Frames received;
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
    ASSERT_NO_FATAL_FAILURE(BuildRelay());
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
  virtual void BuildRelay() {
    relay = std::make_unique<b::BackupRelay>(b::SnapshotStore(dir),
        [&] { return b::BackupIdentity{"test-dsp", "test-token", online.load()}; },
        [&] {
          std::unique_lock lock(access, std::try_to_lock);
          if (!lock.owns_lock()) waitingForAccess.release();
          return lock;
        },
        [&] { return ready.load(); }, [&] { ++restarts; });
  }
  void TearDown() override {
    if (server) server->Shutdown();
    if (!dir.empty()) std::filesystem::remove_all(dir);
  }
  void ChangeConfig(const char *host = "broker.local") {
    ModbusRTUProto::MqttConfig cfg;
    cfg.set_host(host);
    cfg.set_port(1883);
    cfg.set_client_id("test-client");
    ASSERT_TRUE(mskdsp::ConfigDatabase(dir / "config.db").SaveBlob("ModbusRTU", "mqtt",
                cfg.GetTypeName(), cfg.SerializeAsString()).ok());
  }
  void PublishVertical(long long when, std::string_view state, std::string_view route = "Yg==",
                       std::string_view cert = "ZA==") {
    const auto path = dir / "vertical-backup.json";
    std::ofstream output(path);
    output << R"({"version":1,"captured_at":)" << when
           << R"(,"address_state":"ready","addresses":["1.1.1.1","1.1.1.2","1.1.1.3","1.1.2.1","1.1.2.2","1.1.2.3"],)"
           << R"("device_state":")" << state;
    if (state == "ready") {
      output << R"(","tables":{"network":"YQ==","routes":")" << route
             << R"(","tunnels":"","policies":""},"certificates":[{"name":"gateway.cer","data":")"
             << cert << R"("}]})";
    } else {
      output << R"(","tables":{},"certificates":[]})";
    }
    output.close();
    ASSERT_TRUE(output.good());
    std::filesystem::permissions(path, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
  }
  grpc::Status Probe(rpc::BackupStatus *response, bool prepare = false, bool *busy = nullptr,
                     std::string *reason = nullptr) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    rpc::BackupProbe request;
    request.set_prepare_restore(prepare);
    auto status = client->GetBackupStatus(&ctx, request, response);
    if (busy) *busy = ReportsBusy(ctx);
    if (reason && status.ok()) {
      const auto &metadata = ctx.GetServerInitialMetadata();
      const auto entry = metadata.find("x-mskdsp-vertical-reason");
      *reason = entry == metadata.end() ? "" : std::string(entry->second.data(), entry->second.size());
    }
    return status;
  }
  grpc::Status Transfer(const rpc::BackupExport &request, const rpc::BackupStatus &observed,
                        Frames *output = nullptr) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 10s);
    auto reader = client->ExportBackup(&ctx, request);
    rpc::BackupFrame frame;
    rpc::BackupHeader header;
    std::size_t frames = 0, ciphertext = 0;
    while (reader->Read(&frame)) {
      if (output) output->push_back(frame);
      EXPECT_EQ(frame.SerializeAsString().find("test-token"), std::string::npos);
      if (frames++ == 0) {
        EXPECT_TRUE(header.ParseFromString(frame.header()));
        EXPECT_TRUE(frame.data().empty());
      } else {
        EXPECT_TRUE(frame.header().empty());
        EXPECT_GT(frame.data().size(), 0u);
        EXPECT_LE(frame.data().size(), b::kFrameBytes);
        ciphertext += frame.data().size();
      }
    }
    const auto status = reader->Finish();
    if (status.ok()) {
      EXPECT_FALSE(ReportsBusy(ctx));
      EXPECT_GT(frames, 1u);
      EXPECT_EQ(header.purpose(), "upload");
      EXPECT_EQ(header.device_id(), observed.device_id());
      EXPECT_EQ(header.sha256(), observed.sha256());
      EXPECT_EQ(header.byte_count(), observed.byte_count());
      EXPECT_EQ(header.section_count(), observed.section_count());
      EXPECT_EQ(header.schema_version(), observed.schema_version());
      EXPECT_EQ(header.address_state(), observed.address_state());
      EXPECT_EQ(header.device_state(), observed.device_state());
      EXPECT_EQ(ciphertext, observed.byte_count() + 16);
    } else {
      EXPECT_EQ(frames, 0u);
    }
    return status;
  }
  grpc::Status Apply(const rpc::RestoreConfirmation &confirmation, rpc::RestoreResult *result,
                     bool *busy = nullptr, grpc::ClientContext *provided = nullptr) {
    grpc::ClientContext local;
    auto &ctx = provided ? *provided : local;
    if (!provided) ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    rpc::RestorePermit permit;
    permit.set_confirmation(confirmation.SerializeAsString());
    auto status = b::PermitMac(identity, permit.confirmation(), permit.mutable_mac());
    if (!status.ok()) return status;
    status = client->ApplyRestore(&ctx, permit, result);
    if (busy) *busy = ReportsBusy(ctx);
    return status;
  }
  grpc::Status Lookup(const rpc::RestoreConfirmation &confirmation, rpc::RestoreResult *result) {
    grpc::ClientContext ctx;
    ctx.set_deadline(std::chrono::system_clock::now() + 5s);
    rpc::RestoreLookup lookup;
    lookup.set_device_id(identity.device_id);
    lookup.set_request_id(confirmation.selection().request_id());
    return client->GetRestoreResult(&ctx, lookup, result);
  }
  void PreviewReplacement(rpc::RestoreConfirmation *confirmation, bool probeWhileStreaming = false,
                          std::optional<uint32_t> scope = std::nullopt,
                          std::optional<std::string> expectedConflict = std::nullopt) {
    if (scope) {
      PublishVertical(std::chrono::system_clock::to_time_t(std::chrono::system_clock::now()), "ready");
      std::ofstream(dir / "module_manager.jsonc") << R"({"auto_start_modules":["CellularDialer"]})";
    }
    b::Snapshot source;
    ASSERT_TRUE(b::SnapshotStore(dir).Capture(&source).ok());
    if (scope) std::ofstream(dir / "module_manager.jsonc") << R"({"auto_start_modules":[]})";
    ChangeConfig();
    rpc::BackupStatus current;
    ASSERT_TRUE(Probe(&current, true).ok());
    ASSERT_EQ(current.request_id().size(), 32U);
    rpc::BackupHeader header;
    header.set_purpose(scope ? "restore-scoped" : "restore");
    header.set_source_sn("0001");
    header.set_target_sn("0002");
    auto *selection = header.mutable_restore();
    if (scope) selection->set_scope_mask(*scope);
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
      if (!writer->Write(frame)) return false;
      if (probeWhileStreaming && !frame.header().empty()) {
        rpc::BackupStatus concurrent;
        EXPECT_TRUE(Probe(&concurrent).ok());
        EXPECT_EQ(concurrent.sha256(), current.sha256());
      }
      return true;
    }).ok());
    ASSERT_TRUE(writer->WritesDone());
    const auto status = writer->Finish();
    if (expectedConflict) {
      ASSERT_EQ(status.error_code(), grpc::StatusCode::FAILED_PRECONDITION);
      EXPECT_EQ(status.error_message(), "恢复配置存在引用冲突");
      const auto &metadata = ctx.GetServerTrailingMetadata();
      const auto key = "x-mskdsp-restore-conflict-bin";
      if (expectedConflict->empty()) {
        EXPECT_EQ(metadata.count(key), 0u);
      } else {
        ASSERT_EQ(metadata.count(key), 1u);
        const auto entry = metadata.find(key);
        const std::string message(entry->second.data(), entry->second.size());
        EXPECT_TRUE(message.starts_with("恢复冲突："));
        EXPECT_NE(message.find(*expectedConflict), std::string::npos);
      }
      EXPECT_FALSE(preview.has_selection());
      return;
    }
    ASSERT_TRUE(status.ok()) << status.error_message();
    EXPECT_EQ(preview.source_sn(), "0001");
    EXPECT_EQ(preview.target_sn(), "0002");
    EXPECT_EQ(preview.selection().has_scope_mask(), scope.has_value());
    EXPECT_EQ(preview.selection().scope_mask(), scope.value_or(0));
    EXPECT_EQ(preview.accepted_scope_mask(), scope.value_or(0));
    EXPECT_EQ(preview.changes_size(), (!scope || (*scope & 1u)) ? 1 : 0);
    EXPECT_EQ(preview.dispatch_changes_size(), (scope && (*scope & 2u)) ? 1 : 0);
    EXPECT_EQ(preview.network_changed(), scope && (*scope & 2u));
    *confirmation->mutable_selection() = preview.selection();
    confirmation->set_source_sn(preview.source_sn());
    confirmation->set_target_sn(preview.target_sn());
    confirmation->set_confirmed(true);
    confirmation->set_include_dispatch(scope && (*scope & 2u));
    confirmation->set_include_vertical(scope && (*scope & 4u));
  }
  const b::BackupIdentity identity{"test-dsp", "test-token", true};
  std::atomic_bool online{true}, ready{true};
  std::atomic<unsigned> restarts{0};
  std::filesystem::path dir;
  TestPlatform platform;
  std::unique_ptr<b::BackupRelay> relay;
  std::timed_mutex access;
  std::counting_semaphore<> waitingForAccess{0};
  std::unique_ptr<grpc::Server> server;
  std::unique_ptr<rpc::BackupRelayService::Stub> client;
  std::unique_ptr<rpc::BackupService::Stub> remote;
};

// 启动和接入设置保存中拒绝部分配置，首次无需人工编辑，平台故障不冒充空历史。
TEST_F(BackupRelayTest, DirectFirstBackupAndDigestDeduplication) {
  ready = false;
  rpc::BackupStatus current;
  bool busy = false;
  EXPECT_EQ(Probe(&current, false, &busy).error_code(), grpc::StatusCode::RESOURCE_EXHAUSTED);
  EXPECT_TRUE(busy);
  ready = true;
  {
    std::unique_lock saving(access);
    EXPECT_EQ(Probe(&current, false, &busy).error_code(), grpc::StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_TRUE(busy);
  }
  EXPECT_TRUE(Probe(&current, false, &busy).ok());
  EXPECT_FALSE(busy);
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

// 相同配置直传和断网代传解密后逐字节一致，采集时间不生成新版本，纵密独立变更必须上传。
TEST_F(BackupRelayTest, BothChannelsExportIdenticalVerticalAndBusinessContent) {
  ChangeConfig();
  const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  PublishVertical(now - 60, "ready");
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  rpc::BackupHeader direct, relayed;
  std::string a, bpayload;
  ASSERT_NO_FATAL_FAILURE(OpenUpload(platform.received, &direct, &a));
  EXPECT_EQ(direct.schema_version(), 2u);
  EXPECT_EQ(direct.address_state(), "ready");
  EXPECT_EQ(direct.device_state(), "ready");
  EXPECT_NE(a.find("1.1.2.3"), std::string::npos);
  EXPECT_NE(a.find("Yg=="), std::string::npos);
  EXPECT_NE(a.find("gateway.cer"), std::string::npos);
  EXPECT_NE(a.find("ZA=="), std::string::npos);
  EXPECT_NE(a.find("broker.local"), std::string::npos);
  PublishVertical(now, "ready");
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 1u);
  online = false;
  rpc::BackupStatus status;
  ASSERT_TRUE(Probe(&status).ok());
  rpc::BackupExport request;
  request.set_device_id(status.device_id());
  request.set_expected_sha256(status.sha256());
  Frames frames;
  ASSERT_TRUE(Transfer(request, status, &frames).ok());
  ASSERT_NO_FATAL_FAILURE(OpenUpload(frames, &relayed, &bpayload));
  EXPECT_EQ(a, bpayload);
  EXPECT_EQ(direct.sha256(), relayed.sha256());
  EXPECT_EQ(direct.section_count(), relayed.section_count());
  EXPECT_EQ(direct.address_state(), relayed.address_state());
  EXPECT_EQ(direct.device_state(), relayed.device_state());
  PublishVertical(now, "ready", "Yw==");
  EXPECT_FALSE(Transfer(request, status).ok());
  online = true;
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 2u);
  PublishVertical(now, "ready", "Yw==", "ZQ==");
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 3u);
  PublishVertical(now - 3600, "ready", "Yw==");
  ASSERT_TRUE(Probe(&status).ok());
  EXPECT_EQ(status.device_state(), "stale");
  EXPECT_EQ(status.address_state(), "error");
  EXPECT_NE(status.sha256(), direct.sha256());
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 4u);
  ASSERT_NO_FATAL_FAILURE(OpenUpload(platform.received, &direct, &a));
  online = false;
  frames.clear();
  request.set_expected_sha256(status.sha256());
  ASSERT_TRUE(Transfer(request, status, &frames).ok());
  ASSERT_NO_FATAL_FAILURE(OpenUpload(frames, &relayed, &bpayload));
  EXPECT_EQ(a, bpayload);
  EXPECT_EQ(direct.sha256(), relayed.sha256());
  EXPECT_EQ(direct.section_count(), relayed.section_count());
  EXPECT_EQ(direct.device_state(), "stale");
  EXPECT_EQ(relayed.device_state(), "stale");
  EXPECT_EQ(a.find("gateway.cer"), std::string::npos);
  EXPECT_EQ(a.find("1.1.2.3"), std::string::npos);
  EXPECT_NE(a.find("broker.local"), std::string::npos);
  // 采集恢复后要补传，不能停留在仅业务已同步的版本。
  online = true;
  PublishVertical(now, "ready", "Yw==", "ZQ==");
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  EXPECT_EQ(platform.uploads.load(), 5u);
  ASSERT_NO_FATAL_FAILURE(OpenUpload(platform.received, &direct, &a));
  EXPECT_EQ(direct.device_state(), "ready");
  EXPECT_NE(a.find("gateway.cer"), std::string::npos);
}

// 装置避让或采集失败后旧摘要失效，直传与断网代传仍一致保留业务和六地址，不沿用旧表或证书。
TEST_F(BackupRelayTest, BothChannelsKeepDispatchAndOmitPreviousDeviceDataWhenCollectionIsIncomplete) {
  ChangeConfig();
  const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  PublishVertical(now - 60, "ready");
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  rpc::BackupStatus previous;
  ASSERT_TRUE(Probe(&previous).ok());
  ASSERT_EQ(previous.device_state(), "ready");
  const auto completeSections = previous.section_count();
  for (const auto *state : {"busy", "unconfigured", "unauthorized", "unavailable", "error"}) {
    SCOPED_TRACE(state);
    // 维护持锁时保持两路导出可用，锁文件本身不能进入任一备份。
    pa::VerticalMaintenanceService maintenance(dir);
    auto hold = std::string_view(state) == "busy" ? maintenance.Acquire([] { return false; }) : nullptr;
    ASSERT_EQ(static_cast<bool>(hold), std::string_view(state) == "busy");
    online = false;
    PublishVertical(now, state);
    rpc::BackupExport request;
    request.set_device_id(previous.device_id());
    request.set_expected_sha256(previous.sha256());
    EXPECT_EQ(Transfer(request, previous).error_code(), grpc::StatusCode::ABORTED);
    rpc::BackupStatus current;
    ASSERT_TRUE(Probe(&current).ok());
    ASSERT_EQ(current.address_state(), "ready");
    ASSERT_EQ(current.device_state(), state);
    EXPECT_EQ(current.section_count() + 5u, completeSections);
    request.set_expected_sha256(current.sha256());
    Frames frames;
    ASSERT_TRUE(Transfer(request, current, &frames).ok());
    online = true;
    ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
    rpc::BackupHeader direct, relayed;
    std::string directBytes, relayedBytes;
    ASSERT_NO_FATAL_FAILURE(OpenUpload(platform.received, &direct, &directBytes));
    ASSERT_NO_FATAL_FAILURE(OpenUpload(frames, &relayed, &relayedBytes));
    EXPECT_EQ(directBytes, relayedBytes);
    EXPECT_EQ(direct.sha256(), relayed.sha256());
    EXPECT_EQ(direct.section_count(), relayed.section_count());
    EXPECT_EQ(direct.address_state(), relayed.address_state());
    EXPECT_EQ(direct.device_state(), relayed.device_state());
    EXPECT_NE(directBytes.find("broker.local"), std::string::npos);
    EXPECT_NE(directBytes.find("1.1.2.3"), std::string::npos);
    EXPECT_NE(directBytes.find(R"("tables":{},"certificates":[])"), std::string::npos);
    EXPECT_EQ(directBytes.find("gateway.cer"), std::string::npos);
    previous = current;
  }
}

// 附加原因仅给当前状态查询使用，不能进入两路内容、生成新版本或污染下一次查询。
TEST_F(BackupRelayTest, ReportsOnlyFreshKnownAuthenticationReasonsOutsideTheBackup) {
  const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  PublishVertical(now, "unauthorized");
  const auto path = dir / "vertical-backup.json";
  std::string reason;
  rpc::BackupStatus original;
  ASSERT_TRUE(Probe(&original, false, nullptr, &reason).ok());
  ASSERT_TRUE(reason.empty());
  const auto attach = [&](std::string_view value) {
    return ::setxattr(path.c_str(), "user.mskdsp.vertical_reason", value.data(), value.size(), 0);
  };
  const bool supported = attach("license_required") == 0;
  if (!supported) {
    const int error = errno;
    ASSERT_TRUE(error == EOPNOTSUPP || error == EPERM || error == EACCES) << error;
  }
  rpc::BackupStatus current;
  ASSERT_TRUE(Probe(&current, false, nullptr, &reason).ok());
  EXPECT_EQ(reason, supported ? "license_required" : "");
  EXPECT_EQ(current.sha256(), original.sha256());
  ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
  rpc::BackupHeader header;
  std::string plain;
  ASSERT_NO_FATAL_FAILURE(OpenUpload(platform.received, &header, &plain));
  EXPECT_EQ(plain.find("license_required"), std::string::npos);
  EXPECT_EQ(header.device_state(), "unauthorized");
  if (supported) {
    for (const auto *code : {"credentials_rejected", "tls_certificate_failed", "tls_handshake_failed",
                             "account_locked", "authentication_uncertain", "password_expired"}) {
      ASSERT_EQ(attach(code), 0);
      ASSERT_TRUE(Probe(&current, false, nullptr, &reason).ok());
      EXPECT_EQ(reason, code);
      EXPECT_EQ(current.sha256(), original.sha256());
    }
    ASSERT_TRUE(relay->SyncOnce(*remote, {}).ok());
    EXPECT_EQ(platform.uploads.load(), 1u);
    for (const auto &value : {std::string("untrusted"), std::string(160, 'X')}) {
      ASSERT_EQ(attach(value), 0);
      ASSERT_TRUE(Probe(&current, false, nullptr, &reason).ok());
      EXPECT_TRUE(reason.empty());
      EXPECT_EQ(current.sha256(), original.sha256());
    }
  }
  for (const auto *state : {"ready", "busy", "unauthorized"}) {
    PublishVertical(std::string_view(state) == "unauthorized" ? now - 3600 : now, state);
    if (supported) ASSERT_EQ(attach("license_required"), 0);
    ASSERT_TRUE(Probe(&current, false, nullptr, &reason).ok());
    EXPECT_TRUE(reason.empty());
  }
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
  EXPECT_FALSE(Transfer(request, current).ok());
  request.set_device_id(current.device_id());
  EXPECT_TRUE(Transfer(request, current).ok());
  ChangeConfig();
  EXPECT_FALSE(Transfer(request, current).ok());
}

// 预演不影响运行，换机须再次确认，禁用旧网络覆盖，重复许可不会再次重启。
TEST_F(BackupRelayTest, RequiresReplacementConfirmationAndSingleUsePermit) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation));
  rpc::RestoreResult result;
  EXPECT_EQ(restarts.load(), 0U);
  bool busy = false;
  EXPECT_FALSE(Apply(confirmation, &result, &busy).ok());
  EXPECT_FALSE(busy);
  confirmation.set_confirm_replacement(true);
  confirmation.set_include_network(true);
  EXPECT_FALSE(Apply(confirmation, &result, &busy).ok());
  EXPECT_FALSE(busy);
  confirmation.set_include_network(false);
  EXPECT_EQ(restarts.load(), 0U);
  const auto status = Apply(confirmation, &result);
  ASSERT_TRUE(status.ok()) << status.error_message();
  EXPECT_EQ(result.state(), "pending");
  EXPECT_EQ(result.scope_mask(), 0u);
  EXPECT_EQ(restarts.load(), 1U);
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  EXPECT_EQ(restarts.load(), 1U);
  ASSERT_TRUE(b::SnapshotStore(dir).RecoverPending().ok());
  ASSERT_TRUE(Lookup(confirmation, &result).ok());
  EXPECT_EQ(result.state(), "applied");
  EXPECT_EQ(result.scope_mask(), 0u);
}

class ScopedRelayTest : public BackupRelayTest, public ::testing::WithParamInterface<uint32_t> {};

// 直连下位机按显式范围预演及消费一次许可，仅纵密不重启，回执从原编号查回同一范围。
TEST_P(ScopedRelayTest, PreviewAndReceiptConfirmTheSameSelection) {
  online = false;
  const auto mask = GetParam();
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation, false, mask));
  rpc::RestoreResult result;
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  confirmation.set_confirm_replacement(true);
  auto wrong = confirmation;
  wrong.mutable_selection()->clear_scope_mask();
  EXPECT_FALSE(Apply(wrong, &result).ok());
  wrong.mutable_selection()->set_scope_mask(mask ^ 1u);
  EXPECT_FALSE(Apply(wrong, &result).ok());
  if (mask > 7) {
    for (const auto changed : {mask & 7u, mask ^ 4096u, mask ^ 8u}) {
      wrong.mutable_selection()->set_scope_mask(changed);
      EXPECT_FALSE(Apply(wrong, &result).ok());
    }
  }
  wrong = confirmation;
  wrong.set_include_dispatch(!confirmation.include_dispatch());
  EXPECT_FALSE(Apply(wrong, &result).ok());
  wrong = confirmation;
  wrong.set_include_vertical(!confirmation.include_vertical());
  EXPECT_FALSE(Apply(wrong, &result).ok());
  EXPECT_EQ(restarts.load(), 0u);
  EXPECT_EQ(Lookup(confirmation, &result).error_code(), grpc::StatusCode::NOT_FOUND);
  ASSERT_TRUE(Apply(confirmation, &result).ok());
  EXPECT_EQ(result.scope_mask(), mask);
  EXPECT_EQ(result.state(), mask == 4 ? "authorized" : "pending");
  EXPECT_EQ(restarts.load(), mask == 4 ? 0u : 1u);
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  ASSERT_TRUE(Lookup(confirmation, &result).ok());
  EXPECT_EQ(result.scope_mask(), mask);
  EXPECT_EQ(result.state(), mask == 4 ? "authorized" : "pending");
  ASSERT_TRUE(b::SnapshotStore(dir).RecoverPending().ok());
  ASSERT_TRUE(Lookup(confirmation, &result).ok());
  EXPECT_EQ(result.state(), mask == 4 ? "authorized" : "applied");
  EXPECT_EQ(result.scope_mask(), mask);
  EXPECT_EQ(restarts.load(), mask == 4 ? 0u : 1u);
  if (mask == 4) {
    rpc::BackupStatus current;
    ASSERT_TRUE(Probe(&current, true).ok());
    EXPECT_EQ(current.sha256(), confirmation.selection().current_sha256());
    EXPECT_NE(current.request_id(), confirmation.selection().request_id());
    ASSERT_TRUE(Lookup(confirmation, &result).ok());
    EXPECT_EQ(result.state(), "authorized");
  }
}

INSTANTIATE_TEST_SUITE_P(IndependentSelection, ScopedRelayTest, ::testing::Range(1u, 8u));
INSTANTIATE_TEST_SUITE_P(BusinessDetails, ScopedRelayTest, ::testing::Values(17u, 4089u, 10385u, 16383u));

// 仅分项预演通过专用元数据返回可显示的冲突。旧请求、超长和控制字符不得泄漏原始明细。
TEST_F(BackupRelayTest, BoundsBusinessConflictDetailsAndRejectsBeforeApply) {
  rpc::RestoreConfirmation confirmation;
  for (const auto &name : {std::string("meter"), std::string("meter\n1"), std::string(1100, 'x')}) {
    ModbusRTUProto::PointTablesConfig tables;
    auto *table = tables.add_point_tables();
    table->set_conn_name(name);
    auto *point = table->add_points();
    point->set_tag("__communication_state");
    point->set_function(ModbusRTUProto::FUNCTION_READ_INPUT_REGISTERS);
    point->set_type(ModbusRTUProto::DATA_TYPE_UINT16);
    ASSERT_TRUE(mskdsp::ConfigDatabase(dir / "config.db").SaveBlob("ModbusRTU", "point_tables",
                tables.GetTypeName(), tables.SerializeAsString()).ok());
    const std::string expected = name == "meter" ? "ModbusRTU/meter/__communication_state" : "";
    ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation, false, 17u, expected));
    ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation, false, 1u, std::string{}));
  }
  EXPECT_EQ(restarts.load(), 0u);
}

// 仅纵密确认也必须核对目标摘要，已消费的旧许可不能重放，不能留下授权成功回执。
TEST_F(BackupRelayTest, VerticalOnlyRejectsAChangedTarget) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation, false, 4));
  confirmation.set_confirm_replacement(true);
  ChangeConfig("changed.local");
  rpc::RestoreResult result;
  bool busy = false;
  EXPECT_EQ(Apply(confirmation, &result, &busy).error_code(), grpc::StatusCode::ABORTED);
  EXPECT_FALSE(busy);
  ChangeConfig();
  EXPECT_FALSE(Apply(confirmation, &result).ok());
  EXPECT_EQ(Lookup(confirmation, &result).error_code(), grpc::StatusCode::NOT_FOUND);
  EXPECT_EQ(restarts.load(), 0u);
}

// 同时确认同一份纵密许可时，后到的请求不能冒充可重试的忙碌，也不重复产生授权。
TEST_F(BackupRelayTest, VerticalAuthorizationHasOneWinnerWithoutRestarting) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation, false, 4));
  confirmation.set_confirm_replacement(true);
  rpc::RestoreResult first, duplicate;
  grpc::Status accepted;
  bool busy = false;
  std::unique_lock changing(access);
  std::jthread applying([&] { accepted = Apply(confirmation, &first); });
  ASSERT_TRUE(waitingForAccess.try_acquire_for(2s));
  EXPECT_EQ(Apply(confirmation, &duplicate, &busy).error_code(), grpc::StatusCode::ALREADY_EXISTS);
  EXPECT_FALSE(busy);
  changing.unlock();
  applying.join();
  ASSERT_TRUE(accepted.ok()) << accepted.error_message();
  EXPECT_EQ(first.state(), "authorized");
  ASSERT_TRUE(Lookup(confirmation, &duplicate).ok());
  EXPECT_EQ(duplicate.state(), "authorized");
  EXPECT_EQ(duplicate.scope_mask(), 4u);
  EXPECT_EQ(restarts.load(), 0u);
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

// 许可核验通过后若当前配置变更，拒绝写入且消费原许可，不能按忙碌重新提交。
TEST_F(BackupRelayTest, ConfigChangedAfterPreviewIsNotBusyAndSpendsPermit) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation));
  confirmation.set_confirm_replacement(true);
  ASSERT_NO_FATAL_FAILURE(ChangeConfig("updated.local"));
  rpc::RestoreResult result;
  bool busy = false;
  EXPECT_EQ(Apply(confirmation, &result, &busy).error_code(), grpc::StatusCode::ABORTED);
  EXPECT_FALSE(busy);
  ASSERT_NO_FATAL_FAILURE(ChangeConfig());
  // 后续读取恰好占住工作锁时，已经消费的许可也须直接判失效。
  std::unique_lock changing(access);
  rpc::BackupStatus current;
  std::jthread reading([&] { EXPECT_TRUE(Probe(&current).ok()); });
  ASSERT_TRUE(waitingForAccess.try_acquire_for(2s));
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 1s);
  EXPECT_EQ(Apply(confirmation, &result, &busy, &context).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  changing.unlock();
  reading.join();
  EXPECT_FALSE(busy);
  EXPECT_EQ(restarts.load(), 0u);
}

// 确认前的接入配置变更尚未完成时返回明确忙碌，保留许可供用户再次确认，成功后不可重放。
TEST_F(BackupRelayTest, BusyConfirmationHasNoSideEffectsAndDoesNotSpendThePermit) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation));
  confirmation.set_confirm_replacement(true);
  rpc::RestoreResult result;
  bool busy = false;
  {
    std::unique_lock changing(access);
    const auto status = Apply(confirmation, &result, &busy);
    EXPECT_EQ(status.error_code(), grpc::StatusCode::RESOURCE_EXHAUSTED);
    EXPECT_TRUE(busy);
  }
  EXPECT_EQ(restarts.load(), 0u);
  EXPECT_FALSE(std::filesystem::exists(dir / ".snapshot-restore"));
  EXPECT_EQ(Lookup(confirmation, &result).error_code(), grpc::StatusCode::NOT_FOUND);

  ASSERT_TRUE(Apply(confirmation, &result, &busy).ok());
  EXPECT_FALSE(busy);
  EXPECT_EQ(restarts.load(), 1u);
  EXPECT_FALSE(Apply(confirmation, &result, &busy).ok());
  EXPECT_FALSE(busy);
  ASSERT_TRUE(Lookup(confirmation, &result).ok());
  EXPECT_EQ(result.state(), "pending");
  EXPECT_EQ(restarts.load(), 1u);
}

// 两个重复确认同时抵达时，第二个不得被标记为可重新确认的忙碌，首个请求在短暂等待后完成。
TEST_F(BackupRelayTest, SimultaneousConfirmationsCannotPublishTwice) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation));
  confirmation.set_confirm_replacement(true);
  rpc::RestoreResult first, duplicate;
  grpc::Status accepted;
  bool busy = false;
  std::unique_lock changing(access);
  std::jthread applying([&] { accepted = Apply(confirmation, &first); });
  ASSERT_TRUE(waitingForAccess.try_acquire_for(2s));
  EXPECT_FALSE(Apply(confirmation, &duplicate, &busy).ok());
  EXPECT_FALSE(busy);
  EXPECT_EQ(restarts.load(), 0u);
  changing.unlock();
  applying.join();
  ASSERT_TRUE(accepted.ok()) << accepted.error_message();
  EXPECT_EQ(first.state(), "pending");
  EXPECT_EQ(restarts.load(), 1u);
}

// 等待锁的确认被取消时不得越过取消边界安排重启，原请求编号查不到已写任务。
TEST_F(BackupRelayTest, CancelWhileWaitingForAccessDoesNotStageTheRestore) {
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation));
  confirmation.set_confirm_replacement(true);
  grpc::ClientContext context;
  context.set_deadline(std::chrono::system_clock::now() + 5s);
  grpc::Status status;
  rpc::RestoreResult result;
  bool busy = false;
  std::unique_lock changing(access);
  std::jthread applying([&] { status = Apply(confirmation, &result, &busy, &context); });
  ASSERT_TRUE(waitingForAccess.try_acquire_for(2s));
  context.TryCancel();
  applying.join();
  EXPECT_EQ(status.error_code(), grpc::StatusCode::CANCELLED);
  EXPECT_FALSE(busy);
  // 客户端取消回执可能先于服务端取消通知。查询已取得工作锁时，前一确认才保证已退出。
  grpc::Status lookup;
  std::jthread reading([&] { lookup = Lookup(confirmation, &result); });
  ASSERT_TRUE(waitingForAccess.try_acquire_for(2s));
  changing.unlock();
  reading.join();
  EXPECT_EQ(lookup.error_code(), grpc::StatusCode::NOT_FOUND);
  EXPECT_EQ(restarts.load(), 0u);
  EXPECT_FALSE(std::filesystem::exists(dir / ".snapshot-restore"));
}

// 真实接入控制器保持凭据和修订，测试期间用阻塞的本地回调模拟离线网口检查。
class OfflineBackupRelayTest : public BackupRelayTest {
protected:
  void BuildRelay() override {
    pa::PlatformAccessStore store(dir / "platform_access.json");
    auto saved = store.Load().saved;
    saved.config.enabled = false;
    saved.config.networkConfig = {"eth0.102", "192.168.2.1", {}};
    ASSERT_EQ(store.Save(saved), pa::PlatformAccessSave::Durable);
    control = std::make_unique<pa::PlatformAccessSupervisor>(dir / "platform_access.json",
        [](const pa::Config &, std::stop_token, pa::PlatformStatusObserver) { ADD_FAILURE() << "设备未开启平台直连"; },
        [&](const pa::OrdinaryNetworkConfig &) {
          ++repairs;
          return pa::OrdinaryNetworkResult{false, "网口不可用", ""};
        },
        [&](const pa::OrdinaryNetworkConfig &) {
          checking.release();
          releaseCheck.acquire();
          return pa::OrdinaryNetworkResult{false, "网口不可用", ""};
        });
    relay = std::make_unique<b::BackupRelay>(b::SnapshotStore(dir),
        [&] { return control->ReadBackupIdentity(); },
        [&] { return control->TryLockForBackup(); },
        [&] { return ready.load(); }, [&] { control->MarkRestorePending(); ++restarts; });
  }
  std::unique_ptr<pa::PlatformAccessSupervisor> control;
  std::binary_semaphore checking{0}, releaseCheck{0};
  std::atomic<unsigned> repairs{0};
};

// 外网检查尚未返回时仍可离线直连预演超过四兆的多帧配置，确认、任务查询和新进程回读均保留本机身份。
TEST_F(OfflineBackupRelayTest, SlowNetworkCheckDoesNotBlockLargePreviewConfirmationOrLookup) {
  ModbusRTUProto::PointTablesConfig tables;
  auto *table = tables.add_point_tables();
  table->set_conn_name("test-meter");
  table->set_template_bindings_json(std::string(4 * 1024 * 1024, ' ') + R"({"schema_version":1,"applications":[]})");
  ASSERT_TRUE(mskdsp::ConfigDatabase(dir / "config.db").SaveBlob("ModbusRTU", "point_tables",
              tables.GetTypeName(), tables.SerializeAsString()).ok());
  std::jthread supervisor([&](std::stop_token stop) {
    std::stop_callback release(stop, [&] { releaseCheck.release(); });
    control->Run(stop);
  });
  ASSERT_TRUE(checking.try_acquire_for(2s));
  EXPECT_FALSE(control->ReadBackupIdentity().online);
  EXPECT_FALSE(relay->SyncOnce(*remote, {}).ok());
  rpc::RestoreConfirmation confirmation;
  ASSERT_NO_FATAL_FAILURE(PreviewReplacement(&confirmation, true));
  rpc::BackupStatus current;
  ASSERT_TRUE(Probe(&current).ok());
  ASSERT_GT(current.byte_count(), 4u * 1024u * 1024u);
  ASSERT_EQ(current.sha256(), confirmation.selection().current_sha256());
  rpc::BackupExport request;
  request.set_device_id(current.device_id());
  request.set_expected_sha256(confirmation.selection().current_sha256());
  ASSERT_TRUE(Transfer(request, current).ok());
  confirmation.set_confirm_replacement(true);
  rpc::RestoreResult result;
  ASSERT_TRUE(Apply(confirmation, &result).ok());
  EXPECT_EQ(restarts.load(), 1u);
  ASSERT_TRUE(Lookup(confirmation, &result).ok());
  EXPECT_EQ(result.state(), "pending");
  supervisor.request_stop();
  supervisor.join();
  EXPECT_EQ(repairs.load(), 0u);
  ASSERT_TRUE(b::SnapshotStore(dir).RecoverPending().ok());
  ASSERT_TRUE(Lookup(confirmation, &result).ok());
  EXPECT_EQ(result.state(), "applied");
  const auto restored = pa::PlatformAccessStore(dir / "platform_access.json").Load();
  EXPECT_EQ(restored.saved.config.deviceId, identity.device_id);
  EXPECT_EQ(restored.saved.config.token, identity.token);
  EXPECT_FALSE(restored.saved.config.enabled);
  EXPECT_EQ(restored.saved.revision, 1u);
}
}  // namespace
