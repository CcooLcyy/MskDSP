#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/server_context.h>
#include <gtest/gtest.h>
#include <spawn.h>
#include <sys/wait.h>

#include <boost/log/expressions.hpp>
#include <boost/log/utility/setup/console.hpp>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "ModuleManager.h"
#include "ModuleManagerGrpcService.h"
#include "mskdsp/ConfigDatabase.h"

extern char **environ;

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;

constexpr const char *kDummyModuleName = "Dummy";
constexpr const char *kAvcModuleName = "AVC";
constexpr const char *kDataCenterModuleName = "DataCenter";

fs::path LibDir() {
  return fs::path("module");
}
fs::path ConfDir() {
  return fs::path("conf");
}
fs::path SocketDir() {
  return fs::path("socket");
}
fs::path LogDir() {
  return fs::path("log");
}
fs::path AutoStartConfigPath() {
  return ConfDir() / "module_manager.jsonc";
}

std::string DummyLibPrefix() {
  return std::string("lib") + kDummyModuleName + ".so";
}
std::string AvcLibPrefix() {
  return std::string("lib") + kAvcModuleName + ".so";
}

std::string DataCenterLibPrefix() {
  return std::string("lib") + kDataCenterModuleName + ".so";
}

std::string FindDummyLibFileName() {
  const auto prefix = DummyLibPrefix();
  for (const auto &entry : fs::directory_iterator(LibDir())) {
    if (entry.is_symlink() || !entry.is_regular_file()) {
      continue;
    }
    const auto name = entry.path().filename().string();
    if (name.rfind(prefix, 0) == 0) {
      return name;
    }
  }
  return {};
}

bool IsTestModuleLibFile(const std::string &name) {
  return name.rfind(DummyLibPrefix(), 0) == 0 ||
         name.rfind(AvcLibPrefix(), 0) == 0 ||
         name.rfind(DataCenterLibPrefix(), 0) == 0;
}

void CleanTestEnvKeepDummyLib() {
  // 重建配置目录，保留应用自行创建套接字和日志目录的路径。
  fs::remove_all(ConfDir());
  fs::remove_all(SocketDir());
  fs::remove_all(LogDir());
  fs::create_directories(ConfDir());

  // 保留假模块共享库及其符号链接链路，移除测试过程中产生的其他产物。
  fs::create_directories(LibDir());
  for (const auto &entry : fs::directory_iterator(LibDir())) {
    const auto name = entry.path().filename().string();
    if (IsTestModuleLibFile(name)) {
      continue;
    }
    fs::remove_all(entry.path());
  }
}

void WriteAutoStartConfig(const std::string &content) {
  fs::create_directories(ConfDir());
  std::ofstream ofs(AutoStartConfigPath(), std::ios::trunc);
  ofs << content;
}

ModuleManagerProto::ModuleInfo FindModuleInfoByName(const ModuleManagerProto::ModuleInfos &infos, const std::string &name) {
  for (const auto &info : infos.module_info()) {
    if (info.module_name() == name) {
      return info;
    }
  }
  ADD_FAILURE() << "ModuleInfo not found for module_name=" << name;
  return {};
}

bool HasModuleInfoByName(const ModuleManagerProto::ModuleInfos &infos, const std::string &name) {
  for (const auto &info : infos.module_info()) {
    if (info.module_name() == name) {
      return true;
    }
  }
  return false;
}

bool HasUsableModuleInfo(const ModuleManagerProto::ModuleInfos &infos, const std::string &name) {
  for (const auto &info : infos.module_info()) {
    if (info.module_name() != name) {
      continue;
    }
    if (!info.manifest_error().empty()) {
      return false;
    }
    for (const auto &dependency : info.dependencies()) {
      if (!HasModuleInfoByName(infos, dependency.module_name())) {
        return false;
      }
    }
    return true;
  }
  return false;
}

std::optional<std::pair<std::string, std::string>> FindAvailableSqliteTraceableModule(const ModuleManagerProto::ModuleInfos &infos) {
  const std::vector<std::pair<std::string, std::string>> candidates = {
      {"DataCenter", "state"},
      {"IEC104", "links"},
      {"ModbusRTU", "links"},
      {"DLT645", "links"},
      {"AGC", "groups"},
      {"AVC", "groups"},
      {"Calc", "groups"}};
  for (const auto &candidate : candidates) {
    if (HasUsableModuleInfo(infos, candidate.first)) {
      return candidate;
    }
  }
  return std::nullopt;
}

int CountRunningModuleByName(const ModuleManagerProto::ModuleRunningInfos &infos, const std::string &name) {
  int count = 0;
  for (const auto &info : infos.module_running_info()) {
    if (info.module_name() == name) {
      ++count;
    }
  }
  return count;
}

class ModuleManagerStartup {
public:
  explicit ModuleManagerStartup(ModuleManager::ModuleManager &mgr)
      : worker_([&mgr](std::stop_token stop) { mgr.start(stop); }) {}

  ~ModuleManagerStartup() {
    Stop();
    boost::log::core::get()->remove_sink(sink_);
  }

  bool WaitForAutoStart() {
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    do {
      {
        auto backend = sink_->locked_backend();
        if (logs_.view().find("自动启动流程完成") != std::string_view::npos) {
          return true;
        }
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
  }

  void Stop() {
    if (worker_.joinable()) {
      worker_.request_stop();
      worker_.join();
    }
  }

private:
  std::ostringstream logs_;
  decltype(boost::log::add_console_log(logs_)) sink_ = boost::log::add_console_log(
      logs_, boost::log::keywords::format = (boost::log::expressions::stream << boost::log::expressions::smessage));
  std::jthread worker_;
};

fs::path DummyStartedPath() {
  return ConfDir() / "module-manager-test-Dummy.started";
}

fs::path DummyStoppedPath() {
  return ConfDir() / "module-manager-test-Dummy.stopped";
}

bool WaitForDummyThread() {
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  do {
    if (fs::exists(DummyStartedPath())) {
      return true;
    }
    std::this_thread::sleep_for(20ms);
  } while (std::chrono::steady_clock::now() < deadline);
  return false;
}

class MskDSPChild {
public:
  ~MskDSPChild() {
    if (pid_ > 0) {
      ::kill(pid_, SIGKILL);
      while (::waitpid(pid_, nullptr, 0) == -1 && errno == EINTR) {
      }
    }
  }

  int Start() {
    char executable[] = MSKDSP_TEST_EXECUTABLE;
    char *const arguments[] = {executable, nullptr};
    pid_t child = -1;
    const int result = ::posix_spawn(&child, executable, nullptr, nullptr, arguments, environ);
    if (result == 0) {
      pid_ = child;
    }
    return result;
  }

  int Signal(int signal) const {
    return ::kill(pid_, signal);
  }

  std::optional<int> Wait() {
    const auto deadline = std::chrono::steady_clock::now() + 25s;
    do {
      int status = 0;
      const auto waited = ::waitpid(pid_, &status, WNOHANG);
      if (waited == pid_) {
        pid_ = -1;
        return status;
      }
      if (waited < 0 && errno != EINTR) {
        if (errno == ECHILD) {
          pid_ = -1;
        }
        return std::nullopt;
      }
      std::this_thread::sleep_for(20ms);
    } while (std::chrono::steady_clock::now() < deadline);
    return std::nullopt;
  }

private:
  pid_t pid_{-1};
};

class ModuleManagerTest : public ::testing::Test {
protected:
  void SetUp() override {
    CleanTestEnvKeepDummyLib();
    ASSERT_TRUE(fs::exists(LibDir())) << "测试工作目录下必须存在 `module/`";

    // 确认假模块已构建并放置到 `./module`。
    ASSERT_FALSE(FindDummyLibFileName().empty())
        << "未在 `./module` 找到假模块共享库（期望前缀: " << DummyLibPrefix() << ")";
  }
};
}  // namespace

// 验证：getModuleInfos 会扫描 ./module 中的模块，并读取 manifest 与 manifest_error。
TEST_F(ModuleManagerTest, GetModuleInfosScansLibDirAndParsesVersion) {
  // 额外创建若干条目，覆盖扫描过滤与分支逻辑。
  std::ofstream(LibDir() / "libNoVersion.so").put('\n');
  std::ofstream(LibDir() / "libConfigPusher.so.1.0.0").put('\n');
  std::ofstream(LibDir() / "ab.so.0.0.1").put('\n');   // ".so" 出现过早，应被忽略。
  fs::create_directory(LibDir() / "libDir.so.0.0.1");  // 不是普通文件，应被忽略。

  // 符号链接应被忽略。
  const auto dummyFile = FindDummyLibFileName();
  ASSERT_FALSE(dummyFile.empty());
  fs::create_symlink(dummyFile, LibDir() / "libSymlink.so.0.0.1");

  ModuleManager::ModuleManager mgr;
  const auto &infos = mgr.getModuleInfos();

  const auto dummyInfo = FindModuleInfoByName(infos, kDummyModuleName);
  EXPECT_EQ(dummyInfo.lib_name(), dummyFile);
  EXPECT_EQ(dummyInfo.version().version(), "0.0.1");
  EXPECT_EQ(dummyInfo.version().major(), "0");
  EXPECT_EQ(dummyInfo.version().minor(), "0");
  EXPECT_EQ(dummyInfo.version().patch(), "1");
  EXPECT_TRUE(dummyInfo.manifest_error().empty());

  const auto noVerInfo = FindModuleInfoByName(infos, "NoVersion");
  EXPECT_EQ(noVerInfo.lib_name(), "libNoVersion.so");
  EXPECT_TRUE(noVerInfo.version().version().empty());
  EXPECT_TRUE(noVerInfo.version().major().empty());
  EXPECT_TRUE(noVerInfo.version().minor().empty());
  EXPECT_TRUE(noVerInfo.version().patch().empty());
  EXPECT_FALSE(noVerInfo.manifest_error().empty());

  // 确认被过滤的条目不会出现在结果中。
  EXPECT_FALSE(HasModuleInfoByName(infos, "Symlink"));
  EXPECT_FALSE(HasModuleInfoByName(infos, "Dir"));
  EXPECT_FALSE(HasModuleInfoByName(infos, "ConfigPusher"));
}

// 验证：loadModule/unloadModule 会启动/停止模块线程，并维护运行中模块列表。
TEST_F(ModuleManagerTest, LoadAndUnloadModuleUpdatesRunningInfos) {
  ModuleManager::ModuleManager mgr;
  const auto &infos = mgr.getModuleInfos();

  auto missing = ModuleManagerProto::ModuleInfo{};
  missing.set_module_name("Missing");
  missing.set_lib_name("libMissing.so.0.0.1");
  auto missingResult = mgr.loadModule(missing);
  EXPECT_FALSE(missingResult.ok());
  EXPECT_EQ(mgr.getModuleRunningInfos().module_running_info_size(), 0);

  const auto dummyInfo = FindModuleInfoByName(infos, kDummyModuleName);
  auto startResult = mgr.loadModule(dummyInfo);
  EXPECT_TRUE(startResult.ok());
  auto running = mgr.getModuleRunningInfos();
  ASSERT_EQ(running.module_running_info_size(), 1);
  EXPECT_EQ(running.module_running_info(0).module_name(), kDummyModuleName);
  EXPECT_EQ(running.module_running_info(0).lib_name(), dummyInfo.lib_name());
  EXPECT_FALSE(running.module_running_info(0).inner_grpc_server().empty());
  EXPECT_FALSE(running.module_running_info(0).outer_grpc_server().empty());

  auto wrongLibName = dummyInfo;
  wrongLibName.set_lib_name("libDummy.so.9.9.9");
  auto wrongStop = mgr.unloadModule(wrongLibName);
  EXPECT_FALSE(wrongStop.ok());
  EXPECT_EQ(mgr.getModuleRunningInfos().module_running_info_size(), 1);

  auto stopResult = mgr.unloadModule(dummyInfo);
  EXPECT_TRUE(stopResult.ok());
  EXPECT_EQ(mgr.getModuleRunningInfos().module_running_info_size(), 0);

  // 卸载未运行的模块应是空操作。
  auto stopAgain = mgr.unloadModule(dummyInfo);
  EXPECT_TRUE(stopAgain.ok());
}

// 验证：启动时读取 module_manager.jsonc 的 auto_start_modules 并自动加载模块。
TEST_F(ModuleManagerTest, AutoStartModulesFromJsonConfig) {
  WriteAutoStartConfig(R"jsonc(
{
  // 自动加载的模块列表
  "auto_start_modules": ["Dummy"]
}
)jsonc");

  ModuleManager::ModuleManager mgr;
  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());

  auto running = mgr.getModuleRunningInfos();
  ASSERT_EQ(running.module_running_info_size(), 1);
  EXPECT_EQ(running.module_running_info(0).module_name(), kDummyModuleName);
  ASSERT_TRUE(WaitForDummyThread()) << "停止前假模块线程必须已进入运行函数";

  startup.Stop();
  EXPECT_EQ(mgr.getModuleRunningInfos().module_running_info_size(), 0);
  EXPECT_TRUE(fs::exists(DummyStoppedPath()));
}

// 验证：管理器收到已经生效的停机请求时不会加载模块，启动 RPC 返回前置条件失败。
TEST_F(ModuleManagerTest, ModuleStartRpcIsRejectedAfterStopRequested) {
  WriteAutoStartConfig(R"({"auto_start_modules":["Dummy"]})");
  ModuleManager::ModuleManager mgr;
  std::stop_source stopSource;
  stopSource.request_stop();
  mgr.start(stopSource.get_token());

  ModuleManager::ModuleManagerServiceImpl service;
  service.getModuleManager(&mgr);
  grpc::ServerContext context;
  ModuleManagerProto::ModuleInfo dummyInfo;
  dummyInfo.set_module_name(kDummyModuleName);
  ModuleManagerProto::Empty out;
  EXPECT_EQ(service.StartModule(&context, &dummyInfo, &out).error_code(), grpc::StatusCode::FAILED_PRECONDITION);
  EXPECT_EQ(mgr.getModuleRunningInfos().module_running_info_size(), 0);
  EXPECT_FALSE(fs::exists(DummyStartedPath()));
  EXPECT_FALSE(fs::exists(DummyStoppedPath()));
}

// 验证：真实主进程处理 Docker 使用的 SIGTERM 和交互式 SIGINT，等待假模块线程收尾后正常退出。
TEST_F(ModuleManagerTest, ProcessSignalsWaitForModuleThreadCleanup) {
  WriteAutoStartConfig(R"({"auto_start_modules":["Dummy"]})");
  const auto address = "unix:" + (fs::absolute(SocketDir()) / "moduleManager.sock").string();
  for (const int signal : {SIGTERM, SIGINT}) {
    SCOPED_TRACE(signal);
    fs::remove(DummyStartedPath());
    MskDSPChild child;
    ASSERT_EQ(child.Start(), 0);
    auto channel = grpc::CreateChannel(address, grpc::InsecureChannelCredentials());
    auto stub = ModuleManagerProto::ModuleManage::NewStub(channel);
    const auto deadline = std::chrono::system_clock::now() + 5s;
    ASSERT_TRUE(channel->WaitForConnected(deadline));
    bool running = false;
    do {
      grpc::ClientContext context;
      context.set_deadline(deadline);
      ModuleManagerProto::Empty request;
      ModuleManagerProto::ModuleRunningInfos response;
      running = stub->GetRunningModuleInfo(&context, request, &response).ok() &&
                CountRunningModuleByName(response, kDummyModuleName) == 1;
      if (!running) {
        std::this_thread::sleep_for(20ms);
      }
    } while (!running && std::chrono::system_clock::now() < deadline);
    ASSERT_TRUE(running) << "发出停止信号前假模块必须已加载";
    ASSERT_TRUE(WaitForDummyThread()) << "发出停止信号前假模块线程必须已进入运行函数";
    ASSERT_EQ(child.Signal(signal), 0);
    const auto status = child.Wait();
    ASSERT_TRUE(status.has_value()) << "进程没有在容器停机期限内退出";
    ASSERT_TRUE(WIFEXITED(*status));
    EXPECT_EQ(WEXITSTATUS(*status), 0);
    EXPECT_TRUE(fs::remove(DummyStoppedPath())) << "进程退出前必须完成假模块收尾";
  }
}

// 验证：全新安装没有 SQLite 配置痕迹时，`UPPER` 模式仍会按显式业务模块列表启动所有可用模块；
// `ConfigPusher` 即使被误列入，也不会在该模式下启动。
TEST_F(ModuleManagerTest, UpperModeExplicitBusinessModuleListStartsWithoutSqliteTrace) {
  const std::vector<std::string> businessModules = {
      "DataCenter",
      "MQTTManager",
      "IEC104",
      "ModbusRTU",
      "DLT645",
      "AGC",
      "AVC",
      "Calc"};

  ASSERT_FALSE(fs::exists(ConfDir() / "config.db"));
  WriteAutoStartConfig(R"jsonc(
{
  "boot_config_mode": "UPPER",
  "auto_start_modules": [
    "DataCenter",
    "MQTTManager",
    "IEC104",
    "ModbusRTU",
    "DLT645",
    "AGC",
    "AVC",
    "Calc",
    "ConfigPusher"
  ]
}
)jsonc");

  ModuleManager::ModuleManager mgr;
  const auto &infos = mgr.getModuleInfos();
  std::vector<std::string> availableBusinessModules;
  for (const auto &moduleName : businessModules) {
    if (HasUsableModuleInfo(infos, moduleName)) {
      availableBusinessModules.push_back(moduleName);
    }
  }
  ASSERT_FALSE(availableBusinessModules.empty())
      << "当前测试环境至少应提供一个轻量业务模块";
  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());
  const auto running = mgr.getModuleRunningInfos();
  for (const auto &moduleName : availableBusinessModules) {
    EXPECT_EQ(CountRunningModuleByName(running, moduleName), 1)
        << "显式列出的可用业务模块未启动: " << moduleName;
  }
  EXPECT_EQ(CountRunningModuleByName(running, "ConfigPusher"), 0);
}

// 验证：显式自动启动列表包含重复项时，每个模块仍只会保留一个运行实例。
TEST_F(ModuleManagerTest, UpperModeExplicitAutoStartDeduplicatesRepeatedEntries) {
  WriteAutoStartConfig(R"jsonc(
{
  "boot_config_mode": "UPPER",
  "auto_start_modules": ["Dummy", "Dummy", "AVC", "Dummy", "AVC"]
}
)jsonc");

  ModuleManager::ModuleManager mgr;
  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());

  const auto running = mgr.getModuleRunningInfos();
  EXPECT_EQ(CountRunningModuleByName(running, kDummyModuleName), 1);
  EXPECT_EQ(CountRunningModuleByName(running, kAvcModuleName), 1);
  EXPECT_EQ(running.module_running_info_size(), 2);
}

// 验证：旧模式和旧模块名均被忽略，显式列表与数据库启动项可以共存。
TEST_F(ModuleManagerTest, RetiredPusherModeUsesSqliteAndExplicitModules) {
  ModuleManager::ModuleManager mgr;
  const auto &infos = mgr.getModuleInfos();
  const auto candidate = FindAvailableSqliteTraceableModule(infos);
  if (!candidate.has_value()) {
    GTEST_SKIP() << "当前测试环境未提供可验证 SQLite 持久化痕迹自动启动的真实模块";
  }

  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  ASSERT_TRUE(db.SaveBlob(candidate->first, candidate->second, "test.Payload", "payload").ok());
  WriteAutoStartConfig(R"jsonc(
{
  "boot_config_mode": "CONFIG_PUSHER",
  "auto_start_modules": ["ConfigPusher", "Dummy"]
}
)jsonc");

  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());

  const auto running = mgr.getModuleRunningInfos();
  EXPECT_EQ(CountRunningModuleByName(running, kDummyModuleName), 1);
  EXPECT_EQ(CountRunningModuleByName(running, candidate->first), 1);
  EXPECT_EQ(CountRunningModuleByName(running, "ConfigPusher"), 0);
}

// 验证：旧版未声明配置来源时，启动前也保留原有业务数据与无关条目。
TEST_F(ModuleManagerTest, MissingModePreservesAllExistingSqliteRows) {
  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  ASSERT_TRUE(db.SaveBlob("DataCenter", "state", "test.Payload", "payload").ok());
  ASSERT_TRUE(db.SaveBlob("IEC61850", "config", "test.Payload", "payload").ok());
  ASSERT_TRUE(db.SaveBlob("Custom", "keep", "test.Payload", "payload").ok());

  WriteAutoStartConfig(R"jsonc(
{
  "auto_start_modules": ["Dummy"]
}
)jsonc");

  ModuleManager::ModuleManager mgr;
  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());

  bool hasState = true;
  ASSERT_TRUE(db.HasAnyBlob("DataCenter", {"state"}, &hasState).ok());
  EXPECT_TRUE(hasState);
  bool hasIec61850Config = true;
  ASSERT_TRUE(db.HasAnyBlob("IEC61850", {"config"}, &hasIec61850Config).ok());
  EXPECT_TRUE(hasIec61850Config);
  bool hasCustom = false;
  ASSERT_TRUE(db.HasAnyBlob("Custom", {"keep"}, &hasCustom).ok());
  EXPECT_TRUE(hasCustom);

  const auto running = mgr.getModuleRunningInfos();
  EXPECT_EQ(CountRunningModuleByName(running, kDummyModuleName), 1);
}

// 验证：启动文件缺失时仍从持久化配置启动已有模块。
TEST_F(ModuleManagerTest, MissingStartupFileStartsPersistedModules) {
  ASSERT_FALSE(fs::exists(AutoStartConfigPath()));
  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  ASSERT_TRUE(db.SaveBlob(kAvcModuleName, "groups", "test.Payload", "payload").ok());
  ModuleManager::ModuleManager mgr;
  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());
  EXPECT_EQ(CountRunningModuleByName(mgr.getModuleRunningInfos(), kAvcModuleName), 1);
}

// 验证：`UPPER` 模式下发现 SQLite 持久化配置痕迹时，会自动启动对应模块。
TEST_F(ModuleManagerTest, UpperModeAutoStartsModuleFromSqlitePersistentTrace) {
  ModuleManager::ModuleManager mgr;
  const auto &infos = mgr.getModuleInfos();
  const auto candidate = FindAvailableSqliteTraceableModule(infos);
  if (!candidate.has_value()) {
    GTEST_SKIP() << "当前测试环境未提供可验证 SQLite 持久化痕迹自动启动的真实模块";
  }

  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  ASSERT_TRUE(db.SaveBlob(candidate->first, candidate->second, "test.Payload", "payload").ok());
  WriteAutoStartConfig(R"jsonc(
{
  "boot_config_mode": "UPPER"
}
)jsonc");

  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());

  const auto running = mgr.getModuleRunningInfos();
  EXPECT_EQ(CountRunningModuleByName(running, candidate->first), 1);
}

// 验证：`auto_start_modules` 与 SQLite 持久化配置痕迹同时命中时，重复启动会被安全跳过。
TEST_F(ModuleManagerTest, UpperModeSqliteTraceAutoStartCoexistsWithAutoStartModules) {
  ModuleManager::ModuleManager mgr;

  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  ASSERT_TRUE(db.SaveBlob(kDataCenterModuleName, "state", "test.Payload", "payload").ok());
  ASSERT_TRUE(db.SaveBlob(kAvcModuleName, "groups", "test.Payload", "payload").ok());
  WriteAutoStartConfig(R"jsonc(
{
  "boot_config_mode": "UPPER",
  "auto_start_modules": ["DataCenter"]
}
)jsonc");

  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());

  const auto running = mgr.getModuleRunningInfos();
  EXPECT_EQ(CountRunningModuleByName(running, kDataCenterModuleName), 1);
  EXPECT_EQ(CountRunningModuleByName(running, kAvcModuleName), 1);
  EXPECT_EQ(running.module_running_info_size(), 2);
}

// 验证：自动启动配置读取或解析失败时，会按安全模式回退为 `UPPER` 并继续按 SQLite 持久化配置痕迹自动启动模块。
TEST_F(ModuleManagerTest, InvalidAutoStartConfigFallsBackToUpperSqliteTraceAutoStart) {
  ModuleManager::ModuleManager mgr;
  const auto &infos = mgr.getModuleInfos();
  const auto candidate = FindAvailableSqliteTraceableModule(infos);
  if (!candidate.has_value()) {
    GTEST_SKIP() << "当前测试环境未提供可验证 SQLite 持久化痕迹自动启动的真实模块";
  }

  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  ASSERT_TRUE(db.SaveBlob(candidate->first, candidate->second, "test.Payload", "payload").ok());
  WriteAutoStartConfig(R"jsonc(
{
  "boot_config_mode":
)jsonc");

  ModuleManagerStartup startup(mgr);
  ASSERT_TRUE(startup.WaitForAutoStart());

  const auto running = mgr.getModuleRunningInfos();
  EXPECT_EQ(CountRunningModuleByName(running, candidate->first), 1);
}

// 验证：saveModuleStartConfig 会写入 SQLite，且可反序列化回原数据。
TEST_F(ModuleManagerTest, SaveModuleStartConfigWritesSqlite) {
  ModuleManager::ModuleManager mgr;
  const auto &infos = mgr.getModuleInfos();
  const auto dummyInfo = FindModuleInfoByName(infos, kDummyModuleName);

  ModuleManagerProto::ModuleInfos config;
  config.add_module_info()->CopyFrom(dummyInfo);

  mgr.saveModuleStartConfig(config);

  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  std::string payload;
  bool found = false;
  ASSERT_TRUE(db.LoadBlob("ModuleManager", "module_start_config", &payload, &found).ok());
  ASSERT_TRUE(found);

  ModuleManagerProto::ModuleInfos loaded;
  ASSERT_TRUE(loaded.ParseFromString(payload));
  EXPECT_EQ(loaded.SerializeAsString(), config.SerializeAsString());
}

// 验证：ModuleManagerGrpcService 将 RPC 调用正确委派给 ModuleManager。
TEST_F(ModuleManagerTest, GrpcServiceDelegatesToModuleManager) {
  ModuleManager::ModuleManager mgr;
  ModuleManager::ModuleManagerServiceImpl service;
  service.getModuleManager(&mgr);

  grpc::ServerContext context;
  ModuleManagerProto::Empty empty;

  ModuleManagerProto::ModuleInfos infos;
  ASSERT_TRUE(service.GetModuleInfo(&context, &empty, &infos).ok());
  const auto dummyInfo = FindModuleInfoByName(infos, kDummyModuleName);

  ModuleManagerProto::Empty out;
  ASSERT_TRUE(service.StartModule(&context, &dummyInfo, &out).ok());
  EXPECT_EQ(mgr.getModuleRunningInfos().module_running_info_size(), 1);

  ModuleManagerProto::ModuleRunningInfos running;
  ASSERT_TRUE(service.GetRunningModuleInfo(&context, &empty, &running).ok());
  EXPECT_EQ(running.module_running_info_size(), 1);

  ASSERT_TRUE(service.SaveModuleStartConfig(&context, &infos, &out).ok());
  mskdsp::ConfigDatabase db(ConfDir() / "config.db");
  bool found = false;
  ASSERT_TRUE(db.HasAnyBlob("ModuleManager", {"module_start_config"}, &found).ok());
  EXPECT_TRUE(found);

  ASSERT_TRUE(service.StopModule(&context, &dummyInfo, &out).ok());
  EXPECT_EQ(mgr.getModuleRunningInfos().module_running_info_size(), 0);

  ASSERT_TRUE(service.UploadModule(&context, &empty, &out).ok());
  ASSERT_TRUE(service.DeleteModule(&context, &dummyInfo, &out).ok());
}
