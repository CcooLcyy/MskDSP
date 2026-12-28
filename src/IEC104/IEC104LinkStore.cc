#include "IEC104LinkStore.h"

#include <string>
#include <unordered_set>
#include <utility>

#include "IEC104LinkManager.h"
#include "Logger.h"
#include "mskdsp/detail/ProtoSqliteStore.hpp"

namespace IEC104 {
namespace {
void logConfigStoreTrace(const std::string& message) {
  LOG_INFO("{}", message);
}
}  // namespace

IEC104LinkStore::IEC104LinkStore(std::filesystem::path configDbPath) :
  configDbPath_(std::move(configDbPath)) {}

grpc::Status IEC104LinkStore::Save(const IEC104Proto::LinksConfig& config) {
  mskdsp::detail::ProtoSqliteStore<IEC104Proto::LinksConfig> store(
      configDbPath_, "IEC104", "links", "IEC104Proto.LinksConfig", ValidateLinksConfig, logConfigStoreTrace);
  return store.Save(config);
}

grpc::Status IEC104LinkStore::Load(IEC104Proto::LinksConfig* out) {
  mskdsp::detail::ProtoSqliteStore<IEC104Proto::LinksConfig> store(
      configDbPath_, "IEC104", "links", "IEC104Proto.LinksConfig", ValidateLinksConfig, logConfigStoreTrace);
  return store.Load(out);
}

grpc::Status IEC104LinkStore::UpdateCommunicationMode(const IEC104Proto::SetCommunicationModeRequest& request) {
  IEC104Proto::LinksConfig stored;
  auto status = Load(&stored);
  if (!status.ok()) {
    return status;
  }
  // DataCenter 暂不可用的连接仍留在配置库中，不能用内存中的部分链路覆盖它们。
  for (auto& link : *stored.mutable_links()) {
    if (link.config().conn_name() != request.conn_name()) {
      continue;
    }
    if (link.pending_delete() || link.conn_id() != request.conn_id() ||
        link.config().communication_mode() != request.expected_configured_mode()) {
      break;
    }
    if (link.config().has_communication_mode() && link.config().communication_mode() == request.mode()) {
      return grpc::Status::OK;
    }
    link.mutable_config()->set_communication_mode(request.mode());
    return Save(stored);
  }
  return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "配置库中的链路或通信模式已变化，请刷新后重试");
}

std::filesystem::path IEC104LinkStore::databasePath() const {
  return configDbPath_;
}

grpc::Status IEC104LinkStore::ValidateLinksConfig(const IEC104Proto::LinksConfig& config) {
  std::unordered_set<std::string> connNames;
  for (const auto& link : config.links()) {
    if (link.conn_id() == 0) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "links 包含 conn_id=0");
    }
    auto status = LinkManager::validateLinkConfig(link.config());
    if (!status.ok()) {
      return status;
    }
    auto [_, inserted] = connNames.emplace(link.config().conn_name());
    if (!inserted) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "links 包含重复的 conn_name");
    }
  }
  return grpc::Status::OK;
}

}  // namespace IEC104
