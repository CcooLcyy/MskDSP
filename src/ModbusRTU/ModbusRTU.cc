#include "ModbusRTU.h"

#include <boost/dll.hpp>
#include <cstdint>
#include <latch>
#include <memory>
#include <stop_token>
#include <vector>

#include "Logger.h"
#include "ModbusRTUGrpcService.h"
#include "ModbusRTULibInfo.h"
#include "ModuleManager.pb.h"
#include "mskdsp/ModbusTemplateBindings.hpp"

namespace {
const std::string &GetSerializedManifest() {
  static const std::string kSerialized = []() {
    ModuleManagerProto::ModuleManifest manifest;
    manifest.set_module_name(ModbusRTULibInfo.LIB_NAME);
    auto version = manifest.mutable_version();
    version->set_major(ModbusRTULibInfo.VERSION_MAJOR);
    version->set_minor(ModbusRTULibInfo.VERSION_MINOR);
    version->set_patch(ModbusRTULibInfo.VERSION_PATCH);
    version->set_version(ModbusRTULibInfo.VERSION);

    auto dependency = manifest.add_dependencies();
    dependency->set_module_name("DataCenter");
    dependency->set_version_range("=0.0.1");

    auto mqttDependency = manifest.add_dependencies();
    mqttDependency->set_module_name("MQTTManager");
    mqttDependency->set_version_range("=0.0.1");

    return manifest.SerializeAsString();
  }();
  return kSerialized;
}
}  // namespace

namespace ModbusRTU {
ModbusRTU::ModbusRTU() :
  ModuleInterface(),
  modbusRTUService_(std::make_shared<ModbusRTUGrpcServiceImpl>()),
  commandService_(std::make_shared<ModbusRTUCommandExecutorServiceImpl>()),
  linkManager_(ModbusRTULibInfo.LIB_NAME) {
  initLibInfo(ModbusRTULibInfo);
}
ModbusRTU::~ModbusRTU() {}
void ModbusRTU::start(std::stop_token stopToken) {
  LOG_INFO("ModbusRTU 模块启动");
  LOG_INFO("ModbusRTU 依赖模块: DataCenter, MQTTManager");
  // 模块管理器先请求退出，再关闭服务。此时先唤醒所有轮询，避免在途 RPC 等待排队的读。
  std::latch stopped{1};
  std::stop_callback stopLinks(stopToken, [&] {
    linkManager_.RequestStop();
    stopped.count_down();
  });
  if (stopToken.stop_requested()) return;
  modbusRTUService_->setModbusRTU(this);
  commandService_->setModbusRTU(this);
  LOG_INFO("ModbusRTU 服务实例绑定完成");
  std::vector<std::shared_ptr<grpc::Service>> services{modbusRTUService_, commandService_};
  linkManager_.PrepareLinkRestore();
  grpcServerBuilder(services, mskdsp::kMaxModbusPointTableMessageBytes);
  LOG_INFO("ModbusRTU gRPC 服务已启动");
  linkManager_.LoadPersistedConfig();

  stopped.wait();
  LOG_INFO("ModbusRTU 模块停止");
}

LinkManager &ModbusRTU::linkManager() {
  return linkManager_;
}

const LinkManager &ModbusRTU::linkManager() const {
  return linkManager_;
}
}  // namespace ModbusRTU

extern "C" BOOST_SYMBOL_EXPORT ModuleInterface::ModuleInterface *create() {
  return new ModbusRTU::ModbusRTU();
}

extern "C" BOOST_SYMBOL_EXPORT bool GetModuleManifestPb(const uint8_t **data, size_t *size) {
  if (data == nullptr || size == nullptr) {
    return false;
  }
  const auto &serialized = GetSerializedManifest();
  *data = reinterpret_cast<const uint8_t *>(serialized.data());
  *size = serialized.size();
  return true;
}
