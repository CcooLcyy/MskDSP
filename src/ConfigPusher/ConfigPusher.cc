#include "ConfigPusher.h"

#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>

#include <boost/dll.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>

#include "AGC.grpc.pb.h"
#include "AVC.grpc.pb.h"
#include "Calc.grpc.pb.h"
#include "CellularDialer.grpc.pb.h"
#include "ControlOrchestrator.grpc.pb.h"
#include "ConfigPusher.pb.h"
#include "ConfigPusherApplyAgc.h"
#include "ConfigPusherApplyAvc.h"
#include "ConfigPusherApplyCalc.h"
#include "ConfigPusherApplyControlOrchestrator.h"
#include "ConfigPusherApplyDlt645.h"
#include "ConfigPusherApplyIec104.h"
#include "ConfigPusherApplyIec61850.h"
#include "ConfigPusherApplyModbusRtu.h"
#include "ConfigPusherConfigLoader.h"
#include "ConfigPusherDataCenter.h"
#include "ConfigPusherGrpcService.h"
#include "mskdsp/ModbusTemplateBindings.hpp"
#include "ConfigPusherLibInfo.h"
#include "ConfigPusherModuleManager.h"
#include "DLT645.grpc.pb.h"
#include "DataCenter.grpc.pb.h"
#include "IEC104.grpc.pb.h"
#include "IEC61850.grpc.pb.h"
#include "Logger.h"
#include "ModbusRTU.grpc.pb.h"
#include "ModbusTCP.grpc.pb.h"
#include "ConfigPusherApplyModbusTcp.h"
#include "ModuleManager.grpc.pb.h"
#include "ProtoLogUtil.hpp"
#include "mskdsp/IEC61850Limits.hpp"

namespace {
const std::string &GetSerializedManifest() {
  static const std::string kSerialized = []() {
    ModuleManagerProto::ModuleManifest manifest;
    manifest.set_module_name(ConfigPusherLibInfo.LIB_NAME);
    auto version = manifest.mutable_version();
    version->set_major(ConfigPusherLibInfo.VERSION_MAJOR);
    version->set_minor(ConfigPusherLibInfo.VERSION_MINOR);
    version->set_patch(ConfigPusherLibInfo.VERSION_PATCH);
    version->set_version(ConfigPusherLibInfo.VERSION);
    return manifest.SerializeAsString();
  }();
  return kSerialized;
}
}  // namespace

namespace ConfigPusher {
namespace {
constexpr const char *kBootConfigModeEnvName = "MSKDSP_BOOT_CONFIG_MODE";
constexpr const char *kBootConfigModeConfigPusher = "CONFIG_PUSHER";
constexpr const char *kBootConfigModeUpper = "UPPER";
constexpr const char *kIec104ConfigPath = "./conf/configPusher/iec104.jsonc";
constexpr const char *kIec61850ConfigPath = "./conf/configPusher/iec61850.jsonc";
constexpr const char *kModbusRtuConfigPath = "./conf/configPusher/modbus_rtu.jsonc";
constexpr const char *kModbusTcpConfigPath = "./conf/configPusher/modbus_tcp.jsonc";
constexpr const char *kDlt645ConfigPath = "./conf/configPusher/DLT645.jsonc";
constexpr const char *kDataCenterConfigPath = "./conf/configPusher/DataCenter.jsonc";
constexpr const char *kAgcConfigPath = "./conf/configPusher/agc.jsonc";
constexpr const char *kAvcConfigPath = "./conf/configPusher/avc.jsonc";
constexpr const char *kCalcConfigPath = "./conf/configPusher/calc.jsonc";
constexpr const char *kControlOrchestratorConfigPath = "./conf/configPusher/control_orchestrator.jsonc";
constexpr const char *kCellularDialerConfigPath = "./conf/configPusher/cellular_dialer.jsonc";
constexpr const char *kModuleManagerAddress = "127.0.0.1:17000";
constexpr const char *kDataCenterModuleName = "DataCenter";
constexpr const char *kIec104ModuleName = "IEC104";
constexpr const char *kIec61850ModuleName = "IEC61850";
constexpr const char *kModbusRtuModuleName = "ModbusRTU";
constexpr const char *kModbusTcpModuleName = "ModbusTCP";
constexpr const char *kDlt645ModuleName = "DLT645";
constexpr const char *kMqttManagerModuleName = "MQTTManager";
constexpr const char *kAgcModuleName = "AGC";
constexpr const char *kAvcModuleName = "AVC";
constexpr const char *kCalcModuleName = "Calc";
constexpr const char *kCellularDialerModuleName = "CellularDialer";
constexpr auto kModuleStartTimeout = std::chrono::seconds(5);

void applyCellularDialerConfig(const CellularDialerProto::SetConfigRequest &request,
                               ModuleManagerProto::ModuleManage::StubInterface *moduleStub,
                               const ModuleManagerProto::ModuleInfos &moduleInfos,
                               const ModuleManagerProto::ModuleRunningInfos &running) {
  auto runningDialer = findRunningInfo(running, kCellularDialerModuleName);
  if (!runningDialer) {
    auto moduleInfo = findModuleInfo(moduleInfos, kCellularDialerModuleName);
    if (!moduleInfo) {
      LOG_ERROR("未找到蜂窝拨号模块，跳过蜂窝拨号配置下发");
      return;
    }
    LOG_INFO("蜂窝拨号模块未运行，开始启动模块");
    if (!startModule(moduleStub, *moduleInfo)) {
      LOG_ERROR("启动蜂窝拨号模块失败，跳过蜂窝拨号配置下发");
      return;
    }
    runningDialer = waitForModule(moduleStub, kCellularDialerModuleName, kModuleStartTimeout);
  }
  if (!runningDialer || runningDialer->inner_grpc_server().empty()) {
    LOG_ERROR("蜂窝拨号模块内部服务地址不可用，跳过蜂窝拨号配置下发");
    return;
  }

  auto channel = grpc::CreateChannel(runningDialer->inner_grpc_server(), grpc::InsecureChannelCredentials());
  auto stub = CellularDialerProto::CellularDialerService::NewStub(channel);
  grpc::ClientContext context;
  context.set_wait_for_ready(true);
  context.set_deadline(std::chrono::system_clock::now() + kModuleStartTimeout);
  CellularDialerProto::DialerConfig response;
  LOG_INFO("发送 CellularDialer SetConfig 请求报文: {}", formatProtoForLog(request));
  auto status = stub->SetConfig(&context, request, &response);
  if (!status.ok()) {
    LOG_ERROR("蜂窝拨号配置下发失败: 错误码={}，原因={}", static_cast<int>(status.error_code()), status.error_message());
    return;
  }
  LOG_INFO("收到 CellularDialer SetConfig 响应报文: {}", formatProtoForLog(response));
  LOG_INFO("蜂窝拨号配置下发完成，当前修订号={}", response.revision());
}

std::optional<std::filesystem::path> ResolveConfigPusherDir() {
  try {
    auto libPath = boost::dll::this_line_location();
    std::filesystem::path modulePath(libPath.string());
    auto confDir = (modulePath.parent_path() / ".." / "conf" / "configPusher").lexically_normal();
    std::error_code ec;
    if (!std::filesystem::exists(confDir, ec)) {
      LOG_WARNING("ConfigPusher 未找到模块相对配置目录: {}，继续使用相对路径", confDir.string());
      return std::nullopt;
    }
    return confDir;
  } catch (const std::exception &ex) {
    LOG_WARNING("ConfigPusher 获取模块路径失败，继续使用相对路径: {}", ex.what());
    return std::nullopt;
  }
}

std::filesystem::path ResolveConfigPath(const std::optional<std::filesystem::path> &configDir,
                                        const char *fallbackPath) {
  if (!configDir.has_value()) {
    return std::filesystem::path(fallbackPath);
  }
  return *configDir / std::filesystem::path(fallbackPath).filename();
}

bool modbusNeedsMqtt(const ConfigPusherProto::Config &config) {
  if (!config.has_modbus_rtu()) {
    return false;
  }
  const auto &modbus = config.modbus_rtu();
  if (modbus.has_mqtt()) {
    return true;
  }
  for (const auto &task : modbus.links()) {
    if (task.has_link() && task.link().has_config() &&
        task.link().config().transport_type() == ModbusRTUProto::TRANSPORT_MQTT_UART) {
      return true;
    }
  }
  return false;
}

bool shouldApplyConfigOnStart() {
  const char *modeValue = std::getenv(kBootConfigModeEnvName);
  if (modeValue == nullptr || std::string_view(modeValue).empty()) {
    LOG_INFO("未检测到 boot_config_mode 环境变量，按默认模式 {} 执行配置下发", kBootConfigModeConfigPusher);
    return true;
  }

  const std::string_view mode(modeValue);
  if (mode == kBootConfigModeConfigPusher) {
    LOG_INFO("检测到 boot_config_mode={}，允许 ConfigPusher 执行配置下发", mode);
    return true;
  }
  if (mode == kBootConfigModeUpper) {
    LOG_INFO("检测到 boot_config_mode={}，ConfigPusher 仅启动服务，不执行配置下发", mode);
    return false;
  }

  LOG_WARNING("检测到未知 boot_config_mode={}，为避免覆盖现场配置，ConfigPusher 本次不执行配置下发", mode);
  return false;
}
}  // namespace

ConfigPusher::ConfigPusher() :
  ModuleInterface(),
  configPusherService_(std::make_shared<ConfigPusherGrpcServiceImpl>()) {
  initLibInfo(ConfigPusherLibInfo);
}

ConfigPusher::~ConfigPusher() {}

void ConfigPusher::start(std::stop_token stopToken) {
  LOG_INFO("ConfigPusher 模块启动");
  configPusherService_->getConfigPusher(this);
  grpcServerBuilder(configPusherService_);
  if (shouldApplyConfigOnStart()) {
    applyConfig();
  }

  std::mutex mu;
  std::condition_variable_any cv;
  std::stop_callback cb(stopToken, [&cv]() { cv.notify_all(); });
  std::unique_lock lock(mu);
  cv.wait(lock, [&stopToken]() { return stopToken.stop_requested(); });
  LOG_INFO("ConfigPusher 模块停止");
}

void ConfigPusher::setModuleManagerStub(std::shared_ptr<ModuleManagerProto::ModuleManage::StubInterface> stub) {
  moduleManagerStub_ = std::move(stub);
  LOG_INFO("ConfigPusher 已设置 ModuleManager Stub");
}

void ConfigPusher::setConfigDirForTest(std::optional<std::filesystem::path> dir) {
  configDirOverride_ = std::move(dir);
  if (configDirOverride_.has_value()) {
    LOG_INFO("ConfigPusher 使用测试配置目录: {}", configDirOverride_->string());
  } else {
    LOG_INFO("ConfigPusher 清理测试配置目录");
  }
}

void ConfigPusher::applyConfig() {
  auto configDir = configDirOverride_.has_value() ? configDirOverride_ : ResolveConfigPusherDir();
  if (configDir.has_value()) {
    LOG_INFO("ConfigPusher 配置目录已解析: {}", configDir->string());
  }

  auto iec104Config = LoadConfigFile(ResolveConfigPath(configDir, kIec104ConfigPath));
  const auto iec61850ConfigPath = ResolveConfigPath(configDir, kIec61850ConfigPath);
  auto iec61850Config = LoadConfigFile(iec61850ConfigPath);
  auto modbusConfig = LoadConfigFile(ResolveConfigPath(configDir, kModbusRtuConfigPath));
  auto modbusTcpConfig = LoadConfigFile(ResolveConfigPath(configDir, kModbusTcpConfigPath));
  auto dlt645Config = LoadConfigFile(ResolveConfigPath(configDir, kDlt645ConfigPath));
  auto dataCenterConfig = LoadDataCenterConfigFile(ResolveConfigPath(configDir, kDataCenterConfigPath));
  auto agcConfig = LoadConfigFile(ResolveConfigPath(configDir, kAgcConfigPath));
  auto avcConfig = LoadConfigFile(ResolveConfigPath(configDir, kAvcConfigPath));
  auto calcConfig = LoadConfigFile(ResolveConfigPath(configDir, kCalcConfigPath));
  auto controlOrchestratorConfig = LoadConfigFile(ResolveConfigPath(configDir, kControlOrchestratorConfigPath));
  auto cellularDialerConfig = LoadCellularDialerConfigFile(ResolveConfigPath(configDir, kCellularDialerConfigPath));

  const bool hasIec104 = iec104Config && iec104Config->has_iec104();
  const bool hasIec61850 = iec61850Config && iec61850Config->has_iec61850();
  const bool hasModbus = modbusConfig && modbusConfig->has_modbus_rtu();
  const bool hasModbusTcp = modbusTcpConfig && modbusTcpConfig->has_modbus_tcp();
  const bool hasModbusMqtt = modbusConfig && modbusNeedsMqtt(*modbusConfig);
  const bool hasDlt645 = dlt645Config && dlt645Config->has_dlt645();
  const bool hasAgc = agcConfig && agcConfig->has_agc();
  const bool hasAvc = avcConfig && avcConfig->has_avc();
  const bool hasCalc = calcConfig && calcConfig->has_calc();
  const bool hasControlOrchestrator = controlOrchestratorConfig && controlOrchestratorConfig->has_control_orchestrator();
  const bool hasDataCenter = dataCenterConfig.has_value();
  const bool requiresDataCenter = hasIec104 || hasModbus || hasModbusTcp || hasDlt645 ||
                                  hasAgc || hasAvc || hasCalc || hasControlOrchestrator || hasDataCenter;
  const bool wantsDataCenter = requiresDataCenter || hasIec61850;
  if (!hasIec104 && !hasIec61850 && !hasModbus && !hasModbusTcp && !hasDlt645 && !hasAgc &&
      !hasAvc && !hasCalc && !hasControlOrchestrator && !hasDataCenter && !cellularDialerConfig) {
    LOG_INFO("ConfigPusher 未找到需要下发的模块配置");
    return;
  }
  LOG_INFO("ConfigPusher 配置解析完成，开始准备下发配置");

  std::shared_ptr<ModuleManagerProto::ModuleManage::StubInterface> moduleStub;
  if (moduleManagerStub_) {
    moduleStub = moduleManagerStub_;
  } else {
    auto channel = grpc::CreateChannel(kModuleManagerAddress, grpc::InsecureChannelCredentials());
    moduleStub = std::shared_ptr<ModuleManagerProto::ModuleManage::StubInterface>(
        ModuleManagerProto::ModuleManage::NewStub(channel).release());
  }

  ModuleManagerProto::ModuleInfos moduleInfos;
  if (!fetchModuleInfos(moduleStub.get(), &moduleInfos)) {
    LOG_ERROR("获取模块信息失败，终止下发");
    return;
  }

  ModuleManagerProto::ModuleRunningInfos running;
  if (!fetchRunningModuleInfos(moduleStub.get(), &running)) {
    LOG_ERROR("获取运行中模块信息失败，终止下发");
    return;
  }

  if (cellularDialerConfig) {
    applyCellularDialerConfig(*cellularDialerConfig, moduleStub.get(), moduleInfos, running);
  }

  auto dataCenterInfo = findModuleInfo(moduleInfos, kDataCenterModuleName);
  auto runningDataCenter = findRunningInfo(running, kDataCenterModuleName);
  std::shared_ptr<grpc::Channel> dataCenterChannel;
  if (wantsDataCenter) {
    if (!dataCenterInfo) {
      LOG_WARNING("未找到DataCenter模块，IEC61850将以异步输出降级模式继续");
    } else if (!runningDataCenter) {
      LOG_INFO("DataCenter模块未运行，开始启动模块");
      if (!startModule(moduleStub.get(), *dataCenterInfo)) {
        LOG_ERROR("启动DataCenter模块失败，IEC61850将以异步输出降级模式继续");
      } else {
        runningDataCenter = waitForModule(
            moduleStub.get(), kDataCenterModuleName, kModuleStartTimeout);
        if (!runningDataCenter) {
          LOG_ERROR("等待DataCenter模块启动超时，IEC61850将以异步输出降级模式继续");
        } else {
          LOG_INFO("DataCenter模块已启动");
        }
      }
    } else {
      LOG_INFO("DataCenter模块已在运行");
    }

    if (runningDataCenter) {
      dataCenterChannel = grpc::CreateChannel(
          runningDataCenter->inner_grpc_server(),
          grpc::InsecureChannelCredentials());
      if (!dataCenterChannel->WaitForConnected(
              std::chrono::system_clock::now() + kModuleStartTimeout)) {
        LOG_ERROR("DataCenter模块已登记运行但内部gRPC服务未就绪，依赖DataCenter的配置停止下发，IEC61850继续按降级模式运行");
        runningDataCenter.reset();
        dataCenterChannel.reset();
      } else {
        LOG_INFO("DataCenter内部gRPC服务已就绪: 地址={}",
                 runningDataCenter->inner_grpc_server());
      }
    }
  }

  std::optional<ModuleManagerProto::ModuleInfo> iec61850Info;
  std::optional<ModuleManagerProto::ModuleRunningInfo> runningIec61850;
  if (hasIec61850) {
    iec61850Info = findModuleInfo(moduleInfos, kIec61850ModuleName);
    if (!iec61850Info) {
      LOG_ERROR("未找到模块: {}，跳过IEC61850目标态下发",
                kIec61850ModuleName);
    } else {
      runningIec61850 = findRunningInfo(running, kIec61850ModuleName);
      if (!runningIec61850) {
        LOG_INFO("IEC61850模块未运行，开始启动模块");
        if (!startModule(moduleStub.get(), *iec61850Info)) {
          LOG_ERROR("启动模块 {} 失败，跳过IEC61850目标态下发",
                    kIec61850ModuleName);
        } else {
          runningIec61850 = waitForModule(
              moduleStub.get(), kIec61850ModuleName, kModuleStartTimeout);
          if (!runningIec61850) {
            LOG_ERROR("等待IEC61850模块启动超时，跳过目标态下发");
          } else {
            LOG_INFO("IEC61850模块已启动");
          }
        }
      } else {
        LOG_INFO("IEC61850模块已在运行");
      }
    }
  }

  if (hasIec61850 && runningIec61850) {
    grpc::ChannelArguments channelArguments;
    channelArguments.SetMaxSendMessageSize(mskdsp::kIec61850MaxGrpcMessageBytes);
    channelArguments.SetMaxReceiveMessageSize(mskdsp::kIec61850MaxGrpcMessageBytes);
    auto iec61850Channel = grpc::CreateCustomChannel(
        runningIec61850->inner_grpc_server(),
        grpc::InsecureChannelCredentials(), channelArguments);
    if (!iec61850Channel->WaitForConnected(
            std::chrono::system_clock::now() + kModuleStartTimeout)) {
      LOG_ERROR("IEC61850模块内部gRPC服务未就绪，跳过目标态下发");
    } else {
      auto iec61850Stub =
          IEC61850Proto::IEC61850Service::NewStub(iec61850Channel);
      if (!applyIec61850Config(iec61850Config->iec61850(),
                               iec61850ConfigPath, iec61850Stub.get())) {
        LOG_ERROR("IEC61850配置下发存在错误");
      } else {
        LOG_INFO("IEC61850配置下发完成");
      }
    }
  }

  if (requiresDataCenter && (!dataCenterInfo || !runningDataCenter)) {
    LOG_ERROR("依赖DataCenter的配置无法继续下发");
    return;
  }
  std::optional<ModuleManagerProto::ModuleInfo> iec104Info;
  if (hasIec104) {
    iec104Info = findModuleInfo(moduleInfos, kIec104ModuleName);
    if (!iec104Info) {
      LOG_ERROR("未找到模块: {}", kIec104ModuleName);
      return;
    }
  }
  std::optional<ModuleManagerProto::ModuleInfo> modbusInfo;
  if (hasModbus) {
    modbusInfo = findModuleInfo(moduleInfos, kModbusRtuModuleName);
    if (!modbusInfo) {
      LOG_ERROR("未找到模块: {}", kModbusRtuModuleName);
      return;
    }
  }
  std::optional<ModuleManagerProto::ModuleInfo> modbusTcpInfo;
  if (hasModbusTcp) {
    modbusTcpInfo = findModuleInfo(moduleInfos, kModbusTcpModuleName);
    if (!modbusTcpInfo) {
      LOG_ERROR("未找到模块: {}", kModbusTcpModuleName);
      return;
    }
  }
  std::optional<ModuleManagerProto::ModuleInfo> dlt645Info;
  std::optional<ModuleManagerProto::ModuleInfo> mqttInfo;
  if (hasDlt645) {
    dlt645Info = findModuleInfo(moduleInfos, kDlt645ModuleName);
    if (!dlt645Info) {
      LOG_ERROR("未找到模块: {}", kDlt645ModuleName);
      return;
    }
  }
  if (hasDlt645 || hasModbusMqtt) {
    mqttInfo = findModuleInfo(moduleInfos, kMqttManagerModuleName);
    if (!mqttInfo) {
      LOG_ERROR("未找到模块: {}", kMqttManagerModuleName);
      return;
    }
  }
  std::optional<ModuleManagerProto::ModuleInfo> agcInfo;
  if (hasAgc) {
    agcInfo = findModuleInfo(moduleInfos, kAgcModuleName);
    if (!agcInfo) {
      LOG_ERROR("未找到模块: {}", kAgcModuleName);
      return;
    }
  }
  std::optional<ModuleManagerProto::ModuleInfo> avcInfo;
  if (hasAvc) {
    avcInfo = findModuleInfo(moduleInfos, kAvcModuleName);
    if (!avcInfo) {
      LOG_ERROR("未找到模块: {}", kAvcModuleName);
      return;
    }
  }
  std::optional<ModuleManagerProto::ModuleInfo> calcInfo;
  if (hasCalc) {
    calcInfo = findModuleInfo(moduleInfos, kCalcModuleName);
    if (!calcInfo) {
      LOG_ERROR("未找到模块: {}", kCalcModuleName);
      return;
    }
  }
  std::optional<ModuleManagerProto::ModuleInfo> controlOrchestratorInfo;
  if (hasControlOrchestrator) {
    controlOrchestratorInfo = findModuleInfo(moduleInfos, "ControlOrchestrator");
    if (!controlOrchestratorInfo) {
      LOG_ERROR("未找到模块: ControlOrchestrator");
      return;
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningIec104;
  if (hasIec104) {
    runningIec104 = findRunningInfo(running, kIec104ModuleName);
    if (!runningIec104) {
      LOG_INFO("IEC104 未运行，开始启动");
      if (!startModule(moduleStub.get(), *iec104Info)) {
        LOG_ERROR("启动模块 {} 失败", kIec104ModuleName);
        return;
      }
      runningIec104 = waitForModule(moduleStub.get(), kIec104ModuleName, kModuleStartTimeout);
      if (!runningIec104) {
        LOG_ERROR("等待 IEC104 启动超时");
        return;
      }
      LOG_INFO("IEC104 已启动");
    } else {
      LOG_INFO("IEC104 已在运行");
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningModbus;
  if (hasModbus) {
    runningModbus = findRunningInfo(running, kModbusRtuModuleName);
    if (!runningModbus) {
      LOG_INFO("ModbusRTU 未运行，开始启动");
      if (!startModule(moduleStub.get(), *modbusInfo)) {
        LOG_ERROR("启动模块 {} 失败", kModbusRtuModuleName);
        return;
      }
      runningModbus = waitForModule(moduleStub.get(), kModbusRtuModuleName, kModuleStartTimeout);
      if (!runningModbus) {
        LOG_ERROR("等待 ModbusRTU 启动超时");
        return;
      }
      LOG_INFO("ModbusRTU 已启动");
    } else {
      LOG_INFO("ModbusRTU 已在运行");
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningModbusTcp;
  if (hasModbusTcp) {
    runningModbusTcp = findRunningInfo(running, kModbusTcpModuleName);
    if (!runningModbusTcp) {
      LOG_INFO("ModbusTCP 未运行，开始启动模块");
      if (!startModule(moduleStub.get(), *modbusTcpInfo)) {
        LOG_ERROR("启动模块 {} 失败", kModbusTcpModuleName);
        return;
      }
      runningModbusTcp = waitForModule(moduleStub.get(), kModbusTcpModuleName, kModuleStartTimeout);
      if (!runningModbusTcp) {
        LOG_ERROR("等待 ModbusTCP 启动超时");
        return;
      }
      LOG_INFO("ModbusTCP 模块已启动");
    } else {
      LOG_INFO("ModbusTCP 模块已在运行");
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningMqtt;
  if ((hasDlt645 || hasModbusMqtt) && mqttInfo) {
    runningMqtt = findRunningInfo(running, kMqttManagerModuleName);
    if (!runningMqtt) {
      LOG_INFO("MQTTManager 未运行，开始启动");
      if (!startModule(moduleStub.get(), *mqttInfo)) {
        LOG_ERROR("启动模块 {} 失败", kMqttManagerModuleName);
        return;
      }
      runningMqtt = waitForModule(moduleStub.get(), kMqttManagerModuleName, kModuleStartTimeout);
      if (!runningMqtt) {
        LOG_ERROR("等待 MQTTManager 启动超时");
        return;
      }
      LOG_INFO("MQTTManager 已启动");
    } else {
      LOG_INFO("MQTTManager 已在运行");
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningDlt645;
  if (hasDlt645) {
    runningDlt645 = findRunningInfo(running, kDlt645ModuleName);
    if (!runningDlt645) {
      LOG_INFO("DLT645 未运行，开始启动");
      if (!startModule(moduleStub.get(), *dlt645Info)) {
        LOG_ERROR("启动模块 {} 失败", kDlt645ModuleName);
        return;
      }
      runningDlt645 = waitForModule(moduleStub.get(), kDlt645ModuleName, kModuleStartTimeout);
      if (!runningDlt645) {
        LOG_ERROR("等待 DLT645 启动超时");
        return;
      }
      LOG_INFO("DLT645 已启动");
    } else {
      LOG_INFO("DLT645 已在运行");
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningAgc;
  if (hasAgc) {
    runningAgc = findRunningInfo(running, kAgcModuleName);
    if (!runningAgc) {
      LOG_INFO("AGC 未运行，开始启动");
      if (!startModule(moduleStub.get(), *agcInfo)) {
        LOG_ERROR("启动模块 {} 失败", kAgcModuleName);
        return;
      }
      runningAgc = waitForModule(moduleStub.get(), kAgcModuleName, kModuleStartTimeout);
      if (!runningAgc) {
        LOG_ERROR("等待 AGC 启动超时");
        return;
      }
      LOG_INFO("AGC 已启动");
    } else {
      LOG_INFO("AGC 已在运行");
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningAvc;
  if (hasAvc) {
    runningAvc = findRunningInfo(running, kAvcModuleName);
    if (!runningAvc) {
      LOG_INFO("AVC 未运行，开始启动");
      if (!startModule(moduleStub.get(), *avcInfo)) {
        LOG_ERROR("启动模块 {} 失败", kAvcModuleName);
        return;
      }
      runningAvc = waitForModule(moduleStub.get(), kAvcModuleName, kModuleStartTimeout);
      if (!runningAvc) {
        LOG_ERROR("等待 AVC 启动超时");
        return;
      }
      LOG_INFO("AVC 已启动");
    } else {
      LOG_INFO("AVC 已在运行");
    }
  }

  std::optional<ModuleManagerProto::ModuleRunningInfo> runningCalc;
  if (hasCalc) {
    runningCalc = findRunningInfo(running, kCalcModuleName);
    if (!runningCalc) {
      LOG_INFO("Calc 未运行，开始启动");
      if (!startModule(moduleStub.get(), *calcInfo)) {
        LOG_ERROR("启动模块 {} 失败", kCalcModuleName);
        return;
      }
      runningCalc = waitForModule(moduleStub.get(), kCalcModuleName, kModuleStartTimeout);
      if (!runningCalc) {
        LOG_ERROR("等待 Calc 启动超时");
        return;
      }
      LOG_INFO("Calc 已启动");
    } else {
      LOG_INFO("Calc 已在运行");
    }
  }
  std::optional<ModuleManagerProto::ModuleRunningInfo> runningControlOrchestrator;
  if (hasControlOrchestrator) {
    runningControlOrchestrator = findRunningInfo(running, "ControlOrchestrator");
    if (!runningControlOrchestrator) {
      LOG_INFO("ControlOrchestrator 未运行，开始启动");
      if (!startModule(moduleStub.get(), *controlOrchestratorInfo)) {
        LOG_ERROR("启动模块 ControlOrchestrator 失败");
        return;
      }
      runningControlOrchestrator = waitForModule(moduleStub.get(), "ControlOrchestrator", kModuleStartTimeout);
      if (!runningControlOrchestrator) {
        LOG_ERROR("等待 ControlOrchestrator 启动超时");
        return;
      }
    }
  }

  if (hasIec104 && runningIec104) {
    auto iecChannel = grpc::CreateChannel(runningIec104->inner_grpc_server(), grpc::InsecureChannelCredentials());
    auto iecStub = IEC104Proto::IEC104Service::NewStub(iecChannel);
    if (!applyIec104Config(iec104Config->iec104(), iecStub.get())) {
      LOG_ERROR("IEC104 配置下发存在错误");
    } else {
      LOG_INFO("IEC104 配置下发完成");
    }
  }

  if (hasModbus && runningModbus) {
    grpc::ChannelArguments arguments;
    arguments.SetMaxReceiveMessageSize(mskdsp::kMaxModbusPointTableMessageBytes);
    arguments.SetMaxSendMessageSize(mskdsp::kMaxModbusPointTableMessageBytes);
    auto modbusChannel = grpc::CreateCustomChannel(runningModbus->inner_grpc_server(), grpc::InsecureChannelCredentials(), arguments);
    auto modbusStub = ModbusRTUProto::ModbusRTUService::NewStub(modbusChannel);
    if (!applyModbusRtuConfig(modbusConfig->modbus_rtu(), modbusStub.get())) {
      LOG_ERROR("ModbusRTU 配置下发存在错误");
    } else {
      LOG_INFO("ModbusRTU 配置下发完成");
    }
  }

  if (hasModbusTcp && runningModbusTcp) {
    grpc::ChannelArguments arguments;
    arguments.SetMaxReceiveMessageSize(mskdsp::kMaxModbusPointTableMessageBytes);
    arguments.SetMaxSendMessageSize(mskdsp::kMaxModbusPointTableMessageBytes);
    auto channel = grpc::CreateCustomChannel(runningModbusTcp->inner_grpc_server(), grpc::InsecureChannelCredentials(), arguments);
    auto stub = ModbusTCPProto::ModbusTCPService::NewStub(channel);
    if (!applyModbusTcpConfig(modbusTcpConfig->modbus_tcp(), stub.get())) {
      LOG_ERROR("ModbusTCP 配置下发存在错误");
    } else {
      LOG_INFO("ModbusTCP 配置下发完成");
    }
  }

  if (hasDlt645 && runningDlt645) {
    auto dltChannel = grpc::CreateChannel(runningDlt645->inner_grpc_server(), grpc::InsecureChannelCredentials());
    auto dltStub = DLT645Proto::DLT645Service::NewStub(dltChannel);
    if (!applyDlt645Config(dlt645Config->dlt645(), dltStub.get())) {
      LOG_ERROR("DLT645 配置下发存在错误");
    } else {
      LOG_INFO("DLT645 配置下发完成");
    }
  }

  if (hasAgc && runningAgc) {
    auto agcChannel = grpc::CreateChannel(runningAgc->inner_grpc_server(), grpc::InsecureChannelCredentials());
    auto agcStub = AGCProto::AGCService::NewStub(agcChannel);
    if (!applyAgcConfig(agcConfig->agc(), agcStub.get())) {
      LOG_ERROR("AGC 配置下发存在错误");
    } else {
      LOG_INFO("AGC 配置下发完成");
    }
  }

  if (hasAvc && runningAvc) {
    auto avcChannel = grpc::CreateChannel(runningAvc->inner_grpc_server(), grpc::InsecureChannelCredentials());
    auto avcStub = AVCProto::AVCService::NewStub(avcChannel);
    if (!applyAvcConfig(avcConfig->avc(), avcStub.get())) {
      LOG_ERROR("AVC 配置下发存在错误");
    } else {
      LOG_INFO("AVC 配置下发完成");
    }
  }

  if (hasCalc && runningCalc) {
    auto calcChannel = grpc::CreateChannel(runningCalc->inner_grpc_server(), grpc::InsecureChannelCredentials());
    auto calcStub = CalcProto::CalcService::NewStub(calcChannel);
    if (!applyCalcConfig(calcConfig->calc(), calcStub.get())) {
      LOG_ERROR("Calc 配置下发存在错误");
    } else {
      LOG_INFO("Calc 配置下发完成");
    }
  }
  if (hasControlOrchestrator && runningControlOrchestrator) {
    auto channel = grpc::CreateChannel(runningControlOrchestrator->inner_grpc_server(), grpc::InsecureChannelCredentials());
    auto stub = ControlOrchestratorProto::ControlOrchestratorService::NewStub(channel);
    if (!applyControlOrchestratorConfig(controlOrchestratorConfig->control_orchestrator(), stub.get())) {
      LOG_ERROR("ControlOrchestrator 配置下发存在错误");
    } else {
      LOG_INFO("ControlOrchestrator 配置下发完成");
    }
  }

  if (hasDataCenter && runningDataCenter && dataCenterChannel) {
    auto dataCenterStub = DataCenterProto::DataCenterService::NewStub(dataCenterChannel);
    if (!ApplyDataCenterConfig(*dataCenterConfig, dataCenterStub.get())) {
      LOG_ERROR("DataCenter 配置下发存在错误");
    } else {
      LOG_INFO("DataCenter 配置下发完成");
    }
  }
}
}  // namespace ConfigPusher

extern "C" BOOST_SYMBOL_EXPORT ModuleInterface::ModuleInterface *create() {
  return new ConfigPusher::ConfigPusher();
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
