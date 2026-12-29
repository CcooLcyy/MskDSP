#include "ConfigSnapshotInternal.hpp"

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <format>
#include <memory>
#include <system_error>

#include "OrdinaryNetworkConfig.h"
#include "PlatformAccessStore.h"

namespace mskdsp::backup::detail {
namespace {
namespace pa = mskdsp::platformagent;
struct Fd {
  int value;
  explicit Fd(int fd) : value(fd) {}
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  ~Fd() { if (value >= 0) ::close(value); }
};

void CheckIO(bool success) {
  Require(success, "配置文件读写或同步失败，请检查目录、文件权限及剩余空间", Code::INTERNAL);
}

bool Exists(const fs::path &path, bool directory = false, bool restricted = false) {
  struct stat info {};
  if (::lstat(path.c_str(), &info) < 0) {
    CheckIO(errno == ENOENT);
    return false;
  }
  CheckIO(directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode));
  if (restricted) CheckIO(info.st_uid == ::geteuid() && !(info.st_mode & 0077));
  return true;
}

void EnsureDirectory(const fs::path &path) {
  if (!Exists(path, true, true)) {
    CheckIO(::mkdir(path.c_str(), 0700) == 0 || errno == EEXIST);
    CheckIO(Exists(path, true, true));
    Fd parent(::open(path.parent_path().c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
    CheckIO(parent.value >= 0 && ::fsync(parent.value) == 0);
  }
}

// 只在已经打开的采集文件上读固定枚举。旧程序或不支持扩展属性的文件系统继续返回通用状态。
std::string VerticalReason(int fd) {
  std::array<char, 64> data{};
  const auto size = ::fgetxattr(fd, "user.mskdsp.vertical_reason", data.data(), data.size());
  if (size <= 0) return {};
  const std::string_view value(data.data(), static_cast<size_t>(size));
  for (const char *reason : {"tls_certificate_failed", "tls_handshake_failed", "credentials_rejected",
                             "account_locked", "authentication_uncertain", "license_required", "password_expired"}) {
    if (value == reason) return reason;
  }
  return {};
}

std::optional<std::string> ReadFile(const fs::path &path, size_t limit, bool restricted = false,
                                    std::string *verticalReason = nullptr) {
  if (!Exists(path, false, restricted)) return std::nullopt;
  Fd input(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  struct stat info {};
  CheckIO(input.value >= 0 && ::fstat(input.value, &info) == 0 && S_ISREG(info.st_mode) && info.st_size >= 0);
  if (restricted) CheckIO(info.st_uid == ::geteuid() && !(info.st_mode & 0077));
  Require(static_cast<uint64_t>(info.st_size) <= limit, "配置文件超出大小限制", Code::RESOURCE_EXHAUSTED);
  std::string bytes;
  bytes.reserve(static_cast<size_t>(info.st_size));
  std::array<char, 16384> buffer;
  for (;;) {
    const auto count = ::read(input.value, buffer.data(), buffer.size());
    if (count < 0 && errno == EINTR) continue;
    CheckIO(count >= 0);
    if (!count) break;
    Require(bytes.size() + static_cast<size_t>(count) <= limit, "配置文件超出大小限制", Code::RESOURCE_EXHAUSTED);
    bytes.append(buffer.data(), static_cast<size_t>(count));
  }
  CheckIO(bytes.size() == static_cast<size_t>(info.st_size));
  if (verticalReason) *verticalReason = VerticalReason(input.value);
  return bytes;
}

// 临时文件与目标位于同一目录，替换前先同步正文，替换完成后同步目录项。
void Replace(const fs::path &path, std::optional<std::string_view> content, bool *published = nullptr) {
  const auto parent = path.parent_path();
  const bool existed = Exists(path);
  if (!existed && !content) return;
  Fd directory(::open(parent.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY));
  CheckIO(directory.value >= 0);
  if (!content) {
    CheckIO(::unlinkat(directory.value, path.filename().c_str(), 0) == 0);
  } else {
    Fd output(-1);
    std::string temporary;
    for (int attempt = 0; attempt < 100; ++attempt) {
      static std::atomic_uint64_t sequence{};
      temporary = std::format(".snapshot-{}-{}", ::getpid(), sequence.fetch_add(1));
      output.value = ::openat(directory.value, temporary.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
      if (output.value >= 0 || errno != EEXIST) break;
    }
    CheckIO(output.value >= 0);
    struct Cleanup {
      int directory;
      const std::string &name;
      ~Cleanup() { ::unlinkat(directory, name.c_str(), 0); }
    } cleanup{directory.value, temporary};
    CheckIO(::fchmod(output.value, 0600) == 0);
    while (!content->empty()) {
      const auto written = ::write(output.value, content->data(), content->size());
      if (written < 0 && errno == EINTR) continue;
      CheckIO(written > 0);
      content->remove_prefix(static_cast<size_t>(written));
    }
    CheckIO(::fsync(output.value) == 0);
    CheckIO(::renameat(directory.value, temporary.c_str(), directory.value, path.filename().c_str()) == 0);
    if (published) *published = true;
  }
  CheckIO(::fsync(directory.value) == 0);
}

// 与 ConfigDatabase 现有 config_blobs.checksum 一致，仅用于校验原数据库记录。
std::string RowChecksum(std::string_view data) {
  uint64_t result = 14695981039346656037ull;
  for (unsigned char ch : data) {
    result ^= ch;
    result *= 1099511628211ull;
  }
  return std::format("{:016x}", result);
}

void CheckSql(bool success) {
  Require(success, "快照读写数据库失败，未确认配置更新", Code::INTERNAL);
}
using Db = std::unique_ptr<sqlite3, decltype(&sqlite3_close)>;
using Statement = std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)>;
Db Open(const fs::path &path, bool writable) {
  sqlite3 *raw = nullptr;
  const int flags = writable ? SQLITE_OPEN_READWRITE : SQLITE_OPEN_READONLY;
  const int rc = sqlite3_open_v2(path.c_str(), &raw, flags | SQLITE_OPEN_NOFOLLOW | SQLITE_OPEN_FULLMUTEX, nullptr);
  Db db(raw, sqlite3_close);
  CheckSql(rc == SQLITE_OK && sqlite3_busy_timeout(db.get(), 5000) == SQLITE_OK);
  return db;
}
void Exec(const Db &db, const char *sql) {
  CheckSql(sqlite3_exec(db.get(), sql, nullptr, nullptr, nullptr) == SQLITE_OK);
}
Statement Prepare(const Db &db, const char *sql, const DbKey &key) {
  sqlite3_stmt *raw = nullptr;
  const int rc = sqlite3_prepare_v2(db.get(), sql, -1, &raw, nullptr);
  Statement stmt(raw, sqlite3_finalize);
  CheckSql(rc == SQLITE_OK && sqlite3_bind_text(raw, 1, key.module, -1, SQLITE_STATIC) == SQLITE_OK &&
           sqlite3_bind_text(raw, 2, key.key, -1, SQLITE_STATIC) == SQLITE_OK);
  return stmt;
}
std::string_view Column(sqlite3_stmt *statement, int index) {
  const auto *ptr = static_cast<const char *>(sqlite3_column_blob(statement, index));
  const int length = sqlite3_column_bytes(statement, index);
  CheckSql(length >= 0 && (ptr != nullptr || length == 0));
  return {ptr ? ptr : "", static_cast<size_t>(length)};
}

bool HasRowsTable(const Db &db) {
  sqlite3_stmt *raw = nullptr;
  const int rc = sqlite3_prepare_v2(db.get(),
      "SELECT COUNT(*),COUNT(CASE WHEN name='config_blobs' THEN 1 END) FROM sqlite_master WHERE type='table'",
      -1, &raw, nullptr);
  Statement stmt(raw, sqlite3_finalize);
  CheckSql(rc == SQLITE_OK && sqlite3_step(raw) == SQLITE_ROW);
  const bool exists = sqlite3_column_int(raw, 1) == 1;
  Require(exists || sqlite3_column_int(raw, 0) == 0, "配置数据库结构无法识别，已停止处理", Code::FAILED_PRECONDITION);
  return exists;
}

void ReadRows(const fs::path &path, Image *raw, size_t *remaining) {
  if (!Exists(path)) return;
  auto db = Open(path, false);
  Exec(db, "BEGIN");
  if (!HasRowsTable(db)) {
    Exec(db, "COMMIT");
    return;
  }
  for (int slot = 0; slot < Access; ++slot) {
    const auto &key = kKeys[slot];
    auto statement = Prepare(db, "SELECT proto_type,schema_version,checksum,payload FROM config_blobs "
                                 "WHERE module_name=? AND config_key=?", key);
    const int rc = sqlite3_step(statement.get());
    if (rc == SQLITE_DONE) continue;
    CheckSql(rc == SQLITE_ROW);
    Require(Column(statement.get(), 0) == key.type && sqlite3_column_int64(statement.get(), 1) == 1 &&
                sqlite3_column_type(statement.get(), 3) == SQLITE_BLOB,
            "配置记录的类型或版本不受支持", Code::FAILED_PRECONDITION);
    const auto bytes = Column(statement.get(), 3);
    Require(bytes.size() <= *remaining, "本地配置超过快照处理上限", Code::RESOURCE_EXHAUSTED);
    *remaining -= bytes.size();
    Require(RowChecksum(bytes) == Column(statement.get(), 2), "配置数据库校验失败", Code::DATA_LOSS);
    raw->mutable_parts(slot)->set_value(bytes.data(), bytes.size());
    CheckSql(sqlite3_step(statement.get()) == SQLITE_DONE);
  }
  Exec(db, "COMMIT");
}

// 两个范围共用的模块列表在合并阶段逐项处理。回滚也不覆盖未选范围的独立记录。
bool SelectedRow(int slot, RestoreScope scope) {
  if (slot == Modules || slot == Boot) return scope.startup() || scope.dispatch();
  if (slot == Dialer) return scope.dispatch();
  if (slot == State) return scope.business();
  return scope.selects(kKeys[slot].module);
}

void ReplaceRows(const fs::path &path, const Image &before, const Image &next, RestoreScope scope) {
  bool changed = false;
  for (int slot = 0; slot < Access; ++slot)
    changed |= SelectedRow(slot, scope) && !Equal(before.parts(slot), next.parts(slot));
  if (!changed) return;
  if (!Exists(path)) {
    Fd created(::open(path.c_str(), O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_EXCL, 0600));
    CheckIO(created.value >= 0);
  }
  auto db = Open(path, true);
  Exec(db, "PRAGMA synchronous=FULL");
  Exec(db, "BEGIN IMMEDIATE");
  // 连接析构时 SQLite 自动回滚尚未提交的事务。不得用整库覆盖替代白名单逐项更新。
  if (!HasRowsTable(db)) {
    Exec(db, "CREATE TABLE config_blobs (module_name TEXT NOT NULL,config_key TEXT NOT NULL,"
             "proto_type TEXT NOT NULL,schema_version INTEGER NOT NULL,payload BLOB NOT NULL,checksum TEXT NOT NULL,"
             "updated_at TEXT NOT NULL DEFAULT (datetime('now')),PRIMARY KEY(module_name,config_key))");
    Exec(db, "PRAGMA user_version=1");
  }
  for (int slot = 0; slot < Access; ++slot) {
    const auto &key = kKeys[slot];
    const auto &part = next.parts(slot);
    if (!SelectedRow(slot, scope) || Equal(before.parts(slot), part)) continue;
    if (part.has_value()) {
      auto stmt = Prepare(db, "INSERT INTO config_blobs(module_name,config_key,proto_type,schema_version,payload,checksum)"
                               " VALUES(?,?,?,1,?,?) ON CONFLICT(module_name,config_key) DO UPDATE SET"
                               " proto_type=excluded.proto_type,schema_version=1,payload=excluded.payload,"
                               " checksum=excluded.checksum,updated_at=datetime('now')", key);
      const auto sum = RowChecksum(part.value());
      CheckSql(sqlite3_bind_text(stmt.get(), 3, key.type, -1, SQLITE_STATIC) == SQLITE_OK &&
               sqlite3_bind_blob(stmt.get(), 4, part.value().data(), static_cast<int>(part.value().size()), SQLITE_STATIC) == SQLITE_OK &&
               sqlite3_bind_text(stmt.get(), 5, sum.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK &&
               sqlite3_step(stmt.get()) == SQLITE_DONE);
    } else {
      auto stmt = Prepare(db, "DELETE FROM config_blobs WHERE module_name=? AND config_key=?", key);
      CheckSql(sqlite3_step(stmt.get()) == SQLITE_DONE);
    }
  }
  Exec(db, "COMMIT");
}

std::string Identity(const pa::Config &settings) {
  return settings.deviceId.empty() ? std::string() : IdentityDigest(settings.deviceId, settings.token);
}
pa::PlatformAccessLoad ReadAccess(const fs::path &dir) {
  auto access = pa::PlatformAccessStore(dir / "platform_access.json").Load();
  Require(access.error.empty(), "无法核对本机平台接入配置", Code::FAILED_PRECONDITION);
  return access;
}
pa::OrdinaryNetworkConfig Network(const wire::Access &access) {
  return {access.interface_name(), access.gateway(), {access.dns_servers().begin(), access.dns_servers().end()}};
}

}  // namespace

std::optional<std::string> ReadVerticalFile(const fs::path &dir, std::string *reason) {
  return ReadFile(dir / "vertical-backup.json", kMaximumVertical, true, reason);
}

std::string ReadIdentity(const fs::path &dir) {
  return Identity(ReadAccess(dir).saved.config);
}

void ValidateAccess(const wire::Access &access) {
  Require(access.ssh_port() > 0 && access.ssh_port() <= 65535 &&
              pa::ValidateOrdinaryNetwork(Network(access)).empty(), "快照中的平台或普通外网设置无效");
}

Local ReadConfiguration(const fs::path &dir) {
  Local local{Blank(), {}};
  (void)Exists(dir, true);
  const auto access = ReadAccess(dir);
  local.identity = Identity(access.saved.config);
  size_t remaining = kMaximumLocal;
  if (auto content = ReadFile(dir / kStartupFile, remaining)) {
    remaining -= content->size();
    local.raw.mutable_parts(Boot)->set_value(std::move(*content));
  }
  ReadRows(dir / "config.db", &local.raw, &remaining);
  // 明文文件与 SQLite 没有共享事务，二次验证两侧边界，若中途保存则由调用方稍后重取。
  const auto last = ReadAccess(dir);
  Require(Identity(last.saved.config) == local.identity, "接入身份正在变化，请重试", Code::ABORTED);
  const auto startup = ReadFile(dir / kStartupFile, kMaximumLocal);
  const auto &part = local.raw.parts(Boot);
  Require(startup.has_value() == part.has_value() && (!startup || *startup == part.value()),
          "模块自启配置正在变化，请重试", Code::ABORTED);
  return local;
}

void ApplyConfiguration(const fs::path &dir, Local next, RestoreScope scope, const wire::Undo *undo) {
  Require(scope.valid() && !scope.verticalOnly(), "恢复范围不允许落盘或回滚下位机配置");
  CheckLayout(next.raw);
  const auto database = dir / "config.db";
  if (Exists(database) && (Exists(database.string() + "-journal") || Exists(database.string() + "-wal"))) {
    // 断电可能留下待回收的事务日志。只有模块运行前的恢复路径可以请求 SQLite 先完成该操作。
    auto db = Open(database, true);
    Exec(db, "BEGIN IMMEDIATE");
    Exec(db, "ROLLBACK");
  }
  const auto current = ReadConfiguration(dir);
  Require(!next.identity.empty() && current.identity == next.identity, "目标设备接入身份已变化", Code::ABORTED);
  if (undo && scope.detailed()) {
    // 共享目录和自启列表可能完全没有写入。先核对全部分区，防止用回退副本覆盖中断后的其他变更。
    Require(undo->written_sha256_size() == Count, "分项回退记录缺少写入摘要", Code::DATA_LOSS);
    for (int slot = 0; slot < Count; ++slot) {
      if (slot == Access || !SelectedRow(slot, scope)) continue;
      const auto &actual = current.raw.parts(slot);
      if (Equal(actual, next.raw.parts(slot))) continue;
      const auto &expected = undo->written_sha256(slot);
      if (expected.empty()) *next.raw.mutable_parts(slot) = actual;
      else Require(Digest(Encode(actual)) == expected, "待回退配置在恢复中断后发生变化", Code::ABORTED);
    }
  }
  const auto &startup = next.raw.parts(Boot);
  if (SelectedRow(Boot, scope) && !Equal(startup, current.raw.parts(Boot)))
    Replace(dir / kStartupFile, startup.has_value() ? std::optional<std::string_view>(startup.value()) : std::nullopt);
  ReplaceRows(database, current.raw, next.raw, scope);
  const auto readback = ReadConfiguration(dir);
  Require(readback.identity == next.identity, "目标设备身份回读不一致", Code::DATA_LOSS);
  for (int slot = 0; slot < Count; ++slot) {
    if (slot == Access) continue;  // 旧版回退副本也不得恢复目标设备的普通联网设置。
    const auto &expected = SelectedRow(slot, scope) ? next.raw : current.raw;
    Require(Equal(readback.raw.parts(slot), expected.parts(slot)), "持久化配置回读不一致", Code::DATA_LOSS);
  }
}

void EnsurePrivateDirectory(const fs::path &dir) {
  CheckIO(Exists(dir, true));
  EnsureDirectory(dir / kPrivateDirectory);
}

std::optional<std::string> ReadRecord(const fs::path &dir, const std::string &name) {
  if (!Exists(dir, true) || !Exists(dir / kPrivateDirectory, true, true)) return std::nullopt;
  auto bytes = ReadFile(dir / kPrivateDirectory / name, kMaximumLocal + 4096, true);
  if (!bytes) return std::nullopt;
  Require(bytes->size() >= 64 && Digest(std::string_view(*bytes).substr(64)) == bytes->substr(0, 64),
          "本机恢复记录校验失败", Code::DATA_LOSS);
  bytes->erase(0, 64);
  return bytes;
}
void WriteRecord(const fs::path &dir, const std::string &name, const google::protobuf::Message &data,
                 bool *published) {
  EnsurePrivateDirectory(dir);
  auto bytes = Encode(data);
  Require(bytes.size() <= kMaximumLocal + 4000, "本机恢复记录超出容量限制", Code::RESOURCE_EXHAUSTED);
  bytes.insert(0, Digest(bytes));
  Replace(dir / kPrivateDirectory / name, bytes, published);
}
void RemoveRecord(const fs::path &dir, const std::string &name) {
  Replace(dir / kPrivateDirectory / name, std::nullopt);
}
wire::Undo PersistUndo(const fs::path &dir, std::string_view id, Local before, RestoreScope scope, const Local *next) {
  wire::Undo undo;
  undo.set_request_id(std::string(id));
  undo.set_identity_digest(before.identity);
  if (scope.mask) undo.set_scope_mask(*scope.mask);
  if (scope.detailed()) {
    Require(next != nullptr, "分项恢复缺少预期配置", Code::INTERNAL);
    for (int slot = 0; slot < Count; ++slot) {
      const auto &part = next->raw.parts(slot);
      undo.add_written_sha256(Equal(before.raw.parts(slot), part) ? std::string{} : Digest(Encode(part)));
    }
  }
  *undo.mutable_original() = std::move(before.raw);
  WriteRecord(dir, kUndo, undo);
  return undo;
}
}  // namespace mskdsp::backup::detail
