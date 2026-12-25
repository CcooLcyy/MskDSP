#include <gtest/gtest.h>
#include <sqlite3.h>
#include <sys/stat.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "AGC.pb.h"
#include "AVC.pb.h"
#include "Calc.pb.h"
#include "CellularDialer.pb.h"
#include "ControlOrchestrator.pb.h"
#include "ConfigSnapshot.pb.h"
#include "ConfigSnapshotStore.h"
#include "DataCenter.pb.h"
#include "DLT645.pb.h"
#include "IEC104.pb.h"
#include "ModbusRTU.pb.h"
#include "ModbusTCP.pb.h"
#include "ModuleManager.pb.h"
#include "PlatformAccessStore.h"
#include "mskdsp/ConfigDatabase.h"
#include "../src/PlatformAgent/ConfigSnapshotInternal.hpp"

// 只拒绝测试线程中指定文件已可见后的下一次目录同步，保留文件本身的正常落盘行为。
static thread_local std::string failDirectoryAfterFile;
extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
  struct stat info {};
  if (!failDirectoryAfterFile.empty() && ::fstat(fd, &info) == 0 && S_ISDIR(info.st_mode) &&
      ::fstatat(fd, failDirectoryAfterFile.c_str(), &info, 0) == 0) {
    failDirectoryAfterFile.clear();
    errno = EIO;
    return -1;
  }
  return __real_fsync(fd);
}

namespace {
namespace fs = std::filesystem;
namespace pa = mskdsp::platformagent;
using namespace mskdsp::backup;

class SnapshotTest : public ::testing::Test {
protected:
  void SetUp() override {
    auto pattern = (fs::current_path() / "mskdsp-snapshot-XXXXXX").string();
    auto *root = ::mkdtemp(pattern.data());
    ASSERT_NE(root, nullptr);
    directory = root;
    source = directory / "source";
    target = directory / "target";
    for (const auto &dir : {source, target}) fs::create_directories(dir);
    Access(source, "source-device", "source-secret", 3);
    Access(target, "target-device", "target-secret", 7);
  }
  void TearDown() override {
    failDirectoryAfterFile.clear();
    if (!directory.empty()) fs::remove_all(directory);
  }
  static void Access(const fs::path &dir, std::string id, std::string token, uint64_t revision, bool external = false) {
    pa::StoredPlatformAccess data;
    data.revision = revision;
    data.config.enabled = true;
    data.config.deviceId = std::move(id);
    data.config.token = std::move(token);
    if (external) {
      data.config.networkConfig = {"eth0.101", "192.168.1.1", {"192.168.1.2"}};
      data.config.sshPort = 10023;
      data.config.sshEnabled = false;
    }
    ASSERT_EQ(pa::PlatformAccessStore(dir / "platform_access.json").Save(data), pa::PlatformAccessSave::Durable);
  }
  static void Write(const fs::path &path, std::string_view content) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    ASSERT_TRUE(file << content);
  }
  static std::string Read(const fs::path &path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  }
  static void Save(const fs::path &dir, const char *module, const char *key, const google::protobuf::Message &data) {
    ASSERT_TRUE(mskdsp::ConfigDatabase(dir / "config.db").SaveBlob(module, key, data.GetTypeName(), data.SerializeAsString()).ok());
  }
  static bool Load(const fs::path &dir, const char *module, const char *key, google::protobuf::Message *message) {
    bool found = false;
    std::string data;
    EXPECT_TRUE(mskdsp::ConfigDatabase(dir / "config.db").LoadBlob(module, key, &data, &found).ok());
    if (found) EXPECT_TRUE(message->ParseFromString(data));
    return found;
  }
  static void Dial(const fs::path &dir, const std::string &apn, uint64_t revision) {
    CellularDialerProto::DialerConfig data;
    data.set_apn(apn);
    data.set_enabled(true);
    data.set_revision(revision);
    Save(dir, "CellularDialer", "dialer", data);
  }
  static void Mqtt(const fs::path &dir, const std::string &host) {
    ModbusRTUProto::MqttConfig data;
    data.set_host(host);
    data.set_port(1883);
    data.set_client_id("snapshot-test");
    Save(dir, "ModbusRTU", "mqtt", data);
  }
  static void Sql(const fs::path &dir, const char *sql) {
    sqlite3 *db = nullptr;
    ASSERT_EQ(sqlite3_open((dir / "config.db").c_str(), &db), SQLITE_OK);
    EXPECT_EQ(sqlite3_exec(db, sql, nullptr, nullptr, nullptr), SQLITE_OK);
    sqlite3_close(db);
  }
  static Snapshot Capture(const fs::path &dir) {
    Snapshot result;
    auto status = SnapshotStore(dir).Capture(&result);
    EXPECT_TRUE(status.ok()) << status.error_message();
    return result;
  }
  void Result(const std::string &id, const std::string &expected) {
    std::string state, message;
    ASSERT_TRUE(SnapshotStore(target).RestoreResult(id, &state, &message).ok());
    EXPECT_EQ(state, expected);
    EXPECT_FALSE(message.empty());
    EXPECT_EQ(message.find("target-secret"), std::string::npos);
  }
  fs::path directory, source, target;
};

// 验证磁盘上的接入令牌被外部替换后，旧身份不能继续备份、预演、暂存或查询任务。
TEST_F(SnapshotTest, LiveAccessMustMatchTheCredentialOnDisk) {
  const auto live = SnapshotStore(target).ForDevice("target-device", "target-secret");
  Snapshot before;
  ASSERT_TRUE(live.Capture(&before).ok());
  Access(target, "target-device", "rotated-secret", 7);
  ASSERT_EQ(Capture(target).sha256, before.sha256);
  Snapshot rejected;
  RestorePlan plan;
  std::string state, message;
  EXPECT_EQ(live.Capture(&rejected).error_code(), grpc::StatusCode::ABORTED);
  EXPECT_EQ(live.Preview(before.payload, &plan).error_code(), grpc::StatusCode::ABORTED);
  EXPECT_EQ(live.StageRestore(before.payload, before.sha256, false, "old").error_code(), grpc::StatusCode::ABORTED);
  EXPECT_EQ(live.RestoreResult("old", &state, &message).error_code(), grpc::StatusCode::ABORTED);
  EXPECT_FALSE(fs::exists(target / detail::kPrivateDirectory / detail::kPending));
}

// 验证待执行文件已替换但目录同步失败时通知调用方安排重启，任务只应用一次。
TEST_F(SnapshotTest, PublishedPendingSurvivesAnUncertainDirectorySync) {
  Mqtt(source, "new.example");
  const auto desired = Capture(source);
  SnapshotStore store(target);
  bool published = false;
  failDirectoryAfterFile = detail::kPending;
  EXPECT_FALSE(store.StageRestore(desired.payload, Capture(target).sha256, false, "pending-sync", &published).ok());
  ASSERT_TRUE(published);
  Result("pending-sync", "pending");
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("pending-sync", "applied");
  EXPECT_EQ(Capture(target).sha256, desired.sha256);
  EXPECT_TRUE(store.RecoverPending().ok());
}

// 验证应用结果的目录同步失败后不就地回滚，重启仅凭仍存在的结果决定完成或回退。
TEST_F(SnapshotTest, UncertainResultCommitNeverRollsBackAnAppliedReceipt) {
  Mqtt(source, "new.example");
  const auto desired = Capture(source);
  const auto original = Capture(target);
  const auto directory = target / detail::kPrivateDirectory;
  SnapshotStore store(target);
  for (bool lost : {true, false}) {
    const std::string id = lost ? "lost" : "retained";
    const auto name = detail::Digest(id) + ".result";
    ASSERT_TRUE(store.StageRestore(desired.payload, original.sha256, false, id).ok());
    failDirectoryAfterFile = name;
    ASSERT_FALSE(store.RecoverPending().ok());
    EXPECT_EQ(Capture(target).sha256, desired.sha256);
    ASSERT_TRUE(fs::exists(directory / detail::kUndo));
    ASSERT_TRUE(fs::exists(directory / name));
    if (lost) {
      ASSERT_TRUE(fs::remove(directory / name));
    }
    ASSERT_TRUE(store.RecoverPending().ok());
    Result(id, lost ? "rolled_back" : "applied");
    EXPECT_EQ(Capture(target).sha256, lost ? original.sha256 : desired.sha256);
    EXPECT_FALSE(fs::exists(directory / detail::kUndo));
  }
}

// 验证空数据库不被创建，明文身份与修订不进入快照，稳定内容重复导出不变。
TEST_F(SnapshotTest, OmitsCredentialsAndVolatileFields) {
  const auto first = Capture(source);
  EXPECT_EQ(first.sha256.size(), 64u);
  EXPECT_EQ(first.payload.find("source-secret"), std::string::npos);
  EXPECT_EQ(first.payload.find("source-device"), std::string::npos);
  EXPECT_EQ(first.payload, Capture(target).payload);
  EXPECT_FALSE(fs::exists(source / "config.db"));
  EXPECT_FALSE(fs::exists(source / "module_manager.jsonc"));
  EXPECT_EQ(first.section_count, 1u);  // 仅模块自启，普通远程接入及缺项状态都不计入。
  Access(source, "source-device", "source-secret", 14, true);
  EXPECT_EQ(first.payload, Capture(source).payload);
  Write(source / "module_manager.jsonc", R"({"auto_start_modules":[]})");
  EXPECT_EQ(first.payload, Capture(source).payload);
  Write(source / "module_manager.jsonc", R"({"boot_config_mode":"CONFIG_PUSHER"})");
  EXPECT_EQ(first.payload, Capture(source).payload);
  Dial(source, "test-apn", 1);
  const auto dial = Capture(source);
  EXPECT_NE(dial.sha256, first.sha256);
  Dial(source, "test-apn", 12);
  EXPECT_EQ(dial.payload, Capture(source).payload);
  ModbusTCPProto::PointTablesConfig empty;
  Save(source, "ModbusTCP", "point_tables", empty);
  EXPECT_NE(dial.payload, Capture(source).payload);
}

// 未授权或维护中仍备份六地址；装置恢复时另发完整版本。私有文件变成公开时不能套用旧值。
TEST_F(SnapshotTest, DeviceFailureKeepsDispatchSeparateAndDoesNotReuseOldFiles) {
  const auto path = source / "vertical-backup.json";
  const auto now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
  const auto prefix = R"({"version":1,"captured_at":)" + std::to_string(now) +
      R"(,"address_state":"ready","addresses":["10.0.1.1","10.0.1.2","10.0.1.3","10.0.2.1","10.0.2.2","10.0.2.3"],)";
  const auto publish = [&](const std::string &body) {
    Write(path, prefix + body);
    fs::permissions(path, fs::perms::owner_write | fs::perms::owner_read);
    return Capture(source);
  };
  const auto unavailable = publish(R"("device_state":"unauthorized","tables":{},"certificates":[]})");
  EXPECT_EQ(unavailable.address_state, "ready");
  EXPECT_EQ(unavailable.device_state, "unauthorized");
  EXPECT_EQ(unavailable.section_count, 2u);
  EXPECT_NE(unavailable.payload.find("10.0.2.3"), std::string::npos);
  const auto complete = publish(R"("device_state":"ready","tables":{"policies":"","routes":"","tunnels":"","network":""},"certificates":[]})");
  EXPECT_EQ(complete.device_state, "ready");
  EXPECT_EQ(complete.section_count, 6u);
  EXPECT_NE(complete.sha256, unavailable.sha256);
  const auto inconsistent = publish(R"("device_state":"busy","tables":{"network":"YQ=="},"certificates":[]})");
  EXPECT_EQ(inconsistent.device_state, "error");
  EXPECT_EQ(inconsistent.payload.find("YQ=="), std::string::npos);
  const auto duplicate = publish(R"("device_state":"ready","tables":{"policies":"","routes":"","tunnels":"","network":""},)"
                                 R"("certificates":[{"name":"one.cer","data":"YQ=="},{"name":"ONE.CER","data":"Yg=="}]})");
  EXPECT_EQ(duplicate.device_state, "error");
  EXPECT_EQ(duplicate.payload.find("one.cer"), std::string::npos);
  EXPECT_EQ(publish(R"("device_state":"unauthorized","tables":{},"certificates":[]})").sha256, unavailable.sha256);
  fs::permissions(path, fs::perms::others_read, fs::perm_options::add);
  const auto unsafe = Capture(source);
  EXPECT_EQ(unsafe.device_state, "error");
  EXPECT_EQ(unsafe.address_state, "error");
  EXPECT_EQ(unsafe.payload.find("10.0.2.3"), std::string::npos);
}

// 验证全部 19 项可换机并导出相同内容，恢复空白版本时已保存的空列表应回到缺项状态。
TEST_F(SnapshotTest, RoundTripsAllManagedSectionsAndRestoresMissingRows) {
  const auto blank = Capture(target);
  DataCenterProto::DataCenterState state;
  state.set_schema_version(1);
  Save(source, "DataCenter", "state", state);
  Save(source, "IEC104", "links", IEC104Proto::LinksConfig{});
  Save(source, "IEC104", "point_tables", IEC104Proto::PointTablesConfig{});
  Save(source, "ModbusRTU", "links", ModbusRTUProto::LinksConfig{});
  Save(source, "ModbusRTU", "point_tables", ModbusRTUProto::PointTablesConfig{});
  Mqtt(source, "rtu.example");
  Save(source, "ModbusTCP", "links", ModbusTCPProto::LinksConfig{});
  Save(source, "ModbusTCP", "point_tables", ModbusTCPProto::PointTablesConfig{});
  Save(source, "DLT645", "links", DLT645Proto::LinksConfig{});
  Save(source, "DLT645", "point_tables", DLT645Proto::PointTablesConfig{});
  DLT645Proto::MqttConfig mqtt;
  mqtt.set_host("meter.example");
  mqtt.set_port(1883);
  mqtt.set_client_id("meter");
  Save(source, "DLT645", "mqtt", mqtt);
  Save(source, "AGC", "groups", AGCProto::GroupsConfig{});
  Save(source, "AGC", "control_profiles", AGCProto::ControlProfilesConfig{});
  Save(source, "AVC", "groups", AVCProto::GroupsConfig{});
  Save(source, "Calc", "groups", CalcProto::GroupsConfig{});
  Save(source, "ControlOrchestrator", "sequences", ControlOrchestratorProto::SequencesConfig{});
  Dial(source, "example", 3);
  ModuleManagerProto::ModuleInfos modules;
  modules.add_module_info()->set_module_name("DataCenter");
  Save(source, "ModuleManager", "module_start_config", modules);
  Access(source, "source-device", "source-secret", 4, true);
  Write(source / "module_manager.jsonc", R"({"auto_start_modules":["DataCenter","DLT645"]})");
  const auto full = Capture(source);
  ASSERT_EQ(full.section_count, 19u);
  SnapshotStore store(target);
  RestorePlan plan;
  ASSERT_TRUE(store.Preview(full.payload, &plan).ok());
  EXPECT_EQ(plan.changes.size(), 18u);
  EXPECT_TRUE(plan.network_changed);  // 拨号差异独立展示，未勾选时不列作业务写入。
  ASSERT_TRUE(store.StageRestore(full.payload, plan.current_sha256, true, "full").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("full", "applied");
  const auto restored = Capture(target);
  EXPECT_EQ(restored.payload, full.payload);
  const auto identity = pa::PlatformAccessStore(target / "platform_access.json").Load().saved.config;
  EXPECT_EQ(identity.deviceId, "target-device");
  EXPECT_EQ(identity.token, "target-secret");
  AGCProto::GroupsConfig groups;
  ASSERT_TRUE(Load(target, "AGC", "groups", &groups));
  EXPECT_EQ(groups.ByteSizeLong(), 0u);
  ASSERT_TRUE(store.StageRestore(blank.payload, restored.sha256, true, "empty").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("empty", "applied");
  EXPECT_FALSE(Load(target, "AGC", "groups", &groups));
  EXPECT_EQ(Capture(target).payload, blank.payload);
}

// 验证无身份时拒绝暂存，SQLite 校验失败、损坏或重复分区和符号链接均不得作为正常快照。
TEST_F(SnapshotTest, RejectsCorruptionAndUnsafeInputs) {
  auto original = Capture(source);
  SnapshotStore store(target);
  RestorePlan plan;
  EXPECT_FALSE(store.Preview("", &plan).ok());
  EXPECT_FALSE(store.Preview(original.payload.substr(0, original.payload.size() - 1), &plan).ok());
  wire::Image image;
  ASSERT_TRUE(image.ParseFromString(original.payload));
  ASSERT_GT(image.parts_size(), 1);
  image.mutable_parts(1)->set_id(image.parts(0).id());
  EXPECT_FALSE(store.Preview(image.SerializeAsString(), &plan).ok());
  fs::remove(target / "platform_access.json");
  EXPECT_FALSE(store.StageRestore(original.payload, Capture(target).sha256, false, "no-id").ok());
  Mqtt(source, "test");
  Sql(source, "UPDATE config_blobs SET checksum='bad'");
  Snapshot result;
  EXPECT_FALSE(SnapshotStore(source).Capture(&result).ok());
  fs::create_symlink(source / "platform_access.json", target / "module_manager.jsonc");
  EXPECT_FALSE(store.Capture(&result).ok());
}

// 验证暂存只记录请求，旧配置和令牌变化后拒绝覆盖，重启后可按原请求查询。
TEST_F(SnapshotTest, RechecksPreviewAndTargetOnRecovery) {
  Mqtt(source, "new");
  Mqtt(target, "old");
  SnapshotStore store(target);
  const auto incoming = Capture(source);
  RestorePlan plan;
  ASSERT_TRUE(store.Preview(incoming.payload, &plan).ok());
  ASSERT_FALSE(plan.changes.empty());
  EXPECT_FALSE(plan.network_changed);
  ASSERT_TRUE(store.StageRestore(incoming.payload, plan.current_sha256, false, "switch").ok());
  Result("switch", "pending");
  EXPECT_FALSE(store.StageRestore(incoming.payload, plan.current_sha256, false, "second").ok());
  Access(target, "target-device", "changed-token", 8);
  ASSERT_TRUE(SnapshotStore(target).RecoverPending().ok());
  Result("switch", "failed");
  EXPECT_EQ(Capture(target).sha256, plan.current_sha256);
  ASSERT_TRUE(store.StageRestore(incoming.payload, plan.current_sha256, false, "stale").ok());
  Mqtt(target, "newer");
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("stale", "failed");
  EXPECT_FALSE(store.StageRestore(incoming.payload, plan.current_sha256, false, "again").ok());
  ModbusRTUProto::MqttConfig mqtt;
  ASSERT_TRUE(Load(target, "ModbusRTU", "mqtt", &mqtt));
  EXPECT_EQ(mqtt.host(), "newer");
  std::string state, message;
  EXPECT_EQ(store.RestoreResult("unknown", &state, &message).error_code(), grpc::StatusCode::NOT_FOUND);
}

// 校验旧版普通网络内容仍可读取，且无论是否选择专网都不会写到新设备。
TEST_F(SnapshotTest, LegacySnapshotNeverChangesOrdinaryAccess) {
  auto snapshot = Capture(source);
  wire::Image legacy;
  ASSERT_TRUE(legacy.ParseFromString(snapshot.payload));
  ASSERT_EQ(legacy.version(), 2u);
  legacy.set_version(1);
  legacy.clear_vertical_json();
  wire::Access foreign;
  foreign.set_enabled(true);
  foreign.set_ssh_port(10023);
  foreign.set_interface_name("eth0.101");
  foreign.set_gateway("192.168.1.1");
  legacy.mutable_parts(18)->set_value(foreign.SerializeAsString());
  const auto settings = Read(target / "platform_access.json");
  SnapshotStore store(target);
  RestorePlan plan;
  ASSERT_TRUE(store.Preview(legacy.SerializeAsString(), &plan).ok());
  EXPECT_FALSE(plan.network_changed);
  ASSERT_TRUE(store.StageRestore(legacy.SerializeAsString(), plan.current_sha256, true, "legacy").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("legacy", "applied");
  EXPECT_EQ(settings, Read(target / "platform_access.json"));
}

// 验证未选择专网时保留拨号及自启，显式选择只改专网，不改普通外网、SSH 或平台身份。
TEST_F(SnapshotTest, KeepsLocalNetworkUnlessExplicitlySelected) {
  const auto original = Read(target / "platform_access.json");
  Access(source, "source-device", "source-secret", 12, true);
  Dial(source, "from-source", 20);
  Dial(target, "own", 3);
  Mqtt(target, "obsolete");
  Write(source / "module_manager.jsonc", R"({"boot_config_mode":"UPPER","auto_start_modules":["DataCenter"]})");
  Write(target / "module_manager.jsonc", R"({"boot_config_mode":"UPPER","auto_start_modules":["CellularDialer"]})");
  const auto incoming = Capture(source);
  SnapshotStore store(target);
  RestorePlan plan;
  ASSERT_TRUE(store.Preview(incoming.payload, &plan).ok());
  EXPECT_TRUE(plan.network_changed);
  ASSERT_TRUE(store.StageRestore(incoming.payload, plan.current_sha256, false, "business").ok());
  EXPECT_EQ(Capture(target).sha256, plan.current_sha256);
  ASSERT_TRUE(SnapshotStore(target).RecoverPending().ok());
  Result("business", "applied");
  CellularDialerProto::DialerConfig dial;
  ASSERT_TRUE(Load(target, "CellularDialer", "dialer", &dial));
  EXPECT_EQ(dial.apn(), "own");
  EXPECT_EQ(dial.revision(), 3u);
  EXPECT_NE(Read(target / "module_manager.jsonc").find("CellularDialer"), std::string::npos);
  ModbusRTUProto::MqttConfig mqtt;
  EXPECT_FALSE(Load(target, "ModbusRTU", "mqtt", &mqtt));
  EXPECT_EQ(pa::PlatformAccessStore(target / "platform_access.json").Load().saved.revision, 7u);
  ASSERT_TRUE(store.Preview(incoming.payload, &plan).ok());
  EXPECT_TRUE(plan.network_changed);
  EXPECT_TRUE(plan.changes.empty());  // 仅剩拨号和对应自启区别。
  ASSERT_TRUE(store.StageRestore(incoming.payload, Capture(target).sha256, true, "with-network").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("with-network", "applied");
  ASSERT_TRUE(Load(target, "CellularDialer", "dialer", &dial));
  EXPECT_EQ(dial.apn(), "from-source");
  EXPECT_EQ(dial.revision(), 4u);
  const auto restored = pa::PlatformAccessStore(target / "platform_access.json").Load();
  EXPECT_EQ(restored.saved.config.deviceId, "target-device");
  EXPECT_EQ(restored.saved.config.token, "target-secret");
  EXPECT_EQ(restored.saved.revision, 7u);
  EXPECT_EQ(Read(target / "platform_access.json"), original);
  EXPECT_EQ(Capture(target).sha256, incoming.sha256);
  ASSERT_TRUE(store.RecoverPending().ok());
  EXPECT_EQ(pa::PlatformAccessStore(target / "platform_access.json").Load().saved.revision, 7u);
}

// 验证显式自启顺序去重，排除旧插件、未知模块和非业务参数，不读取或覆盖废弃目录。
TEST_F(SnapshotTest, RestoresOnlySupportedStartupModules) {
  Write(source / "module_manager.jsonc", R"({
    // 旧模式只读取有效自启项
    "boot_config_mode":"CONFIG_PUSHER","source_private":"private-setting",
    "auto_start_modules":["ConfigPusher","DataCenter","LocalOnly","DataCenter","UnknownPlugin","AGC"]
  })");
  Write(target / "module_manager.jsonc", R"({"local":true,"auto_start_modules":["ConfigPusher","LocalOnly","AVC"]})");
  ModuleManagerProto::ModuleInfos modules;
  modules.add_module_info()->set_module_name("ConfigPusher");
  modules.add_module_info()->set_module_name("UnknownPlugin");
  auto *active = modules.add_module_info();
  active->set_module_name("AGC");
  active->set_lib_name("private-path");
  Save(source, "ModuleManager", "module_start_config", modules);
  const auto expected = Capture(source);
  fs::create_directories(source / "configPusher");
  Write(source / "configPusher/modbus_rtu.jsonc", "invalid-old-template");
  fs::create_directory_symlink(source / "configPusher", target / "configPusher");
  ModbusRTUProto::MqttConfig untouched;
  untouched.set_host("private-host");
  Save(target, "LocalOnly", "config", untouched);
  const auto incoming = Capture(source);
  EXPECT_EQ(incoming.payload, expected.payload);
  for (const auto *name : {"ConfigPusher", "LocalOnly", "UnknownPlugin", "private-setting", "private-path", "invalid-old-template"})
    EXPECT_EQ(incoming.payload.find(name), std::string::npos);
  wire::Image image;
  ASSERT_TRUE(image.ParseFromString(incoming.payload));
  ASSERT_EQ(image.parts_size(), 20);
  EXPECT_EQ(image.parts(detail::Boot).value(), R"({"boot_config_mode":"UPPER","auto_start_modules":["DataCenter","AGC"]})");
  SnapshotStore store(target);
  image.mutable_parts(detail::Boot)->set_value(R"({"boot_config_mode":"UPPER","auto_start_modules":["UnknownPlugin"]})");
  RestorePlan plan;
  EXPECT_FALSE(store.Preview(image.SerializeAsString(), &plan).ok());
  ASSERT_TRUE(store.StageRestore(incoming.payload, Capture(target).sha256, true, "startup").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("startup", "applied");
  EXPECT_EQ(Read(target / "configPusher/modbus_rtu.jsonc"), "invalid-old-template");
  const auto startup = Read(target / "module_manager.jsonc");
  EXPECT_NE(startup.find("LocalOnly"), std::string::npos);
  EXPECT_NE(startup.find(R"("local":true)"), std::string::npos);
  EXPECT_EQ(startup.find("ConfigPusher"), std::string::npos);
  EXPECT_EQ(startup.find("UnknownPlugin"), std::string::npos);
  EXPECT_EQ(startup.find("AVC"), std::string::npos);
  ASSERT_TRUE(Load(target, "ModuleManager", "module_start_config", &modules));
  ASSERT_EQ(modules.module_info_size(), 1);
  EXPECT_EQ(modules.module_info(0).module_name(), "AGC");
  EXPECT_TRUE(modules.module_info(0).lib_name().empty());
  ASSERT_TRUE(Load(target, "LocalOnly", "config", &untouched));
  EXPECT_EQ(untouched.host(), "private-host");
  EXPECT_EQ(Capture(target).sha256, incoming.sha256);
}

// 验证没有启动文件时按库恢复业务配置，默认网络选择不能新增蜂窝自启项。
TEST_F(SnapshotTest, RestoresDatabaseWithoutInventingStartupModules) {
  Mqtt(source, "fresh");
  Write(source / "module_manager.jsonc", R"({"auto_start_modules":["CellularDialer"]})");
  SnapshotStore store(target);
  const auto incoming = Capture(source);
  RestorePlan plan;
  ASSERT_TRUE(store.Preview(incoming.payload, &plan).ok());
  EXPECT_TRUE(plan.network_changed);
  ASSERT_TRUE(store.StageRestore(incoming.payload, plan.current_sha256, false, "first-db").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("first-db", "applied");
  EXPECT_FALSE(fs::exists(target / "module_manager.jsonc"));
  ModbusRTUProto::MqttConfig mqtt;
  ASSERT_TRUE(Load(target, "ModbusRTU", "mqtt", &mqtt));
  EXPECT_EQ(mqtt.host(), "fresh");
  ASSERT_TRUE(store.StageRestore(incoming.payload, Capture(target).sha256, true, "own-network").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("own-network", "applied");
  EXPECT_EQ(Capture(target).sha256, incoming.sha256);
}

// 验证连接编号碰撞时按稳定键重映射，保留目标的排除项和链路待删除状态。
TEST_F(SnapshotTest, RebindsLinksWithoutOverwritingLocalConnections) {
  DataCenterProto::DataCenterState state;
  state.set_schema_version(1);
  auto *conn = state.mutable_connections()->add_conns();
  conn->set_module_name("ModbusTCP");
  conn->set_conn_name("meter");
  conn->set_conn_id(1);
  Save(source, "DataCenter", "state", state);
  conn->set_module_name("LocalOnly");
  conn->set_conn_name("keep");
  Save(target, "DataCenter", "state", state);
  ModbusTCPProto::LinksConfig links;
  auto *link = links.add_links();
  link->set_conn_id(1);
  link->set_pending_delete(true);
  auto *cfg = link->mutable_config();
  cfg->set_conn_name("meter");
  cfg->mutable_tcp()->set_host("192.168.1.12");
  cfg->mutable_tcp()->set_port(502);
  cfg->mutable_tcp()->set_unit_id(1);
  Save(source, "ModbusTCP", "links", links);
  const auto incoming = Capture(source);
  SnapshotStore store(target);
  ASSERT_TRUE(store.StageRestore(incoming.payload, Capture(target).sha256, false, "links").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("links", "applied");
  ASSERT_TRUE(Load(target, "DataCenter", "state", &state));
  ASSERT_TRUE(Load(target, "ModbusTCP", "links", &links));
  ASSERT_EQ(state.connections().conns_size(), 2);
  ASSERT_EQ(links.links_size(), 1);
  EXPECT_NE(links.links(0).conn_id(), 1u);
  EXPECT_TRUE(links.links(0).pending_delete());
  for (const auto &item : state.connections().conns()) {
    EXPECT_EQ(item.conn_id(), item.module_name() == "LocalOnly" ? 1u : links.links(0).conn_id());
  }
  EXPECT_EQ(Capture(target).sha256, incoming.sha256);
}

// 验证快照拒绝无法识别的 IEC104 通信模式，防止恢复后设备无法加载链路。
TEST_F(SnapshotTest, RejectsUnknownIec104CommunicationMode) {
  IEC104Proto::LinksConfig links;
  auto *link = links.add_links();
  link->set_conn_id(1);
  auto *config = link->mutable_config();
  config->set_conn_name("station");
  config->set_role(IEC104Proto::ROLE_SERVER);
  config->mutable_local()->set_port(2404);
  Save(source, "IEC104", "links", links);
  Snapshot result;
  ASSERT_TRUE(SnapshotStore(source).Capture(&result).ok());
  config->set_communication_mode(static_cast<IEC104Proto::CommunicationMode>(2));
  Save(source, "IEC104", "links", links);
  EXPECT_FALSE(SnapshotStore(source).Capture(&result).ok());
}

// 验证点表变化只隔离受影响链路的旧补传批次，保留通信模式和未变更链路的批次。
TEST_F(SnapshotTest, ReplacesReplayGenerationOnlyForChangedLink) {
  IEC104Proto::LinksConfig links;
  for (int index : {1, 2}) {
    auto *link = links.add_links();
    link->set_conn_id(index);
    link->set_soe_replay_generation(100 + index);
    auto *cfg = link->mutable_config();
    cfg->set_role(IEC104Proto::ROLE_SERVER);
    cfg->mutable_local()->set_port(2403 + index);
    cfg->set_conn_name("station-" + std::to_string(index));
    cfg->set_soe_replay_enabled(true);
    if (index == 2) cfg->set_communication_mode(IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
  }
  Save(target, "IEC104", "links", links);
  links.mutable_links()->SwapElements(0, 1);
  links.mutable_links(0)->set_soe_replay_generation(999);
  Save(source, "IEC104", "links", links);
  EXPECT_EQ(Capture(source).sha256, Capture(target).sha256);
  IEC104Proto::PointTablesConfig points;
  points.add_point_tables()->set_conn_name("station-1");
  Save(source, "IEC104", "point_tables", points);
  SnapshotStore store(target);
  ASSERT_TRUE(store.StageRestore(Capture(source).payload, Capture(target).sha256, false, "soe").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("soe", "applied");
  ASSERT_TRUE(Load(target, "IEC104", "links", &links));
  ASSERT_EQ(links.links_size(), 2);
  for (const auto &item : links.links()) {
    if (item.config().conn_name() == "station-1") {
      EXPECT_GT(item.soe_replay_generation(), 101u);
    } else {
      EXPECT_EQ(item.config().communication_mode(), IEC104Proto::COMMUNICATION_MODE_COMPATIBLE);
      EXPECT_EQ(item.soe_replay_generation(), 102u);
    }
  }
}

// 验证首写事务中断遗留的空数据库视为尚未配置，可在新进程内正常补建表。
TEST_F(SnapshotTest, InitializesAnEmptyDatabaseDuringRestore) {
  Mqtt(source, "broker");
  Sql(target, "BEGIN; ROLLBACK");
  SnapshotStore store(target);
  const auto expected = Capture(source);
  ASSERT_TRUE(store.StageRestore(expected.payload, Capture(target).sha256, false, "empty-db").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("empty-db", "applied");
  EXPECT_EQ(Capture(target).payload, expected.payload);
}

// 验证仅保留数字连接编号的历史遥信确认点也会转换为可移植的稳定主键。
TEST_F(SnapshotTest, ResolvesLegacyControlVerificationByStableKey) {
  DataCenterProto::DataCenterState state;
  state.set_schema_version(1);
  auto *conn = state.mutable_connections()->add_conns();
  conn->set_module_name("ModbusTCP");
  conn->set_conn_name("switch");
  conn->set_conn_id(88);
  Save(source, "DataCenter", "state", state);
  ControlOrchestratorProto::SequencesConfig commands;
  auto *sequence = commands.add_configs();
  sequence->set_sequence_name("set-switch");
  auto *step = sequence->add_steps();
  step->set_step_name("open");
  step->set_timeout_ms(2000);
  step->mutable_value()->set_bool_value(true);
  step->mutable_source()->set_module_name("ModbusTCP");
  step->mutable_source()->set_conn_name("switch");
  step->mutable_source()->set_tag("open");
  auto *verify = step->mutable_verification();
  verify->mutable_status_source()->set_conn_id(88);
  verify->mutable_status_source()->set_tag("opened");
  verify->mutable_expected_value()->set_bool_value(true);
  verify->set_wait_timeout_ms(3000);
  verify->set_poll_interval_ms(100);
  Save(source, "ControlOrchestrator", "sequences", commands);
  SnapshotStore store(target);
  ASSERT_TRUE(store.StageRestore(Capture(source).payload, Capture(target).sha256, false, "sequence").ok());
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("sequence", "applied");
  ASSERT_TRUE(Load(target, "ControlOrchestrator", "sequences", &commands));
  ASSERT_EQ(commands.configs_size(), 1);
  const auto &endpoint = commands.configs(0).steps(0).verification().status_source();
  EXPECT_EQ(endpoint.module_name(), "ModbusTCP");
  EXPECT_EQ(endpoint.conn_name(), "switch");
  EXPECT_EQ(endpoint.conn_id(), 0u);
}

// 验证保留的跨范围路由不能被恢复操作变成悬空引用，预演拒绝时不写入任何配置。
TEST_F(SnapshotTest, RejectsBreakingProtectedRoutes) {
  DataCenterProto::DataCenterState state;
  state.set_schema_version(1);
  auto *route = state.mutable_routes()->add_routes();
  uint32_t id = 0;
  for (const auto &module : {"LocalOnly", "IEC104"}) {
    auto *conn = state.mutable_connections()->add_conns();
    conn->set_module_name(module);
    conn->set_conn_name("meter");
    conn->set_conn_id(++id);
    auto *endpoint = id == 1 ? route->mutable_src() : route->mutable_dst();
    endpoint->set_module_name(module);
    endpoint->set_conn_name("meter");
    endpoint->set_tag("power");
  }
  Save(target, "DataCenter", "state", state);
  SnapshotStore store(target);
  const auto before = Capture(target);
  EXPECT_EQ(before.payload.find("LocalOnly"), std::string::npos);
  RestorePlan plan;
  EXPECT_FALSE(store.Preview(Capture(source).payload, &plan).ok());
  EXPECT_EQ(Capture(target).payload, before.payload);
}

// 验证多次暂存同一请求不会重复写入，已完成请求再次提交不得重放。
TEST_F(SnapshotTest, DuplicateRequestAndCorruptedJournal) {
  Mqtt(source, "changed");
  SnapshotStore store(target);
  const auto incoming = Capture(source);
  const auto original = Capture(target);
  ASSERT_TRUE(store.StageRestore(incoming.payload, original.sha256, false, "retry").ok());
  ASSERT_TRUE(store.StageRestore(incoming.payload, original.sha256, false, "retry").ok());
  detail::PersistUndo(target, "retry", detail::ReadConfiguration(target));
  const auto journal = target / ".snapshot-restore/undo";
  const auto good = Read(journal);
  Write(journal, "bad");
  EXPECT_FALSE(store.RecoverPending().ok());
  Result("retry", "rollback_failed");
  const auto damaged = target / ".snapshot-restore/damaged";
  fs::rename(journal, damaged);
  EXPECT_FALSE(store.RecoverPending().ok());
  Result("retry", "rollback_failed");
  EXPECT_EQ(Capture(target).payload, original.payload);
  fs::rename(damaged, journal);
  Write(journal, good);
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("retry", "rolled_back");
  EXPECT_FALSE(store.StageRestore(incoming.payload, original.sha256, false, "retry").ok());
  EXPECT_EQ(Capture(target).payload, original.payload);
}

// 验证 SQLite 故障后原文件与受管配置均回滚，再次进入不重放失败的恢复。
TEST_F(SnapshotTest, RestoresBeforeImageOnWriteFailure) {
  Mqtt(source, "new");
  Mqtt(target, "old");
  Write(source / "module_manager.jsonc", R"({"boot_config_mode":"UPPER","auto_start_modules":["AGC"]})");
  Write(target / "module_manager.jsonc", R"({"boot_config_mode":"UPPER","auto_start_modules":["AVC"]})");
  const auto before = Capture(target);
  SnapshotStore store(target);
  ASSERT_TRUE(store.StageRestore(Capture(source).payload, before.sha256, false, "rollback").ok());
  Sql(target, "CREATE TRIGGER inject_failure BEFORE INSERT ON config_blobs BEGIN SELECT RAISE(FAIL,'injected'); END");
  ASSERT_TRUE(store.RecoverPending().ok());
  Result("rollback", "rolled_back");
  EXPECT_EQ(Capture(target).payload, before.payload);
  ASSERT_TRUE(store.RecoverPending().ok());
  EXPECT_EQ(Capture(target).payload, before.payload);
}

// 验证中断后先回滚，回退写入失败时保留日志并阻止启动，故障消除后可再次恢复。
TEST_F(SnapshotTest, InterruptedTransactionRequiresVerifiedRollback) {
  Mqtt(source, "new");
  Mqtt(target, "old");
  Write(source / "module_manager.jsonc", R"({"auto_start_modules":["AGC"]})");
  const auto original = Capture(target);
  SnapshotStore store(target);
  ASSERT_TRUE(store.StageRestore(Capture(source).payload, original.sha256, false, "crash").ok());
  const auto local = detail::ReadConfiguration(target);
  detail::PersistUndo(target, "crash", local);
  Mqtt(target, "partially-written");
  Write(target / "module_manager.jsonc", R"({"auto_start_modules":["AGC"]})");
  Sql(target, "CREATE TRIGGER block_undo BEFORE INSERT ON config_blobs BEGIN SELECT RAISE(FAIL,'blocked'); END");
  EXPECT_FALSE(SnapshotStore(target).RecoverPending().ok());
  Result("crash", "rollback_failed");
  Sql(target, "DROP TRIGGER block_undo");
  ASSERT_TRUE(SnapshotStore(target).RecoverPending().ok());
  Result("crash", "rolled_back");
  EXPECT_FALSE(fs::exists(target / "module_manager.jsonc"));
  EXPECT_EQ(Capture(target).sha256, original.sha256);
}
}  // namespace
