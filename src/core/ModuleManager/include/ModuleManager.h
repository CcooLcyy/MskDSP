#pragma once

#include <boost/dll.hpp>
#include <boost/dll/runtime_symbol_info.hpp>
#include <atomic>
#include <memory>
#include <mutex>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "Logger.h"
#include "ModuleInterface.h"
#include "ModuleManager.pb.h"
#include "ThreadUtil.hpp"

namespace ModuleManager {
class ModuleManagerServiceImpl;
class PlatformAccessControl;

enum class ModuleOpError {
  kOk,
  kNotFound,
  kInvalidArgument,
  kFailedPrecondition,
  kInternal,
};

struct ModuleOpResult {
  ModuleOpError error;
  std::string message;

  bool ok() const {
    return error == ModuleOpError::kOk;
  }
};

class LibInfo {
public:
  LibInfo() = default;
  LibInfo(const LibInfo &) = delete;
  LibInfo &operator=(const LibInfo &) = delete;

  static std::shared_ptr<LibInfo> create(ModuleManagerProto::ModuleInfo moduleInfo) {
    auto module = std::shared_ptr<LibInfo>(new LibInfo());

    auto libPath = std::string("./module/") + moduleInfo.lib_name();
    LOG_INFO("加载模块库: {}", libPath);
    module->lib.load(libPath);
    auto create = module->lib.get<ModuleInterface::ModuleInterface *()>("create");
    module->instance = std::shared_ptr<ModuleInterface::ModuleInterface>((create()));
    module->metaData = module->instance->metaData();
    module->thread = StartModuleThread(
        module->metaData.name,
        [instance = module->instance](std::stop_token stop) { instance->start(stop); });
    return module;
  }
  ModuleInterface::MetaData MetaData() {
    return metaData;
  }
  void cleanUp() {
    thread.request_stop();
    if (instance) {
      instance->shutdownServers();
    }
    if (thread.joinable()) {
      thread.join();
    }
    instance.reset();
    if (lib.is_loaded()) {
      lib.unload();
    }
  }

private:
  boost::dll::shared_library lib;
  std::shared_ptr<ModuleInterface::ModuleInterface> instance;
  std::jthread thread;
  ModuleInterface::MetaData metaData;
};

class ModuleManager : public ModuleInterface::ModuleInterface {
public:
  explicit ModuleManager();
  ~ModuleManager();

  virtual void start(std::stop_token stopToken) override;

  ModuleOpResult loadModule(ModuleManagerProto::ModuleInfo moduleInfo);
  ModuleOpResult unloadModule(ModuleManagerProto::ModuleInfo moduleInfo);
  const ModuleManagerProto::ModuleInfos &getModuleInfos();
  ModuleManagerProto::ModuleRunningInfos getModuleRunningInfos();
  // 现场中继仅在管理服务建立前注入，使用同一管理端口。
  void SetFieldRelay(std::shared_ptr<grpc::Service> service);
  void SetPlatformAccessControl(std::shared_ptr<PlatformAccessControl> control);
  // 仅在管理器启动前注入，复用管理服务端口及其已有的远程隧道。
  void SetBackupRelay(std::shared_ptr<grpc::Service> service);
  // 仅在管理器启动前注入。保护接口仅接受维护侧电脑，平台通过对应专用隧道协调。
  void SetVerticalMaintenance(std::shared_ptr<grpc::Service> service);
  bool CanCaptureConfiguration() const { return initialized_.load() && !stopping_.load(); }
  void saveModuleStartConfig(ModuleManagerProto::ModuleInfos moduleInfos);

private:
  void autoStartModulesFromConfig();
  void stopAllModules();
  void ensureModuleInfos();
  void initModuleInfos();
  ModuleManagerProto::ModuleVersion parseVersion(std::string libName);
  ModuleOpResult resolveModuleName(const ModuleManagerProto::ModuleInfo &moduleInfo, std::string *moduleName);
  ModuleOpResult startModuleByName(const std::string &moduleName, std::unique_lock<std::mutex> &lock);
  ModuleOpResult stopModuleByName(const std::string &moduleName, std::unique_lock<std::mutex> &lock);
  ModuleOpResult resolveStartOrder(const std::string &moduleName, std::vector<std::string> *order);
  ModuleOpResult resolveStopOrder(const std::string &moduleName, std::vector<std::string> *order);
  bool isModuleRunning(const std::string &moduleName) const;
  bool stopRunningModuleByName(const std::string &moduleName, std::unique_lock<std::mutex> &lock);

  std::mutex lifecycleMutex_;
  std::atomic_bool stopping_{false};
  std::atomic_bool initialized_{false};
  bool moduleStopInProgress_{false};
  ModuleManagerProto::ModuleInfos moduleInfos_;
  std::vector<std::shared_ptr<LibInfo>> libInfoVec_;
  std::shared_ptr<ModuleManagerServiceImpl> moduleManagerService_;
  std::shared_ptr<grpc::Service> fieldRelay_;
  std::shared_ptr<grpc::Service> alarmService_;
  std::shared_ptr<grpc::Service> backupRelay_;
  std::shared_ptr<grpc::Service> verticalMaintenance_;
  std::unordered_map<std::string, ModuleManagerProto::ModuleInfo> moduleInfoByName_;
  std::unordered_map<std::string, std::vector<std::string>> reverseDependencies_;
  std::unordered_map<std::string, boost::dll::shared_library> manifestLibs_;
  bool moduleInfosReady_{false};
};
}  // namespace ModuleManager
