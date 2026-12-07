#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "AVC.grpc.pb.h"
#include "Calc.grpc.pb.h"
#include "CellularDialer.grpc.pb.h"
#include "ConfigPusher.h"
#include "DataCenter.grpc.pb.h"
#include "IEC61850.grpc.pb.h"
#include "ModuleManager_mock.grpc.pb.h"
#include "mskdsp/ConfigDatabase.h"

namespace {
using ::testing::_;
using ::testing::AtLeast;
using ::testing::InSequence;
using ::testing::Invoke;
using ::testing::Return;

using ConfigPusherClass = ConfigPusher::ConfigPusher;
}  // 命名空间结束

namespace ConfigPusher {
class ConfigPusherTestPeer {
public:
  static void ApplyConfig(ConfigPusher &pusher) { pusher.applyConfig(); }
};
}  // ConfigPusher 命名空间结束

namespace {
using ConfigPusher::ConfigPusherTestPeer;

class ScopedTempDir {
public:
  ScopedTempDir() {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = std::filesystem::temp_directory_path() / ("mskdsp_config_pusher_apply_test_" + std::to_string(now));
    std::filesystem::create_directories(path_);
  }

  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  const std::filesystem::path &path() const { return path_; }

private:
  std::filesystem::path path_;
};

class ScopedCwd {
public:
  explicit ScopedCwd(const std::filesystem::path &newCwd) :
      old_(std::filesystem::current_path()) {
    std::filesystem::current_path(newCwd);
  }

  ~ScopedCwd() { std::filesystem::current_path(old_); }

  ScopedCwd(const ScopedCwd &) = delete;
  ScopedCwd &operator=(const ScopedCwd &) = delete;

private:
  std::filesystem::path old_;
};

std::filesystem::path MakeTempDir() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  auto path = std::filesystem::temp_directory_path() / ("mskdsp_config_pusher_test_" + std::to_string(now));
  std::filesystem::create_directories(path);
  return path;
}

void WriteFile(const std::filesystem::path &path, const std::string &content) {
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path());
  }
  std::ofstream ofs(path, std::ios::out | std::ios::binary);
  ofs << content;
}

void WritePersistentTrace(const std::filesystem::path &root, const std::string &moduleName, const std::string &configKey) {
  mskdsp::ConfigDatabase db(root / "conf" / "config.db");
  ASSERT_TRUE(db.SaveBlob(moduleName, configKey, "test.PersistentTrace", "trace").ok());
}

ModuleManagerProto::ModuleInfo MakeModuleInfo(const std::string &name) {
  ModuleManagerProto::ModuleInfo info;
  info.set_module_name(name);
  return info;
}

class FakeDataCenterService final : public DataCenterProto::DataCenterService::Service {
public:
  FakeDataCenterService() {
    auto *src = connections_.add_conns();
    src->set_conn_id(10);
    src->set_module_name("IEC104");
    src->set_conn_name("line-1");

    auto *dst = connections_.add_conns();
    dst->set_conn_id(20);
    dst->set_module_name("AGC");
    dst->set_conn_name("g-1");
  }

  grpc::Status ListConnections(grpc::ServerContext *,
                               const DataCenterProto::Empty *,
                               DataCenterProto::ListConnectionsResponse *response) override {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应对象为空");
    }
    *response = connections_;
    return grpc::Status::OK;
  }

  grpc::Status UpsertConnTags(grpc::ServerContext *,
                              const DataCenterProto::UpsertConnTagsRequest *request,
                              DataCenterProto::Empty *) override {
    if (request == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "连接标签请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    connTagsRequests_.push_back(*request);
    return grpc::Status::OK;
  }

  grpc::Status UpsertRoutes(grpc::ServerContext *,
                            const DataCenterProto::UpsertRoutesRequest *request,
                            DataCenterProto::Empty *) override {
    if (request == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "路由请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    routeRequests_.push_back(*request);
    return grpc::Status::OK;
  }

  std::vector<DataCenterProto::UpsertConnTagsRequest> connTagsRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return connTagsRequests_;
  }

  std::vector<DataCenterProto::UpsertRoutesRequest> routeRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return routeRequests_;
  }

private:
  mutable std::mutex mu_;
  DataCenterProto::ListConnectionsResponse connections_;
  std::vector<DataCenterProto::UpsertConnTagsRequest> connTagsRequests_;
  std::vector<DataCenterProto::UpsertRoutesRequest> routeRequests_;
};

class FakeIec61850Service final : public IEC61850Proto::IEC61850Service::Service {
public:
  grpc::Status ApplyTargetConfig(
      grpc::ServerContext*,
      const IEC61850Proto::ApplyTargetConfigRequest* request,
      IEC61850Proto::ApplyTargetConfigResponse* response) override {
    if (request == nullptr || response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "IEC61850目标态请求或响应为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    requests_.push_back(*request);
    for (const auto& model : request->models()) {
      auto* summary = response->add_models();
      summary->set_model_name(model.model_name());
      summary->set_source_name(model.source_name());
    }
    for (const auto& ied : request->ieds()) {
      *response->add_ieds()->mutable_config() = ied.config();
    }
    return grpc::Status::OK;
  }

  std::vector<IEC61850Proto::ApplyTargetConfigRequest> requests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return requests_;
  }

private:
  mutable std::mutex mu_;
  std::vector<IEC61850Proto::ApplyTargetConfigRequest> requests_;
};

class FakeAvcService final : public AVCProto::AVCService::Service {
public:
  void addExistingGroup(const std::string &groupName, AVCProto::GroupState state) {
    auto *group = groups_.add_groups();
    group->mutable_config()->set_group_name(groupName);
    group->set_state(state);
  }

  grpc::Status ListGroups(grpc::ServerContext *,
                          const AVCProto::Empty *,
                          AVCProto::ListGroupsResponse *response) override {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应对象为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    *response = groups_;
    return grpc::Status::OK;
  }

  grpc::Status UpsertGroup(grpc::ServerContext *,
                           const AVCProto::UpsertGroupRequest *request,
                           AVCProto::GroupInfo *response) override {
    if (request == nullptr || response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "AVC 控制组配置请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    upsertRequests_.push_back(*request);
    response->Clear();
    *response->mutable_config() = request->config();
    response->set_conn_id(300 + static_cast<uint32_t>(upsertRequests_.size()));
    response->set_state(AVCProto::GROUP_STATE_STOPPED);
    return grpc::Status::OK;
  }

  grpc::Status DeleteGroup(grpc::ServerContext *,
                           const AVCProto::DeleteGroupRequest *request,
                           AVCProto::Empty *) override {
    if (request == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "AVC 删除请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    deleteRequests_.push_back(*request);
    return grpc::Status::OK;
  }

  grpc::Status StopGroup(grpc::ServerContext *,
                         const AVCProto::StopGroupRequest *request,
                         AVCProto::Empty *) override {
    if (request == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "AVC 停止请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    stopRequests_.push_back(*request);
    return grpc::Status::OK;
  }

  grpc::Status StartGroup(grpc::ServerContext *,
                          const AVCProto::StartGroupRequest *,
                          AVCProto::Empty *) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++startGroupCalls_;
    return grpc::Status::OK;
  }

  std::vector<AVCProto::UpsertGroupRequest> upsertRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return upsertRequests_;
  }

  std::vector<AVCProto::DeleteGroupRequest> deleteRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return deleteRequests_;
  }

  std::vector<AVCProto::StopGroupRequest> stopRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stopRequests_;
  }

  size_t startGroupCalls() const {
    std::lock_guard<std::mutex> lock(mu_);
    return startGroupCalls_;
  }

private:
  mutable std::mutex mu_;
  AVCProto::ListGroupsResponse groups_;
  std::vector<AVCProto::UpsertGroupRequest> upsertRequests_;
  std::vector<AVCProto::DeleteGroupRequest> deleteRequests_;
  std::vector<AVCProto::StopGroupRequest> stopRequests_;
  size_t startGroupCalls_ = 0;
};

class FakeCalcService final : public CalcProto::CalcService::Service {
public:
  void addExistingGroup(const std::string &groupName, CalcProto::GroupState state) {
    auto *group = groups_.add_groups();
    group->mutable_config()->set_group_name(groupName);
    group->set_state(state);
  }

  grpc::Status ListGroups(grpc::ServerContext *,
                          const CalcProto::Empty *,
                          CalcProto::ListGroupsResponse *response) override {
    if (response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "响应对象为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    *response = groups_;
    return grpc::Status::OK;
  }

  grpc::Status UpsertGroup(grpc::ServerContext *,
                           const CalcProto::UpsertGroupRequest *request,
                           CalcProto::CalcGroupInfo *response) override {
    if (request == nullptr || response == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "Calc 计算分组配置请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    upsertRequests_.push_back(*request);
    response->Clear();
    *response->mutable_config() = request->config();
    response->set_conn_id(400 + static_cast<uint32_t>(upsertRequests_.size()));
    response->set_state(CalcProto::GROUP_STATE_STOPPED);
    return grpc::Status::OK;
  }

  grpc::Status DeleteGroup(grpc::ServerContext *,
                           const CalcProto::DeleteGroupRequest *request,
                           CalcProto::Empty *) override {
    if (request == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "Calc 删除请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    deleteRequests_.push_back(*request);
    return grpc::Status::OK;
  }

  grpc::Status StopGroup(grpc::ServerContext *,
                         const CalcProto::StopGroupRequest *request,
                         CalcProto::Empty *) override {
    if (request == nullptr) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "Calc 停止请求为空");
    }
    std::lock_guard<std::mutex> lock(mu_);
    stopRequests_.push_back(*request);
    return grpc::Status::OK;
  }

  grpc::Status StartGroup(grpc::ServerContext *,
                          const CalcProto::StartGroupRequest *,
                          CalcProto::Empty *) override {
    std::lock_guard<std::mutex> lock(mu_);
    ++startGroupCalls_;
    return grpc::Status::OK;
  }

  std::vector<CalcProto::UpsertGroupRequest> upsertRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return upsertRequests_;
  }

  std::vector<CalcProto::DeleteGroupRequest> deleteRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return deleteRequests_;
  }

  std::vector<CalcProto::StopGroupRequest> stopRequests() const {
    std::lock_guard<std::mutex> lock(mu_);
    return stopRequests_;
  }

  size_t startGroupCalls() const {
    std::lock_guard<std::mutex> lock(mu_);
    return startGroupCalls_;
  }

private:
  mutable std::mutex mu_;
  CalcProto::ListGroupsResponse groups_;
  std::vector<CalcProto::UpsertGroupRequest> upsertRequests_;
  std::vector<CalcProto::DeleteGroupRequest> deleteRequests_;
  std::vector<CalcProto::StopGroupRequest> stopRequests_;
  size_t startGroupCalls_ = 0;
};

}  // 命名空间结束

// 验证：无配置文件时直接返回，不触发模块管理请求。
TEST(ConfigPusherApplyConfigTest, NoConfigReturnsEarly) {
  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _)).Times(0);

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(MakeTempDir());

  ConfigPusherTestPeer::ApplyConfig(pusher);
}

// 验证：只提供蜂窝拨号模板时，启动蜂窝拨号模块并通过配置接口下发完整请求。
TEST(ConfigPusherApplyConfigTest, AppliesCellularDialerJsoncWithoutDataCenter) {
  ScopedTempDir configDir;
  ScopedCwd cwd(configDir.path());
  WriteFile(configDir.path() / "cellular_dialer.jsonc", R"json(
{
  // 仅在专网现场提供此文件。
  "config": {
    "enabled": true,
    "apn": "private.apn",
    "probe_address": "10.0.0.1",
    "probe_port": 2404
  },
  "expected_revision": "42"
}
)json");

  class FakeCellularDialerService final : public CellularDialerProto::CellularDialerService::Service {
  public:
    grpc::Status SetConfig(grpc::ServerContext *,
                           const CellularDialerProto::SetConfigRequest *request,
                           CellularDialerProto::DialerConfig *response) override {
      std::lock_guard lock(mutex);
      requests.push_back(*request);
      *response = request->config();
      response->set_revision(43);
      return grpc::Status::OK;
    }

    std::mutex mutex;
    std::vector<CellularDialerProto::SetConfigRequest> requests;
  } service;

  grpc::ServerBuilder builder;
  int port = 0;
  builder.RegisterService(&service);
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(port, 0);

  auto stub = std::make_shared<testing::StrictMock<ModuleManagerProto::MockModuleManageStub>>();
  {
    InSequence sequence;
    EXPECT_CALL(*stub, GetModuleInfo(_, _, _))
        .WillOnce(Invoke([](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleInfos *response) {
          *response->add_module_info() = MakeModuleInfo("CellularDialer");
          return grpc::Status::OK;
        }));
    EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _)).WillOnce(Return(grpc::Status::OK));
    EXPECT_CALL(*stub, StartModule(_, _, _))
        .WillOnce(Invoke([](grpc::ClientContext *, const ModuleManagerProto::ModuleInfo &request, ModuleManagerProto::Empty *) {
          EXPECT_EQ(request.module_name(), "CellularDialer");
          return grpc::Status::OK;
        }));
    EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _))
        .WillOnce(Invoke([port](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleRunningInfos *response) {
          auto *running = response->add_module_running_info();
          running->set_module_name("CellularDialer");
          running->set_inner_grpc_server("127.0.0.1:" + std::to_string(port));
          return grpc::Status::OK;
        }));
  }

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir.path());
  ConfigPusherTestPeer::ApplyConfig(pusher);
  server->Shutdown();

  std::lock_guard lock(service.mutex);
  ASSERT_EQ(service.requests.size(), 1u);
  const auto &request = service.requests.front();
  ASSERT_TRUE(request.has_config());
  EXPECT_TRUE(request.config().enabled());
  EXPECT_EQ(request.config().apn(), "private.apn");
  EXPECT_EQ(request.config().probe_address(), "10.0.0.1");
  EXPECT_EQ(request.config().probe_port(), 2404u);
  ASSERT_TRUE(request.has_expected_revision());
  EXPECT_EQ(request.expected_revision(), 42u);
}

// 验证：即使存在模块 SQLite 持久化痕迹，但缺少对应 jsonc 配置时，ConfigPusher 仍按无配置处理并直接返回。
TEST(ConfigPusherApplyConfigTest, PersistentTraceWithoutJsonStillReturnsEarly) {
  ScopedTempDir workDir;
  ScopedCwd cwd(workDir.path());

  const auto configDir = workDir.path() / "configPusher";
  std::filesystem::create_directories(configDir);

  WritePersistentTrace(workDir.path(), "DataCenter", "state");
  WritePersistentTrace(workDir.path(), "IEC104", "links");
  WritePersistentTrace(workDir.path(), "ModbusRTU", "links");
  WritePersistentTrace(workDir.path(), "DLT645", "links");
  WritePersistentTrace(workDir.path(), "AGC", "groups");
  WritePersistentTrace(workDir.path(), "AVC", "groups");
  WritePersistentTrace(workDir.path(), "Calc", "groups");

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _)).Times(0);
  EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _)).Times(0);
  EXPECT_CALL(*stub, StartModule(_, _, _)).Times(0);

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir);

  ConfigPusherTestPeer::ApplyConfig(pusher);
}

// 验证：IEC61850配置不依赖DataCenter模块存在，ConfigPusher会直接向已运行的IEC61850模块下发完整目标态。
TEST(ConfigPusherApplyConfigTest, AppliesIec61850WithoutDataCenterModule) {
  ScopedTempDir workDir;
  ScopedCwd cwd(workDir.path());
  const auto configDir = workDir.path() / "configPusher";
  WriteFile(configDir / "station.scd", "<SCL><IED name=\"IED1\"/></SCL>");
  WriteFile(configDir / "iec61850.jsonc", R"json(
{
  "iec61850": {
    "models": [
      {
        "model_name": "station-model",
        "scl_file": "station.scd"
      }
    ],
    "ieds": [
      {
        "config": {
          "conn_name": "line-1",
          "model_name": "station-model",
          "ied_name": "IED1",
          "enable_goose": true,
          "channels": [
            {
              "channel": "NETWORK_CHANNEL_A",
              "enabled": true,
              "interface_name": "eth0"
            }
          ]
        }
      }
    ]
  }
}
)json");

  FakeIec61850Service iec61850Service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.RegisterService(&iec61850Service);
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                           &port);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(port, 0);
  const auto address = std::string("127.0.0.1:") + std::to_string(port);

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext*,
                          const ModuleManagerProto::Empty&,
                          ModuleManagerProto::ModuleInfos* response) {
        *response->add_module_info() = MakeModuleInfo("IEC61850");
        return grpc::Status::OK;
      }));
  EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .WillOnce(Invoke([&address](grpc::ClientContext*,
                                  const ModuleManagerProto::Empty&,
                                  ModuleManagerProto::ModuleRunningInfos* response) {
        auto* running = response->add_module_running_info();
        running->set_module_name("IEC61850");
        running->set_inner_grpc_server(address);
        return grpc::Status::OK;
      }));
  EXPECT_CALL(*stub, StartModule(_, _, _)).Times(0);

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir);

  ConfigPusherTestPeer::ApplyConfig(pusher);

  const auto requests = iec61850Service.requests();
  ASSERT_EQ(requests.size(), 1u);
  ASSERT_EQ(requests[0].models_size(), 1);
  EXPECT_EQ(requests[0].models(0).model_name(), "station-model");
  EXPECT_EQ(requests[0].models(0).source_name(), "station.scd");
  ASSERT_EQ(requests[0].ieds_size(), 1);
  EXPECT_EQ(requests[0].ieds(0).config().conn_name(), "line-1");

  server->Shutdown();
}

// 验证：DataCenter内部gRPC未就绪时，依赖DataCenter的模块不启动，避免继续下发配置。
TEST(ConfigPusherApplyConfigTest,
     RejectsDependentModulesWhenDataCenterGrpcIsNotReady) {
  ScopedTempDir workDir;
  ScopedCwd cwd(workDir.path());
  const auto configDir = workDir.path() / "configPusher";
  WriteFile(configDir / "DataCenter.jsonc", R"json(
{
  "point_tables": []
}
)json");
  WriteFile(configDir / "avc.jsonc", R"json(
{
  "avc": {
    "groups": []
  }
}
)json");

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext*,
                          const ModuleManagerProto::Empty&,
                          ModuleManagerProto::ModuleInfos* response) {
        *response->add_module_info() = MakeModuleInfo("DataCenter");
        *response->add_module_info() = MakeModuleInfo("AVC");
        return grpc::Status::OK;
      }));
  EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .WillRepeatedly(Invoke(
          [](grpc::ClientContext*, const ModuleManagerProto::Empty&,
             ModuleManagerProto::ModuleRunningInfos* response) {
            auto* running = response->add_module_running_info();
            running->set_module_name("DataCenter");
            running->set_inner_grpc_server("127.0.0.1:1");
            return grpc::Status::OK;
          }));
  EXPECT_CALL(*stub, StartModule(_, _, _)).Times(0);

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir);

  ConfigPusherTestPeer::ApplyConfig(pusher);
}

// 验证：获取模块信息失败时终止下发。
TEST(ConfigPusherApplyConfigTest, FetchModuleInfosFailure) {
  auto dir = MakeTempDir();
  WriteFile(dir / "DataCenter.jsonc", R"({"point_tables":[{"module_name":"A","conn_name":"B","tags":["t1"]}]})");

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  ON_CALL(*stub, GetModuleInfo(_, _, _))
      .WillByDefault(Return(grpc::Status(grpc::StatusCode::INTERNAL, "获取失败")));

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(dir);

  ConfigPusherTestPeer::ApplyConfig(pusher);
}

// 验证：模块信息缺失时返回错误。
TEST(ConfigPusherApplyConfigTest, MissingModuleInfoStopsApply) {
  auto dir = MakeTempDir();
  WriteFile(dir / "iec104.jsonc", R"({"iec104":{"links":[{}]}})");

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  ON_CALL(*stub, GetModuleInfo(_, _, _))
      .WillByDefault(Invoke([](grpc::ClientContext*, const ModuleManagerProto::Empty&, ModuleManagerProto::ModuleInfos* resp) {
        resp->Clear();
        *resp->add_module_info() = MakeModuleInfo("DataCenter");
        return grpc::Status::OK;
      }));

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(dir);

  ConfigPusherTestPeer::ApplyConfig(pusher);
}

// 验证：DataCenter 未运行且启动失败时终止。
TEST(ConfigPusherApplyConfigTest, StartModuleFailureStopsApply) {
  auto dir = MakeTempDir();
  WriteFile(dir / "DataCenter.jsonc", R"({"point_tables":[{"module_name":"A","conn_name":"B","tags":["t1"]}]})");

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  ON_CALL(*stub, GetModuleInfo(_, _, _))
      .WillByDefault(Invoke([](grpc::ClientContext*, const ModuleManagerProto::Empty&, ModuleManagerProto::ModuleInfos* resp) {
        resp->Clear();
        *resp->add_module_info() = MakeModuleInfo("DataCenter");
        return grpc::Status::OK;
      }));
  ON_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .WillByDefault(Invoke([](grpc::ClientContext*, const ModuleManagerProto::Empty&, ModuleManagerProto::ModuleRunningInfos* resp) {
        resp->Clear();
        return grpc::Status::OK;
      }));
  ON_CALL(*stub, StartModule(_, _, _))
      .WillByDefault(Return(grpc::Status(grpc::StatusCode::INTERNAL, "启动失败")));

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(dir);

  ConfigPusherTestPeer::ApplyConfig(pusher);
}

// 验证：等待模块启动时获取运行信息失败，提前返回。
TEST(ConfigPusherApplyConfigTest, WaitForModuleStopsOnRunningInfoFailure) {
  auto dir = MakeTempDir();
  WriteFile(dir / "DataCenter.jsonc", R"({"point_tables":[{"module_name":"A","conn_name":"B","tags":["t1"]}]})");

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  ON_CALL(*stub, GetModuleInfo(_, _, _))
      .WillByDefault(Invoke([](grpc::ClientContext*, const ModuleManagerProto::Empty&, ModuleManagerProto::ModuleInfos* resp) {
        resp->Clear();
        *resp->add_module_info() = MakeModuleInfo("DataCenter");
        return grpc::Status::OK;
      }));
  ON_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .WillByDefault(Return(grpc::Status(grpc::StatusCode::INTERNAL, "运行信息失败")));
  ON_CALL(*stub, StartModule(_, _, _))
      .WillByDefault(Return(grpc::Status::OK));

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(dir);

  ConfigPusherTestPeer::ApplyConfig(pusher);
}

// 验证：即使存在模块 SQLite 持久化配置痕迹，ConfigPusher 仍会按 jsonc 启动 DataCenter 并下发配置。
TEST(ConfigPusherApplyConfigTest, AppliesJsoncConfigAndStartsModuleEvenWhenPersistentTraceExists) {
  ScopedTempDir workDir;
  ScopedCwd cwd(workDir.path());

  const auto configDir = workDir.path() / "configPusher";
  WriteFile(configDir / "DataCenter.jsonc", R"json(
{
  "point_tables": [
    {
      "module_name": "IEC104",
      "conn_name": "line-1",
      "tags": ["P_CMD_SRC"],
      "replace": true
    },
    {
      "module_name": "AGC",
      "conn_name": "g-1",
      "tags": ["P_CMD"],
      "replace": true
    }
  ],
  "routes": {
    "replace": true,
    "routes": [
      {
        "src": { "module_name": "IEC104", "conn_name": "line-1", "tag": "P_CMD_SRC" },
        "dst": { "module_name": "AGC", "conn_name": "g-1", "tag": "P_CMD" }
      }
    ]
  }
}
)json");

  WritePersistentTrace(workDir.path(), "DataCenter", "state");
  WritePersistentTrace(workDir.path(), "IEC104", "links");
  WritePersistentTrace(workDir.path(), "AGC", "groups");

  FakeDataCenterService dataCenterService;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.RegisterService(&dataCenterService);
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(port, 0);
  const auto dataCenterAddr = std::string("127.0.0.1:") + std::to_string(port);

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleInfos *resp) {
        resp->Clear();
        *resp->add_module_info() = MakeModuleInfo("DataCenter");
        return grpc::Status::OK;
      }));

  size_t runningInfoCalls = 0;
  EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .Times(AtLeast(2))
      .WillRepeatedly(Invoke([&](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleRunningInfos *resp) {
        resp->Clear();
        if (runningInfoCalls++ >= 1) {
          auto *running = resp->add_module_running_info();
          running->set_module_name("DataCenter");
          running->set_inner_grpc_server(dataCenterAddr);
        }
        return grpc::Status::OK;
      }));

  EXPECT_CALL(*stub, StartModule(_, _, _))
      .Times(1)
      .WillOnce(Invoke([](grpc::ClientContext *,
                          const ModuleManagerProto::ModuleInfo &info,
                          ModuleManagerProto::Empty *) {
        EXPECT_EQ(info.module_name(), "DataCenter");
        return grpc::Status::OK;
      }));

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir);

  ConfigPusherTestPeer::ApplyConfig(pusher);

  const auto connTagsRequests = dataCenterService.connTagsRequests();
  ASSERT_EQ(connTagsRequests.size(), 2u);
  bool sawSrcConnTags = false;
  bool sawDstConnTags = false;
  for (const auto& req : connTagsRequests) {
    EXPECT_TRUE(req.replace());
    if (req.conn_id() == 10u) {
      ASSERT_EQ(req.tags_size(), 1);
      EXPECT_EQ(req.tags(0), "P_CMD_SRC");
      sawSrcConnTags = true;
    } else if (req.conn_id() == 20u) {
      ASSERT_EQ(req.tags_size(), 1);
      EXPECT_EQ(req.tags(0), "P_CMD");
      sawDstConnTags = true;
    }
  }
  EXPECT_TRUE(sawSrcConnTags);
  EXPECT_TRUE(sawDstConnTags);

  const auto routeRequests = dataCenterService.routeRequests();
  ASSERT_EQ(routeRequests.size(), 1u);
  ASSERT_EQ(routeRequests[0].routes_size(), 1);
  EXPECT_TRUE(routeRequests[0].replace());
  EXPECT_EQ(routeRequests[0].routes(0).src().conn_id(), 10u);
  EXPECT_EQ(routeRequests[0].routes(0).src().module_name(), "IEC104");
  EXPECT_EQ(routeRequests[0].routes(0).src().conn_name(), "line-1");
  EXPECT_EQ(routeRequests[0].routes(0).src().tag(), "P_CMD_SRC");
  EXPECT_EQ(routeRequests[0].routes(0).dst().conn_id(), 20u);
  EXPECT_EQ(routeRequests[0].routes(0).dst().module_name(), "AGC");
  EXPECT_EQ(routeRequests[0].routes(0).dst().conn_name(), "g-1");
  EXPECT_EQ(routeRequests[0].routes(0).dst().tag(), "P_CMD");

  server->Shutdown();
}

// 验证：即使 DataCenter.jsonc 目标态为空，ConfigPusher 仍会启动 DataCenter 并按空目标态清空旧标签/旧路由。
TEST(ConfigPusherApplyConfigTest, EmptyDataCenterJsonStillAppliesAsTargetState) {
  ScopedTempDir workDir;
  ScopedCwd cwd(workDir.path());

  const auto configDir = workDir.path() / "configPusher";
  WriteFile(configDir / "DataCenter.jsonc", R"json(
{
  "point_tables": [],
  "routes": {
    "routes": []
  }
}
)json");

  WritePersistentTrace(workDir.path(), "DataCenter", "state");

  FakeDataCenterService dataCenterService;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.RegisterService(&dataCenterService);
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &port);
  auto server = builder.BuildAndStart();
  ASSERT_NE(server, nullptr);
  ASSERT_GT(port, 0);
  const auto dataCenterAddr = std::string("127.0.0.1:") + std::to_string(port);

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleInfos *resp) {
        resp->Clear();
        *resp->add_module_info() = MakeModuleInfo("DataCenter");
        return grpc::Status::OK;
      }));

  size_t runningInfoCalls = 0;
  EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .Times(AtLeast(2))
      .WillRepeatedly(Invoke([&](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleRunningInfos *resp) {
        resp->Clear();
        if (runningInfoCalls++ >= 1) {
          auto *running = resp->add_module_running_info();
          running->set_module_name("DataCenter");
          running->set_inner_grpc_server(dataCenterAddr);
        }
        return grpc::Status::OK;
      }));

  EXPECT_CALL(*stub, StartModule(_, _, _))
      .Times(1)
      .WillOnce(Invoke([](grpc::ClientContext *,
                          const ModuleManagerProto::ModuleInfo &info,
                          ModuleManagerProto::Empty *) {
        EXPECT_EQ(info.module_name(), "DataCenter");
        return grpc::Status::OK;
      }));

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir);

  ConfigPusherTestPeer::ApplyConfig(pusher);

  const auto connTagsRequests = dataCenterService.connTagsRequests();
  ASSERT_EQ(connTagsRequests.size(), 2u);
  for (const auto& req : connTagsRequests) {
    EXPECT_TRUE(req.replace());
    EXPECT_EQ(req.tags_size(), 0);
  }

  const auto routeRequests = dataCenterService.routeRequests();
  ASSERT_EQ(routeRequests.size(), 1u);
  EXPECT_TRUE(routeRequests[0].replace());
  EXPECT_EQ(routeRequests[0].routes_size(), 0);

  server->Shutdown();
}

// 验证：存在 AVC jsonc 时，ConfigPusher 会启动 DataCenter 与 AVC，并按目标态收敛删除旧组、停止运行中的同名组后下发配置。
TEST(ConfigPusherApplyConfigTest, AppliesAvcJsoncAndStartsDataCenterAndAvcModules) {
  ScopedTempDir workDir;
  ScopedCwd cwd(workDir.path());

  const auto configDir = workDir.path() / "configPusher";
  WriteFile(configDir / "avc.jsonc", R"json(
{
  "avc": {
    "groups": [
      {
        "upsert": {
          "create_only": false,
          "config": {
            "group_name": "avc-1",
            "voltage_meas": { "tag": "BUS_V_MEAS", "unit": "V" },
            "voltage_cmd": { "tag": "BUS_V_CMD", "unit": "V" },
            "voltage_control": {
              "kp": 2.0,
              "deadband": 0.1
            },
            "strategy": {
              "weighted": {}
            },
            "members": [
              {
                "member_name": "svg-1",
                "controllable": true,
                "weight": 1.0,
                "q_min_kvar": -150,
                "q_max_kvar": 150,
                "q_meas": { "tag": "SVG1_Q_MEAS", "unit": "kVar" },
                "q_set": {
                  "signal": { "tag": "SVG1_Q_SET", "unit": "kVar" },
                  "mode": "VALUE_MODE_ABSOLUTE"
                }
              }
            ]
          }
        },
        "start": true
      }
    ]
  }
}
)json");

  WritePersistentTrace(workDir.path(), "DataCenter", "state");
  WritePersistentTrace(workDir.path(), "AVC", "groups");

  FakeAvcService avcService;
  FakeDataCenterService dataCenterService;
  avcService.addExistingGroup("avc-legacy", AVCProto::GROUP_STATE_STOPPED);
  avcService.addExistingGroup("avc-1", AVCProto::GROUP_STATE_RUNNING);

  grpc::ServerBuilder builder;
  int avcPort = 0;
  builder.RegisterService(&dataCenterService);
  builder.RegisterService(&avcService);
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &avcPort);
  auto avcServer = builder.BuildAndStart();
  ASSERT_NE(avcServer, nullptr);
  ASSERT_GT(avcPort, 0);
  const auto avcAddr = std::string("127.0.0.1:") + std::to_string(avcPort);

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleInfos *resp) {
        resp->Clear();
        *resp->add_module_info() = MakeModuleInfo("DataCenter");
        *resp->add_module_info() = MakeModuleInfo("AVC");
        return grpc::Status::OK;
      }));

  size_t runningInfoCalls = 0;
  EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .Times(AtLeast(3))
      .WillRepeatedly(Invoke([&](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleRunningInfos *resp) {
        resp->Clear();
        const size_t currentCall = runningInfoCalls++;
        if (currentCall >= 1) {
          auto *dataCenter = resp->add_module_running_info();
          dataCenter->set_module_name("DataCenter");
          dataCenter->set_inner_grpc_server(avcAddr);
        }
        if (currentCall >= 2) {
          auto *avc = resp->add_module_running_info();
          avc->set_module_name("AVC");
          avc->set_inner_grpc_server(avcAddr);
        }
        return grpc::Status::OK;
      }));

  {
    InSequence seq;
    EXPECT_CALL(*stub, StartModule(_, _, _))
        .WillOnce(Invoke([](grpc::ClientContext *,
                            const ModuleManagerProto::ModuleInfo &info,
                            ModuleManagerProto::Empty *) {
          EXPECT_EQ(info.module_name(), "DataCenter");
          return grpc::Status::OK;
        }));
    EXPECT_CALL(*stub, StartModule(_, _, _))
        .WillOnce(Invoke([](grpc::ClientContext *,
                            const ModuleManagerProto::ModuleInfo &info,
                            ModuleManagerProto::Empty *) {
          EXPECT_EQ(info.module_name(), "AVC");
          return grpc::Status::OK;
        }));
  }

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir);

  ConfigPusherTestPeer::ApplyConfig(pusher);

  const auto deleteRequests = avcService.deleteRequests();
  ASSERT_EQ(deleteRequests.size(), 1u);
  EXPECT_EQ(deleteRequests[0].group_name(), "avc-legacy");

  const auto stopRequests = avcService.stopRequests();
  ASSERT_EQ(stopRequests.size(), 1u);
  EXPECT_EQ(stopRequests[0].group_name(), "avc-1");

  const auto upsertRequests = avcService.upsertRequests();
  ASSERT_EQ(upsertRequests.size(), 1u);
  EXPECT_EQ(upsertRequests[0].config().group_name(), "avc-1");
  EXPECT_TRUE(upsertRequests[0].config().has_voltage_meas());
  EXPECT_TRUE(upsertRequests[0].config().has_voltage_cmd());
  ASSERT_EQ(upsertRequests[0].config().members_size(), 1);
  EXPECT_EQ(upsertRequests[0].config().members(0).q_set().mode(), AVCProto::VALUE_MODE_ABSOLUTE);

  EXPECT_EQ(avcService.startGroupCalls(), 0u);

  avcServer->Shutdown();
}

// 验证：存在 Calc jsonc 时，ConfigPusher 会启动 DataCenter 与 Calc，并按目标态收敛删除旧组、停止运行中的同名组后下发配置。
TEST(ConfigPusherApplyConfigTest, AppliesCalcJsoncAndStartsDataCenterAndCalcModules) {
  ScopedTempDir workDir;
  ScopedCwd cwd(workDir.path());

  const auto configDir = workDir.path() / "configPusher";
  WriteFile(configDir / "calc.jsonc", R"json(
{
  "calc": {
    "groups": [
      {
        "upsert": {
          "create_only": false,
          "config": {
            "group_name": "calc-1",
            "items": [
              {
                "item_name": "sum",
                "operator_kind": "OPERATOR_KIND_ADD",
                "left_operand": {
                  "source_kind": "OPERAND_SOURCE_ROUTED_INPUT"
                },
                "right_operand": {
                  "source_kind": "OPERAND_SOURCE_CONSTANT",
                  "constant": { "double_value": 10.0 }
                }
              }
            ]
          }
        },
        "start": true
      }
    ]
  }
}
)json");

  WritePersistentTrace(workDir.path(), "DataCenter", "state");
  WritePersistentTrace(workDir.path(), "Calc", "groups");

  FakeCalcService calcService;
  FakeDataCenterService dataCenterService;
  calcService.addExistingGroup("calc-legacy", CalcProto::GROUP_STATE_STOPPED);
  calcService.addExistingGroup("calc-1", CalcProto::GROUP_STATE_RUNNING);

  grpc::ServerBuilder builder;
  int calcPort = 0;
  builder.RegisterService(&dataCenterService);
  builder.RegisterService(&calcService);
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(), &calcPort);
  auto calcServer = builder.BuildAndStart();
  ASSERT_NE(calcServer, nullptr);
  ASSERT_GT(calcPort, 0);
  const auto calcAddr = std::string("127.0.0.1:") + std::to_string(calcPort);

  auto stub = std::make_shared<ModuleManagerProto::MockModuleManageStub>();
  EXPECT_CALL(*stub, GetModuleInfo(_, _, _))
      .WillOnce(Invoke([](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleInfos *resp) {
        resp->Clear();
        *resp->add_module_info() = MakeModuleInfo("DataCenter");
        *resp->add_module_info() = MakeModuleInfo("Calc");
        return grpc::Status::OK;
      }));

  size_t runningInfoCalls = 0;
  EXPECT_CALL(*stub, GetRunningModuleInfo(_, _, _))
      .Times(AtLeast(3))
      .WillRepeatedly(Invoke([&](grpc::ClientContext *, const ModuleManagerProto::Empty &, ModuleManagerProto::ModuleRunningInfos *resp) {
        resp->Clear();
        const size_t currentCall = runningInfoCalls++;
        if (currentCall >= 1) {
          auto *dataCenter = resp->add_module_running_info();
          dataCenter->set_module_name("DataCenter");
          dataCenter->set_inner_grpc_server(calcAddr);
        }
        if (currentCall >= 2) {
          auto *calc = resp->add_module_running_info();
          calc->set_module_name("Calc");
          calc->set_inner_grpc_server(calcAddr);
        }
        return grpc::Status::OK;
      }));

  {
    InSequence seq;
    EXPECT_CALL(*stub, StartModule(_, _, _))
        .WillOnce(Invoke([](grpc::ClientContext *,
                            const ModuleManagerProto::ModuleInfo &info,
                            ModuleManagerProto::Empty *) {
          EXPECT_EQ(info.module_name(), "DataCenter");
          return grpc::Status::OK;
        }));
    EXPECT_CALL(*stub, StartModule(_, _, _))
        .WillOnce(Invoke([](grpc::ClientContext *,
                            const ModuleManagerProto::ModuleInfo &info,
                            ModuleManagerProto::Empty *) {
          EXPECT_EQ(info.module_name(), "Calc");
          return grpc::Status::OK;
        }));
  }

  ConfigPusherClass pusher;
  pusher.setModuleManagerStub(stub);
  pusher.setConfigDirForTest(configDir);

  ConfigPusherTestPeer::ApplyConfig(pusher);

  const auto deleteRequests = calcService.deleteRequests();
  ASSERT_EQ(deleteRequests.size(), 1u);
  EXPECT_EQ(deleteRequests[0].group_name(), "calc-legacy");

  const auto stopRequests = calcService.stopRequests();
  ASSERT_EQ(stopRequests.size(), 1u);
  EXPECT_EQ(stopRequests[0].group_name(), "calc-1");

  const auto upsertRequests = calcService.upsertRequests();
  ASSERT_EQ(upsertRequests.size(), 1u);
  EXPECT_EQ(upsertRequests[0].config().group_name(), "calc-1");
  ASSERT_EQ(upsertRequests[0].config().items_size(), 1);
  EXPECT_EQ(upsertRequests[0].config().items(0).item_name(), "sum");
  EXPECT_EQ(upsertRequests[0].config().items(0).operator_kind(), CalcProto::OPERATOR_KIND_ADD);
  EXPECT_EQ(upsertRequests[0].config().items(0).left_operand().source_kind(),
            CalcProto::OPERAND_SOURCE_ROUTED_INPUT);
  EXPECT_EQ(upsertRequests[0].config().items(0).right_operand().source_kind(),
            CalcProto::OPERAND_SOURCE_CONSTANT);
  EXPECT_DOUBLE_EQ(upsertRequests[0].config().items(0).right_operand().constant().double_value(), 10.0);

  EXPECT_EQ(calcService.startGroupCalls(), 0u);

  calcServer->Shutdown();
}
