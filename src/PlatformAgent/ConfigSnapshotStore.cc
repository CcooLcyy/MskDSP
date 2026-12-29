#include "ConfigSnapshotInternal.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <mutex>

#include "BackupInternal.h"
#include "Logger.h"

namespace mskdsp::backup {
using namespace detail;
namespace {
constexpr std::array<const char *, Count> kLabels{{
    "数据中心连接、标签及路由", "IEC104 链路", "IEC104 点表", "Modbus RTU 链路", "Modbus RTU 点表",
    "Modbus RTU 的 MQTT 接入", "Modbus TCP 链路", "Modbus TCP 点表", "DLT645 链路", "DLT645 点表",
    "DLT645 的 MQTT 接入", "AGC 控制组", "AGC 固定控制参数", "AVC 控制组", "计算分组", "命令编排",
    "蜂窝拨号", "上位机记忆的模块列表", "平台接入、SSH 和普通外网", "模块自启列表"}};

// 同一进程的后台备份、平台请求和上位机请求互斥，跨进程只锁本地配置目录，不跨重启持锁。
std::mutex storeMutex;
struct Exclusive {
  int fd;
  explicit Exclusive(const fs::path &dir) : fd(::open(dir.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW)) {
    if (fd < 0 && errno == ENOENT) return;
    if (fd < 0 || ::flock(fd, LOCK_EX | LOCK_NB) != 0) {
      const auto error = errno;
      LOG_WARNING("设备配置目录打开或加锁失败，阶段={}，系统错误码={}", fd < 0 ? "打开目录" : "目录锁", error);
      if (fd >= 0) ::close(fd);
      throw grpc::Status(Code::UNAVAILABLE, "配置目录暂时不可用，请稍后重试");
    }
  }
  ~Exclusive() { if (fd >= 0) ::close(fd); }
};

template <class Fn>
grpc::Status Guard(Fn &&fn) {
  std::lock_guard lock(storeMutex);
  try {
    fn();
    return grpc::Status::OK;
  } catch (const grpc::Status &error) {
    return error;
  } catch (...) {
    return {Code::INTERNAL, "设备配置快照处理失败，请检查本地配置与存储空间"};
  }
}

void CheckId(std::string_view id) {
  Require(!id.empty() && id.size() <= 128 &&
              std::all_of(id.begin(), id.end(), [](unsigned char ch) { return ch >= 33 && ch <= 126; }),
          "恢复请求标识无效");
}

std::string ResultName(std::string_view id) { return Digest(id) + ".result"; }

RestoreScope PendingScope(const wire::Pending &task) {
  if (!task.has_scope_mask()) return RestoreScope::Legacy(task.include_network());
  const auto scope = RestoreScope::Selected(task.scope_mask());
  Require(scope.valid() && !scope.verticalOnly() && !task.include_network(),
          "待执行任务的恢复范围无效或与旧设置冲突", Code::DATA_LOSS);
  return scope;
}

RestoreScope UndoScope(const wire::Undo &undo) {
  // 旧回退记录只有完整原配置，无法推断原调度专网选项，沿用旧回退行为。
  if (!undo.has_scope_mask()) {
    Require(!undo.written_sha256_size(), "分项回退记录缺少恢复范围", Code::DATA_LOSS);
    return RestoreScope::Legacy(true);
  }
  const auto scope = RestoreScope::Selected(undo.scope_mask());
  Require(scope.valid() && !scope.verticalOnly(), "回退记录的恢复范围无效", Code::DATA_LOSS);
  Require(undo.written_sha256_size() == (scope.detailed() ? Count : 0), "回退记录与恢复范围不一致", Code::DATA_LOSS);
  return scope;
}

std::optional<wire::Result> LoadResult(const fs::path &dir, std::string_view id) {
  const auto record = ReadRecord(dir, ResultName(id));
  if (!record) return std::nullopt;
  auto result = Parse<wire::Result>(*record);
  Require(result.request_id() == id, "本机恢复结果标识不一致", Code::DATA_LOSS);
  Require((!result.scope_mask() || RestoreScope::Selected(result.scope_mask()).valid()) &&
              (result.state() != "authorized" || result.scope_mask() == RestoreScope::kVertical),
          "本机恢复结果的范围无效", Code::DATA_LOSS);
  return result;
}

void SaveResult(const fs::path &dir, std::string_view id, uint32_t mask, const char *state, const char *message,
                bool *published = nullptr) {
  wire::Result result;
  result.set_request_id(std::string(id));
  result.set_scope_mask(mask);
  result.set_state(state);
  result.set_message(message);
  WriteRecord(dir, ResultName(id), result, published);
  LOG_INFO("设备配置恢复状态已保存，请求={}，范围={}，状态={}", RequestTag(id), mask, state);
}

// 结果先于清理持久化。即使清理中断，下次也以已确认的终态为准，绝不重放。
void Cleanup(const fs::path &dir) {
  try {
    RemoveRecord(dir, kUndo);
    RemoveRecord(dir, kPending);
  } catch (...) {
    LOG_WARNING("配置恢复已结束，暂存记录未完全清理，下次进程启动时继续清理");
  }
}

bool Completed(const fs::path &dir, std::string_view id) {
  const auto result = LoadResult(dir, id);
  return result && (result->state() == "applied" || result->state() == "rolled_back" || result->state() == "failed");
}

void Rollback(const fs::path &dir, const wire::Undo &undo) {
  try {
    CheckId(undo.request_id());
    LOG_WARNING("设备开始回滚并核对原有持久配置，请求={}", RequestTag(undo.request_id()));
    ApplyConfiguration(dir, Local{undo.original(), undo.identity_digest()}, UndoScope(undo), &undo);
    SaveResult(dir, undo.request_id(), undo.scope_mask(), "rolled_back", "恢复中断或回读异常，已回滚并核对原有持久配置。");
    Cleanup(dir);
  } catch (...) {
    LOG_ERROR("配置恢复回滚未确认，保留本机回退记录并阻止业务模块启动，请求={}", RequestTag(undo.request_id()));
    try {
      SaveResult(dir, undo.request_id(), undo.scope_mask(), "rollback_failed", "回滚未完成，已保留原配置，需检查本机配置目录后重试。");
    } catch (...) {
      LOG_ERROR("无法保存回滚失败状态，保留原始回退记录");
    }
    throw grpc::Status(Code::DATA_LOSS, "原配置回滚失败，不能启动业务模块");
  }
}

void Reject(const fs::path &dir, const wire::Pending &task, const char *message) {
  // 尚未写入任何配置，拒绝暂存请求不影响原业务。若磁盘本身不可用也不能重放无效包。
  const auto &id = task.request_id();
  try {
    if (!id.empty()) {
      const auto mask = RestoreScope::Selected(task.scope_mask()).valid() ? task.scope_mask() : 0u;
      SaveResult(dir, id, mask, "failed", message);
    }
  } catch (...) {
    LOG_ERROR("暂存恢复请求已拒绝，无法写入结果");
  }
  Cleanup(dir);
  LOG_WARNING("未应用暂存的配置恢复请求，请求={}，原因={}", RequestTag(id), message);
}

void Recover(const fs::path &dir) {
  // 只要存在未提交的回退记录就优先还原，不能因另一个暂存文件损坏而越过回滚。
  std::optional<wire::Undo> unfinished;
  try {
    if (const auto bytes = ReadRecord(dir, kUndo)) {
      unfinished = Parse<wire::Undo>(*bytes);
      CheckId(unfinished->request_id());
      (void)UndoScope(*unfinished);
      CheckLayout(unfinished->original());
    }
  } catch (...) {
    LOG_ERROR("配置回退记录不可用，无法确认现场配置完整性");
    try {
      if (const auto pending = ReadRecord(dir, kPending)) {
        const auto task = Parse<wire::Pending>(*pending);
        const auto &id = task.request_id();
        CheckId(id);
        if (Completed(dir, id)) {
          Cleanup(dir);
          return;
        }
        SaveResult(dir, id, task.scope_mask(), "rollback_failed", "本机回退记录损坏，无法确认恢复结果，请检查设备配置目录。");
      }
    } catch (...) {
      LOG_ERROR("无法持久化回退记录损坏状态");
    }
    throw grpc::Status(Code::DATA_LOSS, "无法校验本机回退记录，不能启动业务模块");
  }
  if (unfinished) {
    if (Completed(dir, unfinished->request_id())) Cleanup(dir);
    else Rollback(dir, *unfinished);
    return;
  }
  wire::Pending task;
  RestoreScope scope;
  Local before, next;
  std::string expected;
  bool lostUndo = false;
  try {
    const auto bytes = ReadRecord(dir, kPending);
    if (!bytes) return;
    task = Parse<wire::Pending>(*bytes);
    CheckId(task.request_id());
    LOG_INFO("新进程开始复核已暂存的恢复任务，请求={}，范围={}", RequestTag(task.request_id()), task.scope_mask());
    if (const auto result = LoadResult(dir, task.request_id())) {
      // 回退失败后的残留任务不能当成全新的请求，否则可能带着部分配置继续运行。
      lostUndo = result->state() == "rollback_failed";
      if (lostUndo) {
        LOG_ERROR("设备配置回滚尚未确认，但找不到原始回退记录，不能启动业务模块");
        throw grpc::Status(Code::DATA_LOSS, "原始回退记录丢失，无法确认恢复结果");
      }
      Cleanup(dir);
      return;
    }
    scope = PendingScope(task);
    before = ReadConfiguration(dir);
    if (before.identity.empty() || before.identity != task.identity_digest()) {
      Reject(dir, task, "设备接入身份已变化，本次恢复未执行。");
      return;
    }
    const auto current = CaptureImage(dir, before.raw);
    if (Digest(Encode(current)) != task.expected_digest()) {
      Reject(dir, task, "目标配置已变化，本次恢复未执行，请重新预演。");
      return;
    }
    next.identity = before.identity;
    next.raw = Merge(Decode(task.payload(), scope), current, before.raw, scope);
    expected = Digest(Encode(Project(next.raw)));
    unfinished = PersistUndo(dir, task.request_id(), std::move(before), scope, &next);
    LOG_INFO("已保存恢复前原始配置，准备写入配置，请求={}", RequestTag(task.request_id()));
  } catch (...) {
    if (lostUndo) throw;
    Reject(dir, task, "暂存内容、目标配置或本机回退记录校验失败，本次恢复未执行。");
    return;
  }
  try {
    ApplyConfiguration(dir, std::move(next), scope);
    const auto readback = ReadConfiguration(dir);
    Require(readback.identity == unfinished->identity_digest() && Digest(Encode(Project(readback.raw))) == expected,
            "恢复后的快照摘要与预期不同", Code::DATA_LOSS);
  } catch (...) {
    LOG_WARNING("配置写入或回读校验未完成，开始恢复原有持久配置，请求={}", RequestTag(task.request_id()));
    Rollback(dir, *unfinished);
    return;
  }
  // 结果文件替换后，目录同步仍有可能失败。此时不能一边留下成功结果一边回滚。
  // 保留 undo 并停止启动，下次由持久化的结果记录决定完成或回退。
  LOG_INFO("恢复配置已落盘，回读身份和配置摘要一致，请求={}", RequestTag(task.request_id()));
  SaveResult(dir, task.request_id(), task.scope_mask(), "applied", "所选下位机配置已落盘并回读一致，请核对业务运行和网络状态。");
  Cleanup(dir);
}
}  // namespace

SnapshotStore::SnapshotStore(std::filesystem::path dir) : dir_(std::move(dir)) {}

SnapshotStore SnapshotStore::ForDevice(const std::string &id, const std::string &token) const {
  SnapshotStore bound(dir_);
  bound.binding_ = IdentityDigest(id, token);
  return bound;
}

void SnapshotStore::CheckBinding(std::string_view identity) const {
  Require(binding_.empty() || binding_ == identity, "设备接入文件与当前连接身份不一致", Code::ABORTED);
}

grpc::Status SnapshotStore::Capture(Snapshot *out) const {
  if (!out) return {grpc::StatusCode::INVALID_ARGUMENT, "未提供快照输出参数"};
  *out = {};
  return Guard([&] {
    Exclusive lock(dir_);
    const auto local = ReadConfiguration(dir_);
    CheckBinding(local.identity);
    Snapshot data;
    const auto image = CaptureImage(dir_, local.raw, &data);
    data.payload = Encode(image);
    data.sha256 = Digest(data.payload);
    for (const auto &part : image.parts()) data.section_count += part.has_value();
    LOG_DEBUG("设备配置快照已生成，配置项={}，字节数={}", data.section_count, data.payload.size());
    *out = std::move(data);
  });
}

grpc::Status SnapshotStore::Preview(std::string_view payload, RestorePlan *out, RestoreScope scope) const {
  if (!out) return {grpc::StatusCode::INVALID_ARGUMENT, "未提供恢复预演输出参数"};
  *out = {};
  return Guard([&] {
    Exclusive lock(dir_);
    const auto incoming = Decode(payload, scope);
    const auto local = ReadConfiguration(dir_);
    CheckBinding(local.identity);
    const auto current = CaptureImage(dir_, local.raw);
    RestorePlan plan;
    plan.accepted_scope_mask = scope.mask.value_or(0);
    plan.schema_version = incoming.version();
    if (incoming.version() == 2) {
      const auto external = DecodeVertical(incoming.vertical_json());
      plan.address_state = external.addresses;
      plan.device_state = external.device;
    }
    plan.current_sha256 = Digest(Encode(current));
    if (!scope.mask || scope.dispatch()) {
      DescribeDispatch(incoming, current, &plan);
      // 旧预演未选择专网，仅提示可能的网络影响。
      if (!scope.mask) plan.dispatch_changes.clear();
    }
    if (!scope.verticalOnly()) {
      const auto selected = Project(Merge(incoming, current, local.raw, scope));
      if (scope.business()) {
        for (int slot = 0; slot < Count; ++slot) {
          if (slot == Access || slot == Dialer) continue;
          const auto &from = current.parts(slot);
          const auto &to = selected.parts(slot);
          if (Equal(from, to)) continue;
          if (scope.detailed()) {
            if (slot == State) {
              DescribeSelectedCenter(from, to, &plan);
              continue;
            }
            if (slot == Boot || slot == Modules) {
              if (!scope.startup()) continue;
            } else if (!scope.selects(kKeys[slot].module) || SameBusinessPart(slot, from, to)) {
              continue;
            }
          }
          if ((slot == Boot || slot == Modules) && SameBusinessEntries(selected, current, slot)) continue;
          const char *action = !to.has_value() ? "移除" : (!from.has_value() ? "新增" : "更新");
          plan.changes.emplace_back(std::string(action) + kLabels[slot]);
        }
      }
    }
    LOG_INFO("设备配置恢复预演完成，范围={}，业务变化={}，专网变化={}，涉及网络={}",
             plan.accepted_scope_mask, plan.changes.size(), plan.dispatch_changes.size(), plan.network_changed);
    *out = std::move(plan);
  });
}

grpc::Status SnapshotStore::StageRestore(std::string_view payload, std::string_view expected_current_sha256,
                                         RestoreScope scope, std::string_view request_id, bool *published) const {
  if (published) *published = false;
  return Guard([&] {
    CheckId(request_id);
    Require(scope.valid(), "恢复范围为空、包含未知项或与旧设置冲突");
    Exclusive lock(dir_);
    Require(!LoadResult(dir_, request_id), "该恢复请求已有结果，请按原标识查询", Code::ALREADY_EXISTS);
    Require(!ReadRecord(dir_, kUndo), "尚有配置恢复事务等待回滚", Code::FAILED_PRECONDITION);
    const auto local = ReadConfiguration(dir_);
    CheckBinding(local.identity);
    Require(!local.identity.empty(), "目标机未保存平台设备身份，不能暂存恢复请求", Code::FAILED_PRECONDITION);
    if (const auto bytes = ReadRecord(dir_, kPending)) {
      const auto other = Parse<wire::Pending>(*bytes);
      const auto existing = PendingScope(other);
      Require(!scope.verticalOnly() && existing.mask == scope.mask && existing.dispatch() == scope.dispatch() &&
                  other.request_id() == request_id && other.payload() == payload && other.identity_digest() == local.identity &&
                  other.expected_digest() == expected_current_sha256,
              "已存在其他待执行的配置恢复请求", Code::ALREADY_EXISTS);
      if (published) *published = true;
      return;
    }
    const auto current = CaptureImage(dir_, local.raw);
    Require(expected_current_sha256 == Digest(Encode(current)), "目标配置与预演时不同，请重新预演", Code::ABORTED);
    const auto incoming = Decode(payload, scope);
    if (scope.verticalOnly()) {
      // 仅消费装置授权。写回和装置回读由上位机处理，绝不发布下位机待执行任务。
      SaveResult(dir_, request_id, RestoreScope::kVertical, "authorized",
                 "已确认纵密授权，下位机配置未改动，装置写入结果请单独核对。", published);
      return;
    }
    (void)Project(Merge(incoming, current, local.raw, scope));
    wire::Pending task;
    task.set_request_id(std::string(request_id));
    task.set_identity_digest(local.identity);
    task.set_expected_digest(std::string(expected_current_sha256));
    if (scope.mask) task.set_scope_mask(*scope.mask);
    else task.set_include_network(scope.dispatch());
    task.set_payload(payload.data(), payload.size());
    WriteRecord(dir_, kPending, task, published);
    LOG_INFO("已暂存配置恢复请求，等待新进程复核，请求={}，范围={}，业务={}，调度专网={}",
             RequestTag(request_id), task.scope_mask(), scope.business(), scope.dispatch());
  });
}

grpc::Status SnapshotStore::RecoverPending() const {
  return Guard([&] {
    Exclusive lock(dir_);
    Recover(dir_);
  });
}

grpc::Status SnapshotStore::RestoreResult(std::string_view request_id, std::string *state, std::string *message,
                                          uint32_t *scope_mask) const {
  if (!state || !message) return {grpc::StatusCode::INVALID_ARGUMENT, "未提供恢复状态输出参数"};
  state->clear();
  message->clear();
  if (scope_mask) *scope_mask = 0;
  return Guard([&] {
    CheckId(request_id);
    Exclusive lock(dir_);
    if (!binding_.empty()) CheckBinding(ReadIdentity(dir_));
    if (const auto result = LoadResult(dir_, request_id)) {
      *state = result->state();
      *message = result->message();
      if (scope_mask) *scope_mask = result->scope_mask();
      return;
    }
    if (const auto bytes = ReadRecord(dir_, kPending)) {
      const auto task = Parse<wire::Pending>(*bytes);
      if (task.request_id() == request_id) {
        const auto scope = PendingScope(task);
        *state = "pending";
        *message = "恢复请求已暂存，等待新进程处理。";
        if (scope_mask) *scope_mask = scope.mask.value_or(0);
        return;
      }
    }
    throw grpc::Status(Code::NOT_FOUND, "没有找到指定的配置恢复请求");
  });
}
}  // namespace mskdsp::backup
