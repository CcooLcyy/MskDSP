#pragma once

#include <grpcpp/support/status.h>

#include <cstdint>
#include <filesystem>
#include <optional>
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

// 缺省仅供旧协议使用。显式 0 是空选择，不能转为旧版“必选业务”。
struct RestoreScope {
  static constexpr uint32_t kBusiness = 1;
  static constexpr uint32_t kDispatch = 2;
  static constexpr uint32_t kVertical = 4;
  std::optional<uint32_t> mask;
  bool legacy_dispatch{};

  static RestoreScope Selected(uint32_t value) { return {value, false}; }
  static RestoreScope Legacy(bool dispatch = false) { return {std::nullopt, dispatch}; }
  bool valid() const { return !mask || (!legacy_dispatch && *mask > 0 && *mask <= (kBusiness | kDispatch | kVertical)); }
  bool business() const { return !mask || (*mask & kBusiness) != 0; }
  bool dispatch() const { return mask ? (*mask & kDispatch) != 0 : legacy_dispatch; }
  bool vertical() const { return mask && (*mask & kVertical) != 0; }
  bool verticalOnly() const { return mask == kVertical; }
};

struct RestorePlan {
  std::string current_sha256;
  std::vector<std::string> changes;
  std::vector<std::string> dispatch_changes;
  uint32_t accepted_scope_mask{};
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
  grpc::Status Preview(std::string_view payload, RestorePlan *out, RestoreScope scope = {}) const;
  // 仅纵密时只保存授权回执。published 表示回执或任务已替换，不代表目录已同步。
  grpc::Status StageRestore(std::string_view payload, std::string_view expected_current_sha256,
                            RestoreScope scope, std::string_view request_id, bool *published = nullptr) const;
  // 仅在新进程启动业务模块和平台接入前执行，失败时不得继续加载部分恢复的配置。
  grpc::Status RecoverPending() const;
  grpc::Status RestoreResult(std::string_view request_id, std::string *state, std::string *message,
                             uint32_t *scope_mask = nullptr) const;

private:
  void CheckBinding(std::string_view identity) const;
  std::filesystem::path dir_;
  std::string binding_;
};
}  // namespace mskdsp::backup
