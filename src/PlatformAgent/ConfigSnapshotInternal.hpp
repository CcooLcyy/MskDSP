#pragma once

#include <google/protobuf/message.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "ConfigSnapshot.pb.h"
#include "ConfigSnapshotStore.h"

namespace mskdsp::backup::detail {
namespace fs = std::filesystem;
using Code = grpc::StatusCode;
using Image = wire::Image;
using Part = wire::Part;
constexpr size_t kMaximumPayload = 64u * 1024u * 1024u;
constexpr size_t kMaximumLocal = kMaximumPayload * 2;
constexpr char kPrivateDirectory[] = ".snapshot-restore";
constexpr char kStartupFile[] = "module_manager.jsonc";
constexpr char kPending[] = "pending";
constexpr char kUndo[] = "undo";

// 版本 1 的固定顺序，同时约束分区编号、允许的 SQLite 键和 protobuf 类型。
enum Slot {
  State, IecLinks, IecPoints, RtuLinks, RtuPoints, RtuMqtt, TcpLinks, TcpPoints,
  DltLinks, DltPoints, DltMqtt, Agc, Profiles, Avc, Calc, Sequences, Dialer, Modules,
  Access, Boot, Count
};
struct DbKey {
  const char *module;
  const char *key;
  const char *type;
};
inline constexpr std::array<DbKey, Access> kKeys{{
    {"DataCenter", "state", "DataCenterProto.DataCenterState"},
    {"IEC104", "links", "IEC104Proto.LinksConfig"},
    {"IEC104", "point_tables", "IEC104Proto.PointTablesConfig"},
    {"ModbusRTU", "links", "ModbusRTUProto.LinksConfig"},
    {"ModbusRTU", "point_tables", "ModbusRTUProto.PointTablesConfig"},
    {"ModbusRTU", "mqtt", "ModbusRTUProto.MqttConfig"},
    {"ModbusTCP", "links", "ModbusTCPProto.LinksConfig"},
    {"ModbusTCP", "point_tables", "ModbusTCPProto.PointTablesConfig"},
    {"DLT645", "links", "DLT645Proto.LinksConfig"},
    {"DLT645", "point_tables", "DLT645Proto.PointTablesConfig"},
    {"DLT645", "mqtt", "DLT645Proto.MqttConfig"},
    {"AGC", "groups", "AGCProto.GroupsConfig"},
    {"AGC", "control_profiles", "AGCProto.ControlProfilesConfig"},
    {"AVC", "groups", "AVCProto.GroupsConfig"},
    {"Calc", "groups", "CalcProto.GroupsConfig"},
    {"ControlOrchestrator", "sequences", "ControlOrchestratorProto.SequencesConfig"},
    {"CellularDialer", "dialer", "CellularDialerProto.DialerConfig"},
    {"ModuleManager", "module_start_config", "ModuleManagerProto.ModuleInfos"},
}};

inline void Require(bool condition, std::string_view message, Code code = Code::INVALID_ARGUMENT) {
  if (!condition) throw grpc::Status(code, std::string(message));
}
inline bool Equal(const Part &lhs, const Part &rhs) {
  return lhs.has_value() == rhs.has_value() && lhs.value() == rhs.value();
}
inline Image Blank() {
  Image image;
  image.set_version(1);
  for (int slot = 0; slot < Count; ++slot) image.add_parts()->set_id(slot + 1);
  return image;
}
inline void CheckLayout(const Image &image) {
  Require((image.version() == 1 || image.version() == 2) && image.parts_size() == Count,
          "不支持的快照版本或配置项不完整");
  for (int slot = 0; slot < Count; ++slot)
    Require(image.parts(slot).id() == static_cast<uint32_t>(slot + 1), "快照含有重复、未知或顺序错误的分区");
}
template <class T>
T Parse(std::string_view bytes) {
  T data;
  Require(bytes.size() <= kMaximumLocal + 4096 && data.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())),
          "配置二进制内容无法解析");
  const auto originalSize = data.ByteSizeLong();
  data.DiscardUnknownFields();
  Require(originalSize == data.ByteSizeLong(), "配置包含当前版本无法识别的字段，已拒绝不完整恢复");
  return data;
}
struct Local {
  Image raw;
  std::string identity;
};

std::string Digest(std::string_view bytes);
inline std::string IdentityDigest(const std::string &id, const std::string &token) {
  return Digest(id + '\0' + token);
}
std::string ReadIdentity(const fs::path &dir);
std::string Encode(const google::protobuf::Message &message);
Local ReadConfiguration(const fs::path &dir);
void ApplyConfiguration(const fs::path &dir, Local next, RestoreScope scope, const wire::Undo *undo = nullptr);
wire::Undo PersistUndo(const fs::path &dir, std::string_view id, Local before, RestoreScope scope = {},
                       const Local *next = nullptr);
void EnsurePrivateDirectory(const fs::path &dir);
std::optional<std::string> ReadRecord(const fs::path &dir, const std::string &name);
void WriteRecord(const fs::path &dir, const std::string &name, const google::protobuf::Message &data,
                 bool *published = nullptr);
void RemoveRecord(const fs::path &dir, const std::string &name);

bool Included(std::string_view name);
inline bool SelectRoute(RestoreScope scope, std::string_view from, std::string_view to) {
  return scope.routes() && Included(from) && Included(to) &&
         (!scope.relatedRoutes() || scope.selects(from) || scope.selects(to));
}
bool KeepLocalModule(std::string_view name, bool includeNetwork);
void ProjectStartup(Part *startup);
void MergeStartup(const Image &incoming, const Image &current, bool includeNetwork, Image *next);
void MergeDialerEntries(const Image &incoming, const Image &current, Image *next);
void DescribeDispatch(const Image &incoming, const Image &current, RestorePlan *plan);
bool SameBusinessEntries(const Image &incoming, const Image &current, int slot);
void MergeSelectedStartup(const Image &incoming, const Image &current, Image *next, RestoreScope scope);
void ValidateSelectedReferences(const Image &before, const Image &merged, RestoreScope scope);
void DescribeSelectedCenter(const Part &before, const Part &after, RestorePlan *plan);
bool SameBusinessPart(int slot, const Part &a, const Part &b);
struct Vertical {
  std::string encoded;
  std::string addresses;
  std::string device;
  std::string reason;
  uint32_t sections{};
};
constexpr size_t kMaximumVertical = 32u * 1024u * 1024u;
std::optional<std::string> ReadVerticalFile(const fs::path &dir, std::string *reason);
Vertical DecodeVertical(std::string_view bytes);
Image CaptureImage(const fs::path &dir, const Image &raw, Snapshot *metadata = nullptr);
Image Project(const Image &raw, bool legacy = false);
Image Decode(std::string_view payload, RestoreScope scope);
Image Merge(const Image &incoming, const Image &current, const Image &raw, RestoreScope scope);
void ValidateAccess(const wire::Access &access);
}  // namespace mskdsp::backup::detail
