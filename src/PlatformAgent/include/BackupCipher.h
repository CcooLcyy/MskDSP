#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

#include "ConfigSnapshotStore.h"
#include "platform/v1/backup.grpc.pb.h"

namespace mskdsp::backup {
namespace rpc = ::mskdsp::platform::remote::v1;
inline constexpr std::size_t kFrameBytes = 256 * 1024;
inline constexpr std::size_t kMaxSnapshotBytes = 64 * 1024 * 1024;
inline constexpr std::size_t kHeaderBytes = 4096;
struct BackupIdentity {
  std::string device_id;
  std::string token;
  bool online{};
};
using FrameSink = std::function<bool(const rpc::BackupFrame &)>;
using FrameSource = std::function<bool(rpc::BackupFrame *)>;

// 密钥仅由下位机和平台各自派生。上位机只转发原始头、分块密文和恢复许可。
grpc::Status BackupDigest(std::string_view payload, std::string *digest);
grpc::Status RandomChallenge(std::string *challenge);
grpc::Status WriteEncrypted(const BackupIdentity &id, const Snapshot &snapshot,
                            rpc::BackupHeader header, const FrameSink &send);
grpc::Status ReadRestore(const BackupIdentity &id, const FrameSource &read,
                         rpc::BackupHeader *header, std::string *payload);
grpc::Status PermitMac(const BackupIdentity &id, std::string_view confirmation, std::string *mac);
grpc::Status VerifyPermit(const BackupIdentity &id, const rpc::RestorePermit &permit,
                          rpc::RestoreConfirmation *confirmation);
}  // namespace mskdsp::backup
