#pragma once

#include <filesystem>

#include <grpcpp/support/status.h>

#include "IEC104.pb.h"

namespace IEC104 {
class IEC104LinkStore {
public:
  explicit IEC104LinkStore(std::filesystem::path configDbPath = std::filesystem::path("./conf/config.db"));

  grpc::Status Save(const IEC104Proto::LinksConfig& config);
  grpc::Status Load(IEC104Proto::LinksConfig* out);
  // 由管理器串行调用，只更新已核对身份和原值的链路，保留尚未恢复的其他记录。
  grpc::Status UpdateCommunicationMode(const IEC104Proto::SetCommunicationModeRequest& request);

  std::filesystem::path databasePath() const;

private:
  static grpc::Status ValidateLinksConfig(const IEC104Proto::LinksConfig& config);

  std::filesystem::path configDbPath_;
};
}  // namespace IEC104
