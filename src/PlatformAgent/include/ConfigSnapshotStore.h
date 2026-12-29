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
  static constexpr uint32_t kIec = 8;
  static constexpr uint32_t kRtu = 16;
  static constexpr uint32_t kTcp = 32;
  static constexpr uint32_t kDlt = 64;
  static constexpr uint32_t kAgc = 128;
  static constexpr uint32_t kAvc = 256;
  static constexpr uint32_t kCalc = 512;
  static constexpr uint32_t kSequences = 1024;
  static constexpr uint32_t kRoutes = 2048;
  static constexpr uint32_t kStartup = 4096;
  static constexpr uint32_t kRelatedRoutes = 8192;
  static constexpr uint32_t kModules = kIec | kRtu | kTcp | kDlt | kAgc | kAvc | kCalc | kSequences;
  static constexpr uint32_t kAllParts = kModules | kRoutes;
  static constexpr uint32_t kDomains = kBusiness | kDispatch | kVertical;
  std::optional<uint32_t> mask;
  bool legacy_dispatch{};

  static RestoreScope Selected(uint32_t value) { return {value, false}; }
  static RestoreScope Legacy(bool dispatch = false) { return {std::nullopt, dispatch}; }
  bool detailed() const { return mask && (*mask & ~kDomains); }
  bool valid() const {
    if (!mask) return true;
    if (legacy_dispatch || !*mask || (*mask & ~(kDomains | kAllParts | kStartup | kRelatedRoutes))) return false;
    if (!detailed()) return true;
    return business() && (*mask & kAllParts) &&
           (!relatedRoutes() || (routes() && (*mask & kModules)));
  }
  bool business() const { return !mask || (*mask & kBusiness) != 0; }
  bool dispatch() const { return mask ? (*mask & kDispatch) != 0 : legacy_dispatch; }
  bool vertical() const { return mask && (*mask & kVertical) != 0; }
  bool verticalOnly() const { return mask == kVertical; }
  bool routes() const { return business() && (!detailed() || (*mask & kRoutes)); }
  bool relatedRoutes() const { return mask && (*mask & kRelatedRoutes); }
  bool startup() const { return business() && (!detailed() || (*mask & kStartup)); }
  // 连接目录随实际模块选择，数据路由只选择转发关系，不隐含选择其他模块的连接。
  bool selects(std::string_view module) const {
    if (!detailed()) return business();
    if (module == "IEC104") return *mask & kIec;
    if (module == "ModbusRTU") return *mask & kRtu;
    if (module == "ModbusTCP") return *mask & kTcp;
    if (module == "DLT645") return *mask & kDlt;
    if (module == "AGC") return *mask & kAgc;
    if (module == "AVC") return *mask & kAvc;
    if (module == "Calc") return *mask & kCalc;
    if (module == "ControlOrchestrator") return *mask & kSequences;
    return false;
  }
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
