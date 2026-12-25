#pragma once

#include <grpcpp/support/status.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace mskdsp::backup {
struct Snapshot {
  std::string payload;
  std::string sha256;
  uint32_t section_count{};
  uint32_t schema_version{1};
  std::string address_state;
  std::string device_state;
  // 仅供当前设备状态响应使用，不参与编码、上传、摘要或恢复。
  std::string device_reason;
};

struct RestorePlan {
  std::string current_sha256;
  std::vector<std::string> changes;
  bool network_changed{};
  uint32_t schema_version{};
  std::string address_state;
  std::string device_state;
};

class SnapshotStore {
public:
  explicit SnapshotStore(std::filesystem::path dir = "./conf");
  // 运行中每次从磁盘读取时都核对本次连接身份。新进程恢复则以任务中保存的绑定为准。
  SnapshotStore ForDevice(const std::string &id, const std::string &token) const;
  grpc::Status Capture(Snapshot *out) const;
  grpc::Status Preview(std::string_view payload, RestorePlan *out) const;
  grpc::Status StageRestore(std::string_view payload, std::string_view expected_current_sha256,
                            bool include_network, std::string_view request_id, bool *published = nullptr) const;
  // 仅在新进程启动业务模块和平台接入前执行，失败时不得继续加载部分恢复的配置。
  grpc::Status RecoverPending() const;
  grpc::Status RestoreResult(std::string_view request_id, std::string *state, std::string *message) const;

private:
  void CheckBinding(std::string_view identity) const;
  std::filesystem::path dir_;
  std::string binding_;
};
}  // namespace mskdsp::backup
