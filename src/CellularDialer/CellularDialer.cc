#include "CellularDialer.h"

#include <boost/dll.hpp>
#include <limits>
#include <utility>

#include "CellularDialerGrpcService.h"
#include "CellularDialerLibInfo.h"
#include "CellularTransport.hpp"
#include "Logger.h"
#include "ModuleManager.pb.h"
#include "mskdsp/ConfigDatabase.h"

namespace {
namespace Proto = CellularDialerProto;
constexpr char kModuleName[] = "CellularDialer";
constexpr char kConfigKey[] = "dialer";
constexpr char kDefaultApn[] = "cmnet";

const std::string& GetSerializedManifest() {
  static const std::string serialized = [] {
    ModuleManagerProto::ModuleManifest manifest;
    manifest.set_module_name(CellularDialerLibInfo.LIB_NAME);
    auto* version = manifest.mutable_version();
    version->set_major(CellularDialerLibInfo.VERSION_MAJOR);
    version->set_minor(CellularDialerLibInfo.VERSION_MINOR);
    version->set_patch(CellularDialerLibInfo.VERSION_PATCH);
    version->set_version(CellularDialerLibInfo.VERSION);
    return manifest.SerializeAsString();
  }();
  return serialized;
}

Proto::DialerStatus InitialStatus(const Proto::DialerConfig& config) {
  Proto::DialerStatus result;
  result.set_config_revision(config.revision());
  result.set_phase(config.enabled() ? Proto::PHASE_WAITING_DEVICE : Proto::PHASE_DISABLED);
  result.set_detail(config.enabled() ? "等待开始拨号" : "拨号已禁用");
  result.set_peer_status(config.probe_address().empty() ? Proto::PEER_NOT_CONFIGURED : Proto::PEER_NOT_CHECKED);
  return result;
}

bool SameSettings(const Proto::DialerConfig& lhs, const Proto::DialerConfig& rhs) {
  return lhs.apn() == rhs.apn() && lhs.enabled() == rhs.enabled() &&
         lhs.probe_address() == rhs.probe_address() && lhs.probe_port() == rhs.probe_port();
}
}  // namespace

namespace CellularDialer {

CellularDialer::CellularDialer() : service_(std::make_shared<CellularDialerGrpcServiceImpl>(*this)) {
  initLibInfo(CellularDialerLibInfo);
}

CellularDialer::~CellularDialer() {
  shutdownServers();
}

void CellularDialer::LoadConfig() {
  Proto::DialerConfig loaded;
  std::string bytes;
  bool found = false;
  const auto result = mskdsp::ConfigDatabase{}.LoadBlob(kModuleName, kConfigKey, &bytes, &found);
  std::string error;
  if (!result.ok()) {
    error = result.error_message();
  } else if (found) {
    error = loaded.ParseFromString(bytes) ? ValidateConfig(loaded) : "保存的蜂窝配置无法解析";
  } else {
    loaded.set_apn(kDefaultApn);
    LOG_INFO("尚无已保存的蜂窝拨号配置，已预填默认 APN {}", kDefaultApn);
  }

  std::lock_guard lock(mutex_);
  hasSavedConfig_ = found && error.empty();
  if (error.empty()) {
    config_ = std::move(loaded);
    status_ = InitialStatus(config_);
    return;
  }
  status_ = InitialStatus(config_);
  status_.set_phase(Proto::PHASE_ERROR);
  status_.set_detail("载入蜂窝拨号配置失败");
  status_.set_last_error(error);
  LOG_ERROR("蜂窝拨号配置读取失败: {}", error);
}

void CellularDialer::start(std::stop_token stopToken) {
  LoadConfig();
  if (stopToken.stop_requested()) {
    return;
  }
  grpcServerBuilder(service_);
  LOG_INFO("蜂窝拨号模块已启动，配置和状态接口可用");

  AtRecoveryCooldown recoveryCooldown;
  while (!stopToken.stop_requested()) {
    Proto::DialerConfig config;
    std::stop_source session;
    {
      std::unique_lock lock(mutex_);
      if (!wake_.wait(lock, stopToken, [&] { return config_.enabled(); })) {
        break;
      }
      config = config_;
      sessionStop_ = session;
    }
    std::stop_callback stopSession(stopToken, [&] { session.request_stop(); });
    RunSession(config, recoveryCooldown, session.get_token());
  }

  LOG_INFO("蜂窝拨号模块已停止");
}

Proto::DialerConfig CellularDialer::GetConfig() {
  std::lock_guard lock(mutex_);
  return config_;
}

Proto::DialerStatus CellularDialer::GetStatus() {
  std::lock_guard lock(mutex_);
  return status_;
}

grpc::Status CellularDialer::SetConfig(const Proto::SetConfigRequest& request, Proto::DialerConfig* response) {
  if (!request.has_config()) {
    return {grpc::StatusCode::INVALID_ARGUMENT, "缺少蜂窝拨号配置"};
  }
  auto next = request.config();
  const auto validation = ValidateConfig(next);
  if (!validation.empty()) {
    return {grpc::StatusCode::INVALID_ARGUMENT, validation};
  }

  std::stop_source previous(std::nostopstate);
  {
    std::lock_guard lock(mutex_);
    if (request.has_expected_revision() && request.expected_revision() != config_.revision()) {
      return {grpc::StatusCode::ABORTED, "拨号配置已被修改，请重新读取配置"};
    }
    if (hasSavedConfig_ && SameSettings(next, config_)) {
      *response = config_;
      return grpc::Status::OK;
    }
    if (config_.revision() == std::numeric_limits<uint64_t>::max()) {
      return {grpc::StatusCode::RESOURCE_EXHAUSTED, "拨号配置修订号已达到上限"};
    }
    next.set_revision(config_.revision() + 1);
    const auto persisted = mskdsp::ConfigDatabase{}.SaveBlob(
        kModuleName, kConfigKey, next.GetTypeName(), next.SerializeAsString());
    if (!persisted.ok()) {
      LOG_ERROR("蜂窝拨号配置保存失败: {}", persisted.error_message());
      return persisted;
    }
    previous = sessionStop_;
    config_ = std::move(next);
    hasSavedConfig_ = true;
    status_ = InitialStatus(config_);
    *response = config_;
  }

  previous.request_stop();
  wake_.notify_all();
  LOG_INFO("蜂窝拨号配置已保存，修订号={}，启用={}", response->revision(), response->enabled());
  return grpc::Status::OK;
}

void CellularDialer::Publish(const Proto::DialerStatus& status) {
  std::lock_guard lock(mutex_);
  if (config_.enabled() && status.config_revision() == config_.revision()) {
    status_ = status;
  }
}

void CellularDialer::Wait(std::stop_token stopToken, std::chrono::milliseconds duration) {
  std::unique_lock lock(mutex_);
  wake_.wait_for(lock, stopToken, duration, [] { return false; });
}

}  // namespace CellularDialer

extern "C" BOOST_SYMBOL_EXPORT ModuleInterface::ModuleInterface* create() {
  return new CellularDialer::CellularDialer();
}

extern "C" BOOST_SYMBOL_EXPORT bool GetModuleManifestPb(const uint8_t** data, size_t* size) {
  if (data == nullptr || size == nullptr) {
    return false;
  }
  const auto& serialized = GetSerializedManifest();
  *data = reinterpret_cast<const uint8_t*>(serialized.data());
  *size = serialized.size();
  return true;
}
